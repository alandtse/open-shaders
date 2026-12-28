#include "GlowingSurfaces.h"

#include "DX12NativeSceneInputs.h"
#include "DX12TaskScheduler.h"
#include "IlluminationCapture.h"
#include "IlluminationTextures.h"
#include "Utils/TracyZones.h"

namespace DX12Native
{
	namespace
	{
		constexpr uint32_t kRetryFrames = 15;
		constexpr size_t kMaxEmitters = 1024;

		/** @brief Colour lookup into a small texture tile, or a constant while there is none. */
		struct TileColor
		{
			std::shared_ptr<const DX12::IlluminationTexture> tile;
			float3 constant{ 1, 1, 1 };

			float3 At(float2 uv) const
			{
				if (!tile)
					return constant;
				constexpr float side = float(DX12::IlluminationTexture::kSide);
				const auto texel = [&](float value) {
					return std::min(uint32_t((value - std::floor(value)) * side), DX12::IlluminationTexture::kSide - 1);
				};
				const DirectX::PackedVector::XMUBYTEN4 packed(tile->pixels[texel(uv.y) * DX12::IlluminationTexture::kSide + texel(uv.x)]);
				float3 color;
				DirectX::XMStoreFloat3(&color, DirectX::XMColorSRGBToRGB(DirectX::PackedVector::XMLoadUByteN4(&packed)));
				return color;
			}
		};

		float2 UnpackUV(uint32_t packed)
		{
			using DirectX::PackedVector::XMConvertHalfToFloat;
			return { XMConvertHalfToFloat(uint16_t(packed)), XMConvertHalfToFloat(uint16_t(packed >> 16)) };
		}

		float3 ToWorld(const std::array<float, 12>& m, const float3& p)
		{
			return { m[0] * p.x + m[1] * p.y + m[2] * p.z + m[3], m[4] * p.x + m[5] * p.y + m[6] * p.z + m[7],
				m[8] * p.x + m[9] * p.y + m[10] * p.z + m[11] };
		}

		std::vector<float2> SpreadPoints(uint32_t divisions)
		{
			std::vector<float2> points;
			const float cell = 1.0f / divisions;
			for (uint32_t i = 0; i < divisions; ++i) {
				for (uint32_t j = 0; i + j < divisions; ++j) {
					points.push_back({ (i + 1.0f / 3.0f) * cell, (j + 1.0f / 3.0f) * cell });
					if (i + j + 1 < divisions)
						points.push_back({ (i + 2.0f / 3.0f) * cell, (j + 2.0f / 3.0f) * cell });
				}
			}
			return points;
		}

		void SamplePart(const DX12::Shape& shape, size_t first, size_t last, const float3& emission, const TileColor& glow, const TileColor& base,
			bool hasUV, std::vector<GlowSample>& samples)
		{
			constexpr size_t kMaxTriangles = 4096, kFewTriangles = 64, kSomeTriangles = 1024;
			const auto count = last - first;
			const auto points = SpreadPoints(count <= kFewTriangles ? 4 : count <= kSomeTriangles ? 2 :
																									1);
			const auto stride = std::max<size_t>(1, (count + kMaxTriangles - 1) / kMaxTriangles);
			for (size_t triangle = first; triangle < last; triangle += stride) {
				float3 p[3];
				float2 uv[3]{};
				bool valid = true;
				for (size_t j = 0; j < 3 && valid; ++j) {
					const auto vertex = shape.indices[triangle * 3 + j];
					valid = vertex < shape.positions.size();
					if (!valid)
						break;
					p[j] = ToWorld(shape.transform, shape.positions[vertex]);
					if (hasUV && vertex < shape.illumination->packedUVs.size())
						uv[j] = UnpackUV(shape.illumination->packedUVs[vertex]);
				}
				auto normal = (p[1] - p[0]).Cross(p[2] - p[0]);
				const float doubled = normal.Length();
				if (!valid || !(doubled > 0) || !std::isfinite(doubled))
					continue;
				normal /= doubled;
				for (const auto& b : points) {
					const float a = 1 - b.x - b.y;
					const auto at = uv[0] * a + uv[1] * b.x + uv[2] * b.y;
					const auto radiance = emission * glow.At(at) * base.At(at);
					if (PeakChannel(radiance) >= kMinGlowRadiance)
						samples.push_back({ p[0] * a + p[1] * b.x + p[2] * b.y, normal, radiance, doubled * 0.5f * stride / points.size() });
				}
			}
		}
	}

	struct GlowingSurfaces::State
	{
		DX12::IlluminationTextures textures;
		std::atomic<std::shared_ptr<const Emitters>> result;
		std::atomic<bool> running{ false }, complete{ false }, failed{ false };

		/** @brief Returns false while the texture is loading. An unreadable glow map leaves the surface dark. */
		bool Load(const std::string& path, const float3& missing, TileColor& color)
		{
			if (path.empty())
				return true;
			auto tile = textures.Request(path);
			if (!tile)
				return false;
			if (tile->valid)
				color.tile = std::move(tile);
			else
				color.constant = missing;
			return true;
		}

		void Search(const SceneInputs& inputs)
		{
			ZoneScopedN("DirectLighting::FindGlowingSurfaces");
			constexpr float kNeutral = 0.18f;
			auto emitters = std::make_shared<Emitters>();
			std::vector<GlowSample> samples;
			bool loaded = true;
			for (const auto& shape : inputs.geometry) {
				if (!shape || !shape->illumination || emitters->size() >= kMaxEmitters)
					continue;
				const auto& parts = shape->illumination->parts;
				const size_t triangles = shape->indices.size() / 3;
				samples.clear();
				for (size_t i = 0; i < parts.size(); ++i) {
					const auto& part = parts[i];
					if (!part.Glows())
						continue;
					TileColor glow, base;
					const bool plain = (part.flags & DX12::kIlluminationSelfLit) != 0;
					const bool ready = Load(part.glowPath, {}, glow);
					if (!(plain || Load(part.path, { kNeutral, kNeutral, kNeutral }, base)) || !ready) {
						loaded = false;
						continue;
					}
					const size_t last = i + 1 < parts.size() ? parts[i + 1].firstTriangle : triangles;
					SamplePart(*shape, part.firstTriangle, std::min(last, triangles), plain ? part.emission : part.emission * part.tint,
						glow, base, part.hasUV, samples);
				}
				AppendGlowEmitters(samples, *emitters);
			}
			if (emitters->size() > kMaxEmitters)
				emitters->resize(kMaxEmitters);
			result.store(std::move(emitters), std::memory_order_release);
			complete.store(loaded, std::memory_order_release);
		}
	};

	GlowingSurfaces::GlowingSurfaces() :
		state(std::make_shared<State>()) {}

	void GlowingSurfaces::Reset()
	{
		if (!observedScope)
			return;
		state = std::make_shared<State>();
		observed.reset();
		observedScope = 0;
	}

	std::shared_ptr<const GlowingSurfaces::Emitters> GlowingSurfaces::Get() const
	{
		return state->result.load(std::memory_order_acquire);
	}

	void GlowingSurfaces::Update(const std::shared_ptr<const SceneInputs>& inputs, uint32_t scope, uint32_t frame)
	{
		if (!inputs)
			return;
		if (observedScope != scope) {
			Reset();
			observedScope = scope;
		}
		const bool changed = observed.lock() != inputs;
		if (state->running.load(std::memory_order_acquire) || state->failed.load(std::memory_order_relaxed) ||
			(!changed && state->complete.load(std::memory_order_acquire)) || frame - lastAttempt < kRetryFrames)
			return;
		const auto scheduler = DX12::GetTaskScheduler();
		if (!scheduler)
			return;
		lastAttempt = frame;
		state->running.store(true, std::memory_order_release);
		const bool accepted = scheduler->TrySubmit(DX12::TaskLane::StaticGuide, [held = state, inputs] {
			try {
				held->Search(*inputs);
			} catch (const std::exception& error) {
				held->failed.store(true, std::memory_order_relaxed);
				logger::error("[Direct Lighting] Glowing surfaces are unavailable until the next reset: {}", error.what());
			} catch (...) {
				held->failed.store(true, std::memory_order_relaxed);
				logger::error("[Direct Lighting] Glowing surfaces are unavailable until the next reset.");
			}
			held->running.store(false, std::memory_order_release);
		});
		if (accepted)
			observed = inputs;
		else
			state->running.store(false, std::memory_order_release);
	}
}
