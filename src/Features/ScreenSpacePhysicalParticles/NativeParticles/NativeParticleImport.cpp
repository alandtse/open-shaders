#include "NativeParticles.h"
#include "Utils/MathUtils.h"
#include "Utils/PerfUtils.h"
#include "Utils/StringUtils.h"

#include <RE/N/NiPSysData.h>
#include <RE/N/NiPSysGravityModifier.h>
#include <random>

namespace ScreenSpacePhysicalParticles
{
	namespace
	{
		constexpr float kUnboundedDragRange = 1e20F;
		constexpr float kDragTensorTolerance = 0.001F;
		constexpr float kAtlasBoundsTolerance = 1.001F;
		constexpr double kNanosecondsPerSecond = 1'000'000'000.0;
		constexpr double kTraceWindowSeconds = 1.0;
		constexpr double kTraceRepeatSeconds = 5.0;
		constexpr float kEngineGravityScale = 1.6F;
		constexpr float kEngineDragScale = 30.0F;
		constexpr float kMaximumImportedLifetime = 10.0F;
		constexpr float kMaximumImportedRadius = 8.0F;

		namespace ModifierOffset
		{
			constexpr std::size_t kColorCurve = 0x30;
			constexpr std::size_t kScaleCurve = 0x30;
			constexpr std::size_t kCurveValues = 0x10;
			constexpr std::size_t kCurveCount = 0x18;
			constexpr std::size_t kBombObject = 0x30;
			constexpr std::size_t kBombStrength = 0x48;
			constexpr std::size_t kBombForceType = 0x4C;
			constexpr std::size_t kBombDecay = 0x50;
			constexpr std::size_t kDragObject = 0x30;
			constexpr std::size_t kDragAxis = 0x38;
			constexpr std::size_t kDragStrength = 0x44;
			constexpr std::size_t kDragRange = 0x48;
			constexpr std::size_t kSpawnOnDeath = 0x30;
		}

		template <class T>
		T Read(const void* object, std::size_t offset)
		{
			T result;
			std::memcpy(&result, static_cast<const std::byte*>(object) + offset, sizeof(T));
			return result;
		}

		bool TraceCapture(RE::NiParticleSystem& system, const char* reason, unsigned count = 0)
		{
			if (!NativeParticles::GetSingleton().Verbose())
				return false;
			struct Entry
			{
				const void* system{};
				const char* reason{};
				double nextSeconds{};
			};
			static thread_local std::array<Entry, 128> recent{};
			static thread_local double windowSeconds{};
			static thread_local unsigned samples{};
			const double now = Util::GetNowSecs();
			if (now >= windowSeconds) {
				windowSeconds = now + kTraceWindowSeconds;
				samples = 0;
			}
			if (samples == 16)
				return false;
			const auto hash = (reinterpret_cast<std::uintptr_t>(&system) >> 4) ^
			                  (reinterpret_cast<std::uintptr_t>(reason) >> 3);
			auto& entry = recent[hash % recent.size()];
			if (entry.system == &system && entry.reason == reason && now < entry.nextSeconds)
				return false;
			entry = { &system, reason, now + kTraceRepeatSeconds };
			++samples;
			auto* property = netimmerse_cast<RE::BSEffectShaderProperty*>(system.GetGeometryRuntimeData().shaderProperty.get());
			auto* material = property ? property->GetMaterial() : nullptr;
			auto* alpha = system.GetGeometryRuntimeData().alphaProperty.get();
			auto* data = system.GetParticlesRuntimeData().particleData.get();
			std::string modifiers;
			for (const auto& modifier : system.GetParticleSystemRuntimeData().modifierList) {
				if (modifier && modifier->active) {
					if (!modifiers.empty())
						modifiers += ", ";
					modifiers += modifier->GetRTTI()->GetName();
					if (std::string_view(modifier->GetRTTI()->GetName()) == "NiPSysGravityModifier") {
						const auto& gravity = *static_cast<RE::NiPSysGravityModifier*>(modifier.get());
						modifiers += std::format("(object={}, type={}, strength={}, decay={}, turbulence={}, scale={}, worldAligned={}, axis=({},{},{}))",
							gravity.gravityObj != nullptr, gravity.forceType.underlying(), gravity.strength, gravity.decay,
							gravity.turbulence, gravity.scale, gravity.worldAligned,
							gravity.gravityAxis.x, gravity.gravityAxis.y, gravity.gravityAxis.z);
					} else if (std::string_view(modifier->GetRTTI()->GetName()) == "BSPSysScaleModifier") {
						const auto* curve = Read<const void*>(modifier.get(), ModifierOffset::kScaleCurve);
						modifiers += std::format("(samples={}, storage={})",
							curve ? Read<std::uint32_t>(curve, ModifierOffset::kCurveCount) : 0,
							curve && Read<const float*>(curve, ModifierOffset::kCurveValues) != nullptr);
					} else if (std::string_view(modifier->GetRTTI()->GetName()) == "NiPSysDragModifier") {
						const auto axis = Read<RE::NiPoint3>(modifier.get(), ModifierOffset::kDragAxis);
						modifiers += std::format("(strength={}, range={}, axis=({},{},{}))",
							Read<float>(modifier.get(), ModifierOffset::kDragStrength), Read<float>(modifier.get(), ModifierOffset::kDragRange), axis.x, axis.y, axis.z);
					}
				}
			}
			logger::info("[SSPP][NativeParticles] decision='{}' system={:p} name='{}' type={} texture='{}' worldspace={} scale={} particles={} imported={} shaderFlags={:#x} alphaFlags={:#x} modifiers=[{}]",
				reason, static_cast<void*>(&system), system.name.c_str() ? system.name.c_str() : "",
				system.GetRTTI()->GetName(), material && material->sourceTexturePath.c_str() ? material->sourceTexturePath.c_str() : "",
				system.GetParticleSystemRuntimeData().isWorldspace, system.world.scale,
				data ? data->GetParticlesRuntimeData().numVertices : 0, count,
				property ? property->flags.underlying() : 0, alpha ? alpha->alphaFlags : 0, modifiers);
			if (data) {
				const auto& values = data->GetParticlesRuntimeData();
				logger::info("[SSPP][NativeParticles] data system={:p} rotations={} axes={} flags88={} flags89={} aspect={} atlas={} palette={} palettePath='{}' paletteFlags={}",
					static_cast<void*>(&system), values.rotations != nullptr, values.rotationAxes != nullptr,
					values.unk88, values.unk89, values.aspectRatio, values.subTextureOffsetsCount,
					material && material->greyscaleTexture != nullptr,
					material ? material->greyscaleTexturePath.c_str() : "",
					material ? Native::PaletteFlags(property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kGrayscaleToPaletteColor),
								   property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kGrayscaleToPaletteAlpha), !material->greyscaleTexturePath.empty()) :
							   0U);
			}
			return false;
		}

		bool VolumetricTexture(std::string_view path)
		{
			const auto lower = Util::ToLowerAscii(path);
			for (auto token : { "smoke", "wisp", "flame", "fireanim", "steam", "cloud", "fog" })
				if (lower.find(token) != std::string::npos)
					return true;
			return false;
		}
	}

	bool NativeParticles::Describe(RE::NiParticleSystem& system, Material& out, Core::SimulationProfileGPU& physics, ID3D11ShaderResourceView*& texture, ID3D11ShaderResourceView*& palette)
	{
		if (!DescribeSystem(system, out))
			return false;
		if (!DescribeMaterial(system, out, texture, palette))
			return false;
		if (!DescribeModifiers(system, out, physics))
			return false;
		return ValidateDescribedMaterial(system, out);
	}

	bool NativeParticles::DescribeSystem(RE::NiParticleSystem& system, Material& out)
	{
		if (std::string_view(system.GetRTTI()->GetName()) != "NiParticleSystem" ||
			!std::isfinite(system.world.scale) || system.world.scale <= 0 || !Util::IsFinite(system.world.translate))
			return TraceCapture(system, "unsupported system type or invalid world transform");
		auto* particleData = system.GetParticlesRuntimeData().particleData.get();
		if (!particleData || std::string_view(particleData->GetRTTI()->GetName()) != "NiPSysData")
			return TraceCapture(system, "missing or unsupported particle data type");
		const auto& data = particleData->GetParticlesRuntimeData();
		if (data.rotations || data.rotationAxes)
			return TraceCapture(system, "3D particle rotation storage");
		if (!data.rotationAngles) {
			out.billboardFlags = (data.unk88 ? 1U : 0U) | (data.unk89 ? 2U : 0U);
			if (out.billboardFlags) {
				if (!std::isfinite(data.aspectRatio) || data.aspectRatio <= 0)
					return TraceCapture(system, "invalid particle aspect ratio");
				out.aspectRatio = data.aspectRatio;
			}
			if (data.unk89) {
				out.speedAspect = data.speedToAspectAspect2;
				// Aspect1 holds the first speed threshold in LoadBinary.
				out.speedStart = data.speedToAspectAspect1 * system.world.scale;
				out.speedEnd = data.speedToAspectSpeed2 * system.world.scale;
				if (!std::isfinite(out.speedAspect) || out.speedAspect <= 0 ||
					!std::isfinite(out.speedStart) || out.speedStart < 0 ||
					!std::isfinite(out.speedEnd) || out.speedEnd <= out.speedStart)
					return TraceCapture(system, "invalid speed-to-aspect parameters");
			}
		}
		if (data.subTextureOffsetsCount > Native::kAtlasFrameLimit)
			return TraceCapture(system, "atlas exceeds the frame limit");
		return true;
	}

	bool NativeParticles::DescribeMaterial(RE::NiParticleSystem& system, Material& out, ID3D11ShaderResourceView*& texture, ID3D11ShaderResourceView*& palette)
	{
		auto* particleData = system.GetParticlesRuntimeData().particleData.get();
		const auto& data = particleData->GetParticlesRuntimeData();
		auto* property = netimmerse_cast<RE::BSEffectShaderProperty*>(system.GetGeometryRuntimeData().shaderProperty.get());
		auto* alpha = system.GetGeometryRuntimeData().alphaProperty.get();
		if (!property || property->GetControllers() || !alpha || !alpha->GetAlphaBlending())
			return TraceCapture(system, "missing/animated effect property or disabled blending");
		const auto source = alpha->GetSrcBlendMode();
		const auto destination = alpha->GetDestBlendMode();
		out.alphaBlend = destination == RE::NiAlphaProperty::AlphaFunction::kInvSrcAlpha;
		if (destination != RE::NiAlphaProperty::AlphaFunction::kOne && !out.alphaBlend)
			return TraceCapture(system, "unsupported destination blend mode");
		if (source != RE::NiAlphaProperty::AlphaFunction::kSrcAlpha && source != RE::NiAlphaProperty::AlphaFunction::kOne)
			return TraceCapture(system, "unsupported source blend mode");
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		constexpr auto allowed = static_cast<std::uint64_t>(Flag::kVertexAlpha) |
		                         static_cast<std::uint64_t>(Flag::kVertexColors) | static_cast<std::uint64_t>(Flag::kOwnEmit) |
		                         static_cast<std::uint64_t>(Flag::kZBufferTest) | static_cast<std::uint64_t>(Flag::kTwoSided) |
		                         static_cast<std::uint64_t>(Flag::kNoFade) | static_cast<std::uint64_t>(Flag::kBillboard) |
		                         static_cast<std::uint64_t>(Flag::kGrayscaleToPaletteColor) |
		                         static_cast<std::uint64_t>(Flag::kGrayscaleToPaletteAlpha) | static_cast<std::uint64_t>(Flag::kSoftEffect) |
		                         static_cast<std::uint64_t>(Flag::kFalloff);
		if ((property->flags.underlying() & ~allowed) != 0 || !property->flags.any(Flag::kZBufferTest))
			return TraceCapture(system, "unsupported shader flags or missing depth test");
		auto* material = property->GetMaterial();
		if (!material || !material->sourceTexture ||
			!material->sourceTexturePath.c_str() || VolumetricTexture(material->sourceTexturePath.c_str()))
			return TraceCapture(system, "missing material/texture or volumetric texture filter");
		out.clampMode = material->effectClampMode.underlying() & 3U;
		auto* rendererTexture = material->sourceTexture->rendererTexture;
		if (!rendererTexture || !rendererTexture->resourceView)
			return TraceCapture(system, "texture GPU resource not ready");
		texture = Util::AsReal(rendererTexture->resourceView);
		out.effectFlags = Native::PaletteFlags(property->flags.any(Flag::kGrayscaleToPaletteColor),
							  property->flags.any(Flag::kGrayscaleToPaletteAlpha), !material->greyscaleTexturePath.empty()) |
		                  (property->flags.any(Flag::kSoftEffect) ? 4U : 0U) |
		                  (property->flags.any(Flag::kVertexColors) ? 0U : 8U) |
		                  (property->flags.any(Flag::kFalloff) ? 16U : 0U) |
		                  (data.subTextureOffsetsCount ? 32U : 0U);
		if (out.effectFlags & 16U) {
			out.falloff = float4{ material->falloffStartAngle, material->falloffStopAngle,
				material->falloffStartOpacity, material->falloffStopOpacity };
			if (!std::isfinite(out.falloff.x) || !std::isfinite(out.falloff.y) ||
				!std::isfinite(out.falloff.z) || !std::isfinite(out.falloff.w))
				return TraceCapture(system, "nonfinite angular falloff");
		}
		if (out.effectFlags & 3U) {
			auto* resource = material->greyscaleTexture ? material->greyscaleTexture->rendererTexture : nullptr;
			if (!resource || !resource->resourceView)
				return TraceCapture(system, "required palette GPU resource not ready");
			palette = Util::AsReal(resource->resourceView);
		}
		out.softDepth = (out.effectFlags & 4U) ? material->softFalloffDepth : 0;
		out.colorScale = material->baseColorScale;
		out.lightingInfluence = material->unk81 / 255.0F;
		if (!std::isfinite(out.colorScale) || ((out.effectFlags & 4U) && (!std::isfinite(out.softDepth) || out.softDepth <= 0)))
			return TraceCapture(system, "invalid color scale or soft falloff depth");
		out.baseColor = { material->baseColor.red,
			material->baseColor.green, material->baseColor.blue,
			material->baseColor.alpha };
		out.sourceOne = source == RE::NiAlphaProperty::AlphaFunction::kOne;
		if (alpha->GetAlphaTesting()) {
			const auto function = (alpha->alphaFlags >> 10) & 7;
			if (function != 4 && function != 6)
				return TraceCapture(system, "unsupported alpha-test function");
			const float threshold = alpha->alphaThreshold / 255.0F;
			// The shader keeps alpha >= threshold, so a strict test needs the next value up.
			out.alphaThreshold = function == 4 ? std::nextafter(threshold, 2.0F) : threshold;
		}
		out.atlas[0] = float4{ 0, 1, 0, 1 };
		if (data.subTextureOffsetsCount) {
			if (!data.subtextureOffsets || !data.textureIndices)
				return TraceCapture(system, "missing atlas offsets or indices");
			out.atlasCount = data.subTextureOffsetsCount;
			std::memcpy(out.atlas.data(), data.subtextureOffsets, out.atlasCount * sizeof(float4));
		}
		return true;
	}

	bool NativeParticles::DescribeModifiers(RE::NiParticleSystem& system, Material& out, Core::SimulationProfileGPU& physics)
	{
		auto* particleData = system.GetParticlesRuntimeData().particleData.get();
		const auto& data = particleData->GetParticlesRuntimeData();
		float dragTensor[3][3]{};
		bool hasRotation = false;
		auto addPointForce = [&](const RE::NiPoint3& center, float strength, float decay) {
			if (!Util::IsFinite(center) || !std::isfinite(strength) || !std::isfinite(decay) || decay < 0)
				return TraceCapture(system, "invalid point-force center, strength or decay");
			if (physics.sphericalCount == std::size(physics.sphericalCenterStrength))
				return TraceCapture(system, "more than two spherical force modifiers");
			const auto index = physics.sphericalCount++;
			physics.sphericalCenterStrength[index] = float4{ center.x, center.y, center.z, strength };
			if (index == 0)
				physics.sphericalDecay.x = decay;
			else
				physics.sphericalDecay.y = decay;
			return true;
		};
		for (const auto& ptr : system.GetParticleSystemRuntimeData().modifierList) {
			auto* mod = ptr.get();
			if (!mod || !mod->active)
				continue;
			const std::string_view type(mod->GetRTTI()->GetName());
			if (type == "BSPSysSimpleColorModifier") {
				if (out.hasColor)
					return TraceCapture(system, "multiple color modifiers");
				out.color = Read<Native::ColorCurve>(mod, ModifierOffset::kColorCurve);
				out.hasColor = 1;
			} else if (type == "BSPSysScaleModifier") {
				if (out.scaleCount)
					return TraceCapture(system, "multiple scale modifiers");
				auto* curve = Read<const void*>(mod, ModifierOffset::kScaleCurve);
				if (!curve)
					return TraceCapture(system, "missing scale curve");
				const auto count = Read<std::uint32_t>(curve, ModifierOffset::kCurveCount);
				auto* values = Read<const float*>(curve, ModifierOffset::kCurveValues);
				if (!values || !count)
					return TraceCapture(system, "empty scale curve or missing storage");
				out.scaleCount = Native::CopyScaleCurve({ values, count }, out.scale, out.maximumScale);
				if (!out.scaleCount)
					return TraceCapture(system, "nonfinite or negative scale sample");
			} else if (type == "BSPSysSubTexModifier") {
				if (out.atlasAnimation.enabled || !data.textureIndices ||
					!Native::ReadAtlasAnimation(mod, out.atlasCount, out.atlasAnimation))
					return TraceCapture(system, "multiple or invalid atlas animation modifier");
			} else if (type == "NiPSysGravityModifier") {
				auto* gravity = static_cast<RE::NiPSysGravityModifier*>(mod);
				const auto forceType = gravity->forceType.underlying();
				if (!gravity->gravityObj || forceType > 1 || !std::isfinite(gravity->strength) ||
					!std::isfinite(gravity->decay) || gravity->decay < 0 || (forceType == 0 && gravity->decay != 0) ||
					!std::isfinite(gravity->turbulence) || gravity->turbulence < 0 ||
					!std::isfinite(gravity->scale) || gravity->scale < 0 || system.world.scale < Util::kZeroVectorEpsilon)
					return TraceCapture(system, "invalid gravity parameters or unsupported planar decay");
				const float transferScale = system.world.scale;
				const float strength = gravity->strength * kEngineGravityScale * transferScale;
				if (!std::isfinite(strength))
					return TraceCapture(system, "invalid gravity transform or scaled strength");
				if (forceType == 0) {
					auto axis = gravity->worldAligned ? system.world.rotate * (gravity->gravityObj->local.rotate * gravity->gravityAxis) :
					                                    gravity->gravityObj->world.rotate * gravity->gravityAxis;
					const float length = axis.Length();
					if (!Util::IsFinite(axis) || length < Util::kZeroVectorEpsilon)
						return TraceCapture(system, "invalid gravity axis");
					axis *= strength / length;
					physics.acceleration += float3{ axis.x, axis.y, axis.z };
				} else {
					if (!addPointForce(gravity->gravityObj->world.translate, strength, gravity->decay / transferScale))
						return false;
				}
				physics.turbulenceAcceleration += std::abs(strength) * gravity->turbulence;
				physics.flutterFrequency = std::max(physics.flutterFrequency, gravity->scale);
			} else if (type == "NiPSysBombModifier") {
				auto* object = Read<RE::NiAVObject*>(mod, ModifierOffset::kBombObject);
				const float strength = Read<float>(mod, ModifierOffset::kBombStrength);
				if (!object || !std::isfinite(strength))
					return TraceCapture(system, "invalid bomb object or strength");
				if (strength == 0)
					continue;
				if (Read<std::uint32_t>(mod, ModifierOffset::kBombForceType) != 0 || Read<std::uint32_t>(mod, ModifierOffset::kBombDecay) != 0)
					return TraceCapture(system, "bomb requires cylindrical/planar force or finite-range decay");
				if (!addPointForce(object->world.translate, -strength * system.world.scale, 0))
					return false;
			} else if (type == "NiPSysDragModifier") {
				auto* object = Read<RE::NiAVObject*>(mod, ModifierOffset::kDragObject);
				const auto strength = Read<float>(mod, ModifierOffset::kDragStrength);
				if (!object || !std::isfinite(strength) || strength < 0 || Read<float>(mod, ModifierOffset::kDragRange) < kUnboundedDragRange)
					return TraceCapture(system, "unsupported finite-range drag or invalid drag strength/object");
				auto direction = object->world.rotate * Read<RE::NiPoint3>(mod, ModifierOffset::kDragAxis);
				const float length = direction.Length();
				if (!Util::IsFinite(direction) || length < Util::kZeroVectorEpsilon)
					return TraceCapture(system, "invalid drag direction");
				direction /= length;
				const float v[]{ direction.x, direction.y, direction.z };
				for (unsigned row = 0; row < 3; ++row)
					for (unsigned col = 0; col < 3; ++col) dragTensor[row][col] += strength * v[row] * v[col];
			} else if (type == "NiPSysAgeDeathModifier") {
				if (Read<bool>(mod, ModifierOffset::kSpawnOnDeath))
					return TraceCapture(system, "spawn-on-death enabled");
			} else if (type == "NiPSysRotationModifier") {
				hasRotation = true;
			} else if (type == "BSPSysInheritVelocityModifier") {
			} else if (type == "NiPSysColliderManager") {
			} else if (type != "NiPSysBoxEmitter" && type != "NiPSysSphereEmitter" &&
					   type != "NiPSysCylinderEmitter" && type != "NiPSysMeshEmitter" &&
					   type != "NiPSysSpawnModifier" && type != "BSPSysLODModifier" &&
					   type != "NiPSysPositionModifier" && type != "NiPSysBoundUpdateModifier" &&
					   type != "BSWindModifier") {
				return TraceCapture(system, "unsupported active modifier (see modifiers)");
			}
		}
		if (!hasRotation && particleData->GetPSysRuntimeData().rotationSpeeds)
			return TraceCapture(system, "rotation speeds without rotation modifier");
		const float drag = (dragTensor[0][0] + dragTensor[1][1] + dragTensor[2][2]) / 3;
		bool directionalDrag = false;
		for (unsigned row = 0; row < 3; ++row)
			for (unsigned col = 0; col < 3; ++col)
				if (std::abs(dragTensor[row][col] - (row == col ? drag : 0)) > kDragTensorTolerance)
					directionalDrag = true;
		if (directionalDrag) {
			physics.linearDragDiagonal = float3{ dragTensor[0][0] * kEngineDragScale, dragTensor[1][1] * kEngineDragScale, dragTensor[2][2] * kEngineDragScale };
			physics.linearDragOffDiagonal = float4{ dragTensor[0][1] * kEngineDragScale, dragTensor[0][2] * kEngineDragScale, dragTensor[1][2] * kEngineDragScale, 0 };
		} else {
			physics.drag = drag * kEngineDragScale;
		}
		if (!std::isfinite(physics.drag) || !std::isfinite(physics.acceleration.x) ||
			!std::isfinite(physics.acceleration.y) || !std::isfinite(physics.acceleration.z) || !std::isfinite(physics.turbulenceAcceleration) ||
			!std::isfinite(physics.linearDragDiagonal.x) || !std::isfinite(physics.linearDragDiagonal.y) || !std::isfinite(physics.linearDragDiagonal.z) ||
			!std::isfinite(physics.linearDragOffDiagonal.x) || !std::isfinite(physics.linearDragOffDiagonal.y) || !std::isfinite(physics.linearDragOffDiagonal.z))
			return TraceCapture(system, "nonfinite acceleration/drag");
		return true;
	}

	bool NativeParticles::ValidateDescribedMaterial(RE::NiParticleSystem& system, Material& out)
	{
		auto* property = netimmerse_cast<RE::BSEffectShaderProperty*>(system.GetGeometryRuntimeData().shaderProperty.get());
		auto* material = property->GetMaterial();
		if (!Util::AreFinite(out.baseColor.r, out.baseColor.g, out.baseColor.b, out.baseColor.a))
			return TraceCapture(system, "nonfinite material color");
		for (const auto& c : out.color.colors)
			if (!Util::AreFinite(c.r, c.g, c.b, c.a))
				return TraceCapture(system, "nonfinite color curve");
		for (float p : { out.color.fadeIn, out.color.fadeOut, out.color.color1End, out.color.color2Start, out.color.color2End, out.color.color3Start })
			if (!std::isfinite(p) || p < 0 || p > 1)
				return TraceCapture(system, "invalid color-curve timing");
		for (unsigned i = 0; i < out.atlasCount; ++i) {
			auto& uv = out.atlas[i];
			if (!Util::AreFinite(uv.x, uv.y, uv.z, uv.w) ||
				uv.x < 0 || uv.z < 0 || uv.y <= 0 || uv.w <= 0 || uv.x + uv.y > kAtlasBoundsTolerance || uv.z + uv.w > kAtlasBoundsTolerance)
				return TraceCapture(system, "invalid atlas UV rectangle");
			std::array<float, 4> rect{ uv.x, uv.y, uv.z, uv.w };
			if (!Native::TransformAtlasRect(rect, { material->texCoordOffset[0].x, material->texCoordOffset[0].y,
													  material->texCoordScale[0].x, material->texCoordScale[0].y }))
				return TraceCapture(system, "nonfinite texture coordinates");
			uv = float4{ rect[0], rect[1], rect[2], rect[3] };
		}
		return true;
	}

	void NativeParticles::Capture(RE::NiParticleSystem* system)
	{
		const bool measuring = measureHook.load(std::memory_order_relaxed);
		const double startSeconds = measuring ? Util::GetNowSecs() : 0.0;
		const SKSE::stl::scope_exit timing{ [&, startSeconds] {
			if (!measuring)
				return;
			const auto elapsed = static_cast<std::uint64_t>((Util::GetNowSecs() - startSeconds) * kNanosecondsPerSecond);
			hookCalls.fetch_add(1, std::memory_order_relaxed);
			hookNanoseconds.fetch_add(elapsed, std::memory_order_relaxed);
			auto maximum = hookMaximum.load(std::memory_order_relaxed);
			while (maximum < elapsed && !hookMaximum.compare_exchange_weak(maximum, elapsed, std::memory_order_relaxed)) {}
		} };
		if (!system)
			return;
		Material material{};
		Core::SimulationProfileGPU physics{};
		ID3D11ShaderResourceView* texture{};
		ID3D11ShaderResourceView* palette{};
		static thread_local std::vector<Prepared> prepared;
		if (!PrepareCapture(*system, measuring, material, physics, texture, palette, prepared))
			return;
		CommitCapture(*system, material, physics, texture, palette, prepared);
	}

	bool NativeParticles::PrepareCapture(RE::NiParticleSystem& system, bool measuring, Material& material, Core::SimulationProfileGPU& physics, ID3D11ShaderResourceView*& texture, ID3D11ShaderResourceView*& palette, std::vector<Prepared>& prepared)
	{
		if (!accepting.load(std::memory_order_acquire)) {
			TraceCapture(system, "capture gate closed (disabled, paused, unsupported runtime, or GPU not ready)");
			return false;
		}
		auto* data = system.GetParticlesRuntimeData().particleData.get();
		if (!data) {
			TraceCapture(system, "no particle data");
			return false;
		}
		auto& particles = data->GetParticlesRuntimeData();
		auto& simulation = data->GetPSysRuntimeData();
		if (!particles.numVertices || particles.numVertices > data->maxNumVertices ||
			!particles.positions || !particles.radii || !simulation.particleInfo || simulation.addedParticleCount) {
			TraceCapture(system, "empty/invalid particle storage or pending added particles");
			return false;
		}
		unsigned candidate = particles.numVertices;
		for (; candidate; --candidate) {
			const auto& info = simulation.particleInfo[candidate - 1];
			if (std::isfinite(info.lifespan) && info.lifespan > 0 && info.lifespan <= kMaximumImportedLifetime &&
				std::isfinite(info.age) && info.age >= 0 && info.age < info.lifespan)
				break;
		}
		if (!candidate) {
			++rejected;
			TraceCapture(system, "no importable particle lifetime");
			return false;
		}
		const double describeStartSeconds = measuring ? Util::GetNowSecs() : 0.0;
		const bool described = Describe(system, material, physics, texture, palette);
		if (measuring)
			describedNanoseconds.fetch_add(static_cast<std::uint64_t>((Util::GetNowSecs() - describeStartSeconds) * kNanosecondsPerSecond), std::memory_order_relaxed);
		if (!described) {
			++rejected;
			return false;
		}
		const float radiusScale = system.world.scale;
		const auto eligible = [&](unsigned i) {
			const auto radius = radiusScale * particles.radii[i] * (material.scaleCount ? material.maximumScale : (particles.sizes ? particles.sizes[i] : 1));
			const auto& info = simulation.particleInfo[i];
			return std::isfinite(radius) && radius > 0 && radius <= kMaximumImportedRadius && std::isfinite(info.lifespan) &&
			       info.lifespan > 0 && info.lifespan <= kMaximumImportedLifetime && std::isfinite(info.age) && info.age >= 0 &&
			       info.age < info.lifespan && Util::IsFinite(particles.positions[i]) && Util::IsFinite(info.velocity);
		};
		unsigned first = candidate;
		while (first && !eligible(first - 1)) --first;
		if (!first) {
			++rejected;
			TraceCapture(system, "no live valid particles to import");
			return false;
		}
		prepared.clear();
		const float multiplier = LifetimeMultiplier();
		for (unsigned index = first; index && prepared.size() < Native::kPendingLimit;) {
			const auto i = static_cast<std::uint16_t>(--index);
			if (measuring)
				examinedParticles.fetch_add(1, std::memory_order_relaxed);
			if (!eligible(i))
				continue;
			const auto& info = simulation.particleInfo[i];
			const auto position = system.world * particles.positions[i];
			const auto velocity = system.world.rotate * info.velocity * system.world.scale;
			if (!Util::IsFinite(position) || !Util::IsFinite(velocity))
				continue;
			const auto color = particles.color ? particles.color[i] : RE::NiColorA{ 1, 1, 1, 1 };
			const float spin = simulation.rotationSpeeds ? simulation.rotationSpeeds[i] : 0;
			const float angle = particles.rotationAngles ? particles.rotationAngles[i] : 0;
			if (!std::isfinite(spin) || !std::isfinite(angle) || !std::isfinite(color.alpha) ||
				!std::isfinite(color.red) || !std::isfinite(color.green) || !std::isfinite(color.blue))
				continue;
			const auto lifetimeState = Native::ScaleLifetime(info.age, info.lifespan, angle, spin, multiplier);
			if (!std::isfinite(lifetimeState.angleAtBirth) || lifetimeState.age >= lifetimeState.lifespan)
				continue;
			const unsigned atlas = particles.textureIndices ? particles.textureIndices[i] : 0;
			if (atlas >= material.atlasCount)
				continue;
			unsigned atlasAlpha = atlas | (static_cast<unsigned>(std::clamp(color.alpha, 0.0F, 1.0F) * 255 + 0.5F) << 8);
			unsigned atlasState{};
			static thread_local std::minstd_rand loopRandom;
			const float random = material.atlasAnimation.loopFudge > 0 ? std::generate_canonical<float, 24>(loopRandom) : 0;
			if (!Native::SnapshotAtlasAnimation(material.atlasAnimation, info.pad1C, random, atlasAlpha, atlasState))
				continue;
			auto& out = prepared.emplace_back().particle;
			prepared.back().source = i;
			out.positionAge = float4{ position.x, position.y, position.z, lifetimeState.age };
			out.velocityLifetime = float4{ velocity.x, velocity.y, velocity.z, lifetimeState.lifespan };
			out.appearance = float4{ radiusScale * particles.radii[i] * (material.scaleCount ? 1.0F : (particles.sizes ? particles.sizes[i] : 1.0F)),
				lifetimeState.angleAtBirth, spin, static_cast<float>(Native::PackRGB({ color.red, color.green, color.blue, color.alpha })) };
			out.atlasAlpha = atlasAlpha;
			out.atlasState = atlasState;
			out.renderClass = Core::kInvalidRoute;
		}
		if (prepared.empty()) {
			TraceCapture(system, "no live valid particles to import");
			return false;
		}
		return true;
	}

	void NativeParticles::CommitCapture(RE::NiParticleSystem& system, const Material& material, const Core::SimulationProfileGPU& physics, ID3D11ShaderResourceView* texture, ID3D11ShaderResourceView* palette, const std::vector<Prepared>& prepared)
	{
		winrt::com_ptr<ID3D11ShaderResourceView> textureOwner, paletteOwner;
		textureOwner.copy_from(texture);
		paletteOwner.copy_from(palette);
		std::string textureName = static_cast<RE::BSEffectShaderProperty*>(system.GetGeometryRuntimeData().shaderProperty.get())->GetMaterial()->sourceTexturePath.c_str();
		const auto physicsHash = std::hash<std::string_view>{}({ reinterpret_cast<const char*>(&physics), sizeof(physics) });
		std::unique_lock lock(inboxMutex, std::try_to_lock);
		if (!lock.owns_lock()) {
			++inboxWaits;
			lock.lock();
		}
		if (!accepting.load(std::memory_order_relaxed))
			return;
		unsigned pendingLimit = Native::kPendingLimit;
#ifdef DEVBENCH_BRIDGE_ENABLED
		pendingLimit = experimentInboxLimit.load(std::memory_order_relaxed);
#endif
		if (pendingCount >= pendingLimit) {
			++inboxFull;
			lock.unlock();
			TraceCapture(system, "particle inbox full");
			return;
		}
		unsigned slot = 0;
		for (; slot < slots.size(); ++slot)
			if (slots[slot].occupied && slots[slot].texture.get() == texture && slots[slot].palette.get() == palette && std::memcmp(&slots[slot].material, &material, sizeof(material)) == 0)
				break;
		const bool newMaterial = slot == slots.size();
		if (newMaterial)
			for (slot = 0; slot < slots.size() && slots[slot].occupied; ++slot) {}
		unsigned profile = static_cast<unsigned>(physicsSlots.size());
		const auto [profileBegin, profileEnd] = physicsLookup.equal_range(physicsHash);
		for (auto it = profileBegin; it != profileEnd; ++it)
			if (std::memcmp(&physicsSlots[it->second].profile, &physics, sizeof(physics)) == 0) {
				profile = it->second;
				break;
			}
		const bool newProfile = profile == physicsSlots.size();
		if (newProfile)
			for (profile = 0; profile < physicsSlots.size() && physicsSlots[profile].occupied; ++profile) {}
		if (slot == slots.size()) {
			++materialFull;
			lock.unlock();
			TraceCapture(system, "material cache full");
			return;
		}
		if (profile == physicsSlots.size()) {
			++physicsFull;
			lock.unlock();
			TraceCapture(system, "physics cache full; native ownership retained");
			return;
		}
		if (newMaterial) {
			slots[slot].material = material;
			slots[slot].texture = std::move(textureOwner);
			slots[slot].palette = std::move(paletteOwner);
			slots[slot].textureName = std::move(textureName);
			slots[slot].occupied = true;
			materialSpan = std::max(materialSpan, slot + 1);
			slots[slot].imports = 0;
			slots[slot].lease.retireAfter = simulationClock + 1;
		}
		if (newProfile) {
			physicsSlots[profile].profile = physics;
			physicsSlots[profile].hash = physicsHash;
			physicsLookup.emplace(physicsHash, profile);
			physicsSlots[profile].occupied = true;
			physicsSpan = std::max(physicsSpan, profile + 1);
			physicsSlots[profile].lease.retireAfter = simulationClock + 1;
		}
		const auto count = std::min(static_cast<unsigned>(prepared.size()), pendingLimit - pendingCount);
		slots[slot].imports += count;
		for (unsigned i = 0; i < count; ++i) {
			auto& out = pending[pendingCount++];
			out = prepared[i].particle;
			out.material = slot;
			out.physics = profile;
			slots[slot].lease.Pin();
			physicsSlots[profile].lease.Pin();
		}
		lock.unlock();
		auto* data = system.GetParticlesRuntimeData().particleData.get();
		for (unsigned i = 0; i < count; ++i) data->RemoveParticle(prepared[i].source);
		data->ResolveAddedParticles();
		imported.fetch_add(count, std::memory_order_relaxed);
		TraceCapture(system, "imported", count);
	}
}
