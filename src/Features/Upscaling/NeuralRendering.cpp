#include "NeuralRendering.h"

#include "Features/ReverseZ.h"
#include "Features/Upscaling.h"
#include "Globals.h"
#include "GpuPass.h"
#include "I18n/I18n.h"
#include "NeuralRendering/ActorRegion.h"
#include "NeuralRendering/Cadence.h"
#include "NeuralRendering/D3D12Interop.h"
#include "NeuralRendering/EyeMode.h"
#include "NeuralRendering/FoveaClip.h"
#include "NeuralRendering/Lifecycle.h"
#include "NeuralRendering/ModelScale.h"
#include "NeuralRendering/PeripheralCompression.h"
#include "NeuralRendering/Runtime.h"
#include "Profiler.h"
#include "State.h"
#include "Utils/ActorUtils.h"
#include "Utils/D3D.h"
#include "Utils/FileSystem.h"
#include "Utils/Game.h"
#include "Utils/IsolatedContextState.h"
#include "Utils/LazyShader.h"
#include "Utils/RegionOverlay.h"
#include "Utils/Subrect.h"
#include "Utils/UI.h"

#include <bit>
#include <chrono>
#include <span>

#define I18N_KEY_PREFIX "feature.upscaling.neural_rendering."

namespace
{
	/** @brief Active-status line; malformed braces in a translation fall back to the English text. */
	std::string FormatActiveStatus(const std::string& runtime)
	{
		try {
			return std::vformat(T(TKEY("status_active"), "Active (runtime {})"), std::make_format_args(runtime));
		} catch (const std::format_error&) {
			return std::format("Active (runtime {})", runtime);
		}
	}

	/** @brief A trackable actor, held by handle so the crop never dereferences a stale pointer. */
	struct RegionCandidate
	{
		RE::ActorHandle handle;
		float score;
	};

	/** @brief Absolute plugin directory the runtime loads from; the load and the panel's verdict must resolve it alike. */
	std::filesystem::path RuntimeDirectory()
	{
		return Util::PathHelpers::SafeAbsolute(Upscaling::streamline.pluginDir);
	}

	/** @brief Directory the selected runtime build loads from: the plugin directory, or its subfolder for a variant. */
	std::filesystem::path RuntimeDirectory(std::string_view variant)
	{
		return NR::RuntimeVariantDirectory(RuntimeDirectory(), variant);
	}

	/** @brief Short verdict a runtime build shows in the picker and on the debug page. */
	const char* RuntimeStateLabel(NR::RuntimeAvailability::State state)
	{
		switch (state) {
		case NR::RuntimeAvailability::State::kReady:
			return T(TKEY("runtime_state_validated"), "Validated");
		case NR::RuntimeAvailability::State::kUnvalidatedBuild:
			return T(TKEY("runtime_state_unverified"), "Unverified");
		case NR::RuntimeAvailability::State::kUnsupportedVersion:
			return T(TKEY("runtime_state_unsupported"), "Unsupported version");
		default:
			return T(TKEY("runtime_state_missing"), "Missing");
		}
	}

	/** @brief Name of a runtime build: the subfolder, or Default for the file in the Streamline folder. */
	std::string RuntimeBuildName(const std::string& variant)
	{
		return variant.empty() ? std::string(T(TKEY("runtime_variant_default"), "Default")) : variant;
	}

	/** @brief Combo entry for a runtime build, such as "310.8 (310.8.0.0, Validated)". */
	std::string RuntimeBuildLabel(const NeuralRendering::RuntimeBuild& build)
	{
		return std::format("{} ({}, {})", RuntimeBuildName(build.variant), build.availability.version.empty() ? "?" : build.availability.version, RuntimeStateLabel(build.availability.state));
	}

	/**
	 * @brief How to get a runtime the pass will load, for a verdict that found none it can use.
	 *        A missing file needs supplying; a rejected build needs replacing, never trusting it.
	 */
	const char* RuntimeFixHint(NR::RuntimeAvailability::State state)
	{
		if (state == NR::RuntimeAvailability::State::kMissing)
			return T(TKEY("runtime_missing_fix"), "Install nvngx_dlssnr.dll under Data\\Shaders\\Upscaling\\Streamline\\.");
		return T(TKEY("runtime_build_fix"), "Replace it with a validated 310.8 or 310.9 build of that file.");
	}

	/**
	 * @brief Projects an actor's world-space bound points into one eye's screen bounds.
	 *        The view-projection matrix takes camera-relative input, and the origin is per eye.
	 */
	Util::Region::ProjectionResult ProjectActorEyeBounds(const Util::BoundPoints& a_worldPoints, uint32_t a_eye, Util::Region::ScreenBounds& a_out)
	{
		const auto origin = Util::GetEyePosition(static_cast<int>(a_eye));
		const float3 eyeOrigin{ origin.x, origin.y, origin.z };
		Util::BoundPoints relative;
		for (const auto& point : a_worldPoints.View())
			relative.Add(point - eyeOrigin);
		return Util::Region::ProjectBounds(Util::GetCameraData(static_cast<int>(a_eye)).viewProjMat, relative.View(), a_out);
	}

	/**
	 * @brief Prominence of an actor this frame, as the best of its on-screen bounds over the eyes that see it.
	 *        Projection only: the line-of-sight rays stay in ProjectActorRegion, which runs on the
	 *        best-scoring candidates alone.
	 */
	float ActorProminenceScore(RE::Actor* a_actor, uint32_t a_eyes, bool a_incumbent)
	{
		const auto worldPoints = Util::GetActorBoundPoints(*a_actor, false);
		float best = 0.0f;
		for (uint32_t eye = 0; eye < a_eyes; ++eye) {
			Util::Region::ScreenBounds bounds;
			const auto projection = ProjectActorEyeBounds(worldPoints, eye, bounds);
			if (projection == Util::Region::ProjectionResult::kOffscreen)
				continue;
			if (projection == Util::Region::ProjectionResult::kBehindEye) {
				best = std::max(best, NR::ActorRegion::kEyePlaneCrossingScore * (a_incumbent ? NR::ActorRegion::kIncumbentScoreBonus : 1.0f));
				continue;
			}
			if (Util::Region::AreaFraction(bounds) < NR::ActorRegion::kMinVisibleAreaFraction)
				continue;
			best = std::max(best, NR::ActorRegion::ActorScore(bounds, a_incumbent));
		}
		return best;
	}

	/**
	 * @brief Projects an actor's bound into per-eye crops; false when no eye has a clear view of it,
	 *        so it cannot be tracked. An eye whose view is blocked keeps its own crop, and an eye the
	 *        bound misses takes the other eye's crop, so both eyes enhance the same scene area.
	 * @param a_actorBox Receives the same bound with no padding and no grid alignment: empty per eye
	 *        the projection missed, and the whole frame where the bound is behind the eye.
	 */
	bool ProjectActorRegion(RE::Actor* a_actor, Util::Region::StereoRegion& a_region, Util::Region::StereoRegion& a_actorBox,
		uint32_t a_eyeWidth, uint32_t a_eyeHeight, uint32_t a_eyes, uint32_t a_fit)
	{
		const Util::Subrect::PixelRegion frame{ 0, 0, a_eyeWidth, a_eyeHeight };
		a_region.eye.fill(frame);
		a_actorBox.eye.fill(Util::Region::kEmptyRegion);
		const auto& padding = a_fit == NR::Tuning::kRegionFitTight ? NR::ActorRegion::kTightPadding : NR::ActorRegion::kPadding;
		const auto worldPoints = Util::GetActorBoundPoints(*a_actor, true, NR::ActorRegion::kJointMargin);
		bool tracked = false;
		std::array<bool, 2> projected{};
		for (uint32_t eye = 0; eye < a_eyes; ++eye) {
			Util::Region::ScreenBounds bounds;
			const auto projection = ProjectActorEyeBounds(worldPoints, eye, bounds);
			if (projection == Util::Region::ProjectionResult::kOffscreen)
				continue;
			projected[eye] = true;
			tracked |= Util::IsActorVisibleFromEye(*a_actor, Util::GetEyePosition(static_cast<int>(eye)));
			if (projection == Util::Region::ProjectionResult::kBehindEye) {
				a_actorBox.eye[eye] = frame;
				continue;
			}
			const auto crop = Util::Region::PixelRegionFromBounds(bounds, a_eyeWidth, a_eyeHeight, padding);
			if (crop.w && crop.h)
				a_region.eye[eye] = crop;
			a_actorBox.eye[eye] = Util::Region::PixelRegionFromBounds(bounds, a_eyeWidth, a_eyeHeight,
				NR::ActorRegion::kTightPadding, Util::Region::kNoPixelAlignment);
		}
		Util::Region::CopyCropToUnprojectedEyes(a_region, projected, a_eyeWidth, a_eyeHeight);
		a_actorBox.active = tracked;
		return tracked;
	}

	/** @brief Pass-to-pass timing ratio above which a calibration result is flagged as unsteady. */
	constexpr float kCalibrationUnstableRatio = 1.5f;

	/** @brief Widest the settings-panel region preview is drawn, in ImGui pixels. */
	constexpr float kRegionPreviewMaxWidth = 400.0f;

	/** @brief Bytes in one MiB, for the model memory line. */
	constexpr uint64_t kBytesPerMebibyte = 1024ull * 1024ull;

	/** @brief Rectangles the preview can draw: a crop and an actor box per eye. */
	constexpr size_t kMaxPreviewRegions = 4;

	/** @brief Width the debug region overlay draws the crop outline at, in NR render-resolution pixels. */
	constexpr float kRegionOutlineThicknessPixels = 3.0f;

	/** @brief Brightness difference, in stops, at which a guided model-size gain sample's weight falls by 1/e. */
	constexpr float kModelGuideSigmaStops = 0.5f;

	/** @brief Blank pixels between the two eyes in the side-by-side model image. */
	constexpr uint32_t kSbsGutterPixels = 32;

	/** @brief Colour the preview draws the tracked actor's projected box in; the shader outline uses the same yellow. */
	constexpr ImU32 kActorBoxPreviewColor = IM_COL32(255, 255, 0, 255);
}

struct NeuralRendering::Impl
{
	NR::D3D12Interop interop;
	NR::Runtime runtime;
	struct Eye
	{
		std::unique_ptr<WrappedResource> color, depth, motion, output;
		/** @brief The eye's motion shifted by the crop's move since the model last ran; the game's motion stays untouched for the gain reuse. */
		std::unique_ptr<WrappedResource> cropMotion;
		bool cropMotionActive = false;
		/** @brief The model's own inputs and output at the reduced model size; created only while the model runs below the eye size. */
		std::unique_ptr<WrappedResource> lowColor, lowDepth, lowMotion, lowOutput;
		/** @brief DLSSNR.ControlMask built from the Masks2 category lane; created only while the material mask is bound. */
		std::unique_ptr<WrappedResource> materialMask;
		bool materialMaskIdentity = false;
		NR::FrameParameters frame;
		std::unique_ptr<Texture2D> resolved, toneData;
		/** @brief Eye-stagger history: the model frame's log input luma and tone delta, its depth guide, and the proxy a reuse frame feeds the composite. Allocated only while the stagger can run. */
		std::unique_ptr<Texture2D> gainHistory, depthHistory, reuseOutput;
		/** @brief Motion from a reused pixel back to the stored gain, written on every reuse frame and read on the next. */
		std::array<std::unique_ptr<Texture2D>, 2> chainedMotion;
		uint32_t chainedMotionLatest = 0;
		uint64_t chainedMotionFrame = NR::Cadence::kNoModelFrame;
		DirectX::SimpleMath::Vector3 position{}, forward{};
	};
	std::array<Eye, 2> eyes;
	winrt::com_ptr<ID3D11DeviceContext1> context;
	/** @brief Unavailable under RenderDoc; NR then saves and clears only the compute bindings it uses. */
	Util::IsolatedContextState isolation;
	struct ComputeBindings
	{
		static constexpr UINT kBuffers = D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT;
		static constexpr UINT kViews = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;
		static constexpr UINT kSamplers = D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT;
		static constexpr UINT kUavs = D3D11_PS_CS_UAV_REGISTER_COUNT;
		winrt::com_ptr<ID3D11ComputeShader> shader;
		std::array<ID3D11Buffer*, kBuffers> buffers{};
		std::array<UINT, kBuffers> bufferFirstConstants{};
		std::array<UINT, kBuffers> bufferConstantCounts{};
		std::array<ID3D11ShaderResourceView*, kViews> views{};
		std::array<ID3D11SamplerState*, kSamplers> samplers{};
		std::array<ID3D11UnorderedAccessView*, kUavs> uavs{};

		static void Clear(ID3D11DeviceContext* ctx)
		{
			static constexpr std::array<ID3D11Buffer*, kBuffers> noBuffers{};
			static constexpr std::array<ID3D11ShaderResourceView*, kViews> noViews{};
			static constexpr std::array<ID3D11SamplerState*, kSamplers> noSamplers{};
			static constexpr std::array<ID3D11UnorderedAccessView*, kUavs> noUavs{};
			ctx->CSSetShader(nullptr, nullptr, 0);
			ctx->CSSetConstantBuffers(0, kBuffers, noBuffers.data());
			ctx->CSSetShaderResources(0, kViews, noViews.data());
			ctx->CSSetSamplers(0, kSamplers, noSamplers.data());
			ctx->CSSetUnorderedAccessViews(0, kUavs, noUavs.data(), nullptr);
		}
		void Save(ID3D11DeviceContext1* ctx)
		{
			ctx->CSGetShader(shader.put(), nullptr, nullptr);
			ctx->CSGetConstantBuffers1(0, kBuffers, buffers.data(), bufferFirstConstants.data(), bufferConstantCounts.data());
			ctx->CSGetShaderResources(0, kViews, views.data());
			ctx->CSGetSamplers(0, kSamplers, samplers.data());
			ctx->CSGetUnorderedAccessViews(0, kUavs, uavs.data());
		}
		void Restore(ID3D11DeviceContext1* ctx)
		{
			static constexpr std::array<UINT, kUavs> keepCounts = []() {
				std::array<UINT, kUavs> counts{};
				counts.fill(~0u);
				return counts;
			}();
			Clear(ctx);
			ctx->CSSetShader(shader.get(), nullptr, 0);
			ctx->CSSetConstantBuffers1(0, kBuffers, buffers.data(), bufferFirstConstants.data(), bufferConstantCounts.data());
			ctx->CSSetShaderResources(0, kViews, views.data());
			ctx->CSSetSamplers(0, kSamplers, samplers.data());
			ctx->CSSetUnorderedAccessViews(0, kUavs, uavs.data(), keepCounts.data());
			for (auto* buffer : buffers)
				if (buffer)
					buffer->Release();
			for (auto* view : views)
				if (view)
					view->Release();
			for (auto* sampler : samplers)
				if (sampler)
					sampler->Release();
			for (auto* uav : uavs)
				if (uav)
					uav->Release();
			*this = {};
		}
	};

	void ClearPipeline()
	{
		if (!isolation.Available())
			ComputeBindings::Clear(context.get());
		else
			context->ClearState();
	}
	winrt::com_ptr<ID3D11SamplerState> linearSampler;
	Util::LazyShader<ID3D11ComputeShader> prepareColor, prepareToneData, compositeColor, materialMaskShader, storeGain, reuseGain, downsampleLow, expandLow, offsetMotion;
	std::array<Util::LazyShader<ID3D11ComputeShader>, 2> expandRgb;
	NR::Reconstruction::Mode reconstructionMode = NR::Reconstruction::Mode::Native;
	bool reconstructionFallback = false;
	/** @brief Cbuffer CategoryMaskCS.hlsl reads: the eye extent, the stereo offset, the softness radius and the eight strengths and structure strengths. */
	struct alignas(16) CategoryMaskData
	{
		uint32_t width, height, eyeOffsetX, edgeSoftness;
		float4 strengthsA;
		float4 strengthsB;
		float4 structureA;
		float4 structureB;
	};
	static_assert(offsetof(CategoryMaskData, strengthsA) == 16);
	static_assert(offsetof(CategoryMaskData, strengthsB) == 32);
	static_assert(offsetof(CategoryMaskData, structureA) == 48);
	static_assert(offsetof(CategoryMaskData, structureB) == 64);
	static_assert(sizeof(CategoryMaskData) == 80);
	struct alignas(16) ColorTransferData
	{
		uint32_t width, height, eyeOffsetX, hasExposure = 0;
		uint32_t conversionMode = 0, exposureMode = 0, compositeMode = 0, maskMode = 0;
		uint32_t visualMode = 0;
		float exposureCompensation = 1.0f, exposureMin = 1.0f, exposureMax = 1.0f, manualExposure = 1.0f;
		float differenceStrength = 1.0f, splitPosition = 0.5f;
		float dynamicRangePadding = 0.0f;
		float4 dynamicRangeProtect{};
		float toneLowStrength = 1.0f, toneRadius = 1.0f, toneHighStrength = 1.0f;
		uint32_t hasToneData = 0;
		uint32_t regionBaseX = 0, regionBaseY = 0, regionWidth = 0, regionHeight = 0;
		uint32_t regionOverlayEnabled = 0;
		float regionOutlineThickness = kRegionOutlineThicknessPixels;
		uint32_t regionActorBaseX = 0, regionActorBaseY = 0, regionActorWidth = 0, regionActorHeight = 0;
		float colorStrength = 0.0f;
		uint32_t materialSelectionEnabled = 0;
		// Per-category tone multipliers, Skin..Landscape in .x; the 16-byte rows mirror
		// ColorTransferCS.hlsl's float4 CategoryStrength[5].
		float4 categoryStrength[5]{};
		uint32_t materialMapEnabled = 0, materialMapMode = 0, materialMapFilter = 0, materialMapStrengthBound = 0;
		float4 materialStrengthsA{};
		float4 materialStrengthsB{};
		uint32_t materialEdgeSoftness = 0;
		uint32_t pad[3]{};
	};
	static_assert(offsetof(ColorTransferData, dynamicRangeProtect) == 64);
	static_assert(offsetof(ColorTransferData, toneLowStrength) == 80);
	static_assert(offsetof(ColorTransferData, toneRadius) == 84);
	static_assert(offsetof(ColorTransferData, toneHighStrength) == 88);
	static_assert(offsetof(ColorTransferData, hasToneData) == 92);
	static_assert(offsetof(ColorTransferData, regionBaseX) == 96);
	static_assert(offsetof(ColorTransferData, regionOverlayEnabled) == 112);
	static_assert(offsetof(ColorTransferData, regionOutlineThickness) == 116);
	static_assert(offsetof(ColorTransferData, regionActorBaseX) == 120);
	static_assert(offsetof(ColorTransferData, regionActorHeight) == 132);
	static_assert(offsetof(ColorTransferData, colorStrength) == 136);
	static_assert(offsetof(ColorTransferData, materialSelectionEnabled) == 140);
	static_assert(offsetof(ColorTransferData, categoryStrength) == 144);
	static_assert(offsetof(ColorTransferData, materialMapEnabled) == 224);
	static_assert(offsetof(ColorTransferData, materialMapStrengthBound) == 236);
	static_assert(offsetof(ColorTransferData, materialStrengthsA) == 240);
	static_assert(offsetof(ColorTransferData, materialStrengthsB) == 256);
	static_assert(offsetof(ColorTransferData, materialEdgeSoftness) == 272);
	static_assert(sizeof(ColorTransferData) == 288);
	// ModeValues.hlsli carries these numbers for ColorTransferCS.hlsl's tint.
	static_assert(static_cast<uint32_t>(NR::MaterialMap::Mode::kCategory) == 0);
	static_assert(static_cast<uint32_t>(NR::MaterialMap::Mode::kStrength) == 1);
	/** @brief Cbuffer GainReuseCS.hlsl reads alongside the color-transfer block. */
	struct alignas(16) GainReuseData
	{
		float4 cameraData{};         ///< The projection terms SharedData carries; the guide's own depth is a raw value.
		uint32_t depthReversed = 0;  ///< True when the guide holds reverse-Z depth, which Feature 18 is told separately.
		uint32_t crossEye = 0;       ///< True when the other eye's stored gain is bound for a rejected sample to fall back on.
		uint32_t chainMotion = 0;    ///< True when the previous frame also reused, so its chained motion is walked too.
		uint32_t pad = 0;
		DirectX::SimpleMath::Matrix stereoMap;  ///< Column-vector map from this eye's clip space to the other eye's, the engine's own eye-to-eye conversion folded into one matrix.
	};
	static_assert(offsetof(GainReuseData, depthReversed) == 16);
	static_assert(offsetof(GainReuseData, crossEye) == 20);
	static_assert(offsetof(GainReuseData, chainMotion) == 24);
	static_assert(offsetof(GainReuseData, stereoMap) == 32);
	static_assert(sizeof(GainReuseData) == 96);
	std::unique_ptr<ConstantBuffer> colorBuffer;
	std::unique_ptr<ConstantBuffer> categoryMaskBuffer;
	std::unique_ptr<ConstantBuffer> gainReuseBuffer;
	/** @brief Cbuffer LowResCS.hlsl reads alongside the color-transfer block. */
	struct alignas(16) LowResData
	{
		uint32_t lowWidth, lowHeight, guideWidth, guideHeight;
		float guideSigma;
		uint32_t guided;
		uint32_t pad[2]{};
	};
	static_assert(sizeof(LowResData) == 32);
	std::unique_ptr<ConstantBuffer> lowResBuffer;
	/** @brief Cbuffer MotionOffsetCS.hlsl reads. */
	struct alignas(16) MotionOffsetData
	{
		uint32_t width, height;
		float shiftX, shiftY;
	};
	static_assert(sizeof(MotionOffsetData) == 16);
	std::unique_ptr<ConstantBuffer> motionOffsetBuffer;
	/** @brief Crop each eye's model last evaluated with; empty until it has, and while no crop applies. */
	std::array<Util::Subrect::PixelRegion, 2> modelCrop{};
	struct alignas(16) PeripheralData
	{
		NR::PeripheralMapping mapping;
		uint32_t modelX, modelY, modelWidth, modelHeight;
	};
	static_assert(sizeof(PeripheralData) == 32);
	std::unique_ptr<ConstantBuffer> peripheralBuffer;
	bool peripheralResourcesFailed = false;
	NR::PeripheralCompressionPlan peripheralPlan;
	std::array<Util::LazyShader<ID3D11ComputeShader>, 2> downsamplePeripheral;
	Util::LazyShader<ID3D11ComputeShader> expandPeripheral;
	bool peripheralDepthReversed = false;
	/** @brief Per-eye eye-stagger schedule and the gains it may reuse; cleared by any history reset. */
	NR::Cadence::State cadence;
	/** @brief Whether the last frame's composite reads each eye's synthesized proxy instead of the model output. */
	std::array<bool, 2> reuseFrame{};
	/** @brief True while the stagger runs this frame, so the composite and the status report agree with the schedule. */
	bool staggerActive = false;
	/** @brief Frame generation's block on the stagger is logged once per activation, not once per frame. */
	bool frameGenerationBlocked = false;
	/** @brief Material-strength switch the persistent eye features were last created with; drives recreation. */
	bool materialStrengthOn = false;
	/** @brief The graded control mask is bound for the evaluate now in flight, so a fault belongs to it. */
	bool materialMaskInFlight = false;
	/** @brief The frame applies graded protection through the provider or compositor. */
	bool materialStrengthBound = false;
	/** @brief Reduced models apply source-aligned material strengths in the existing composite. */
	bool materialStrengthComposite = false;
	/** @brief The source-resolution compositor could not read the material lane this session. */
	bool materialCompositeDegraded = false;
	/** @brief Latched setup failure: the material lane or the alpha texture is unusable for this session. */
	bool materialStrengthDegraded = false;
	std::unique_ptr<Texture2D> original;
	std::unique_ptr<ConstantBuffer> encodeBuffer;
	std::array<std::unique_ptr<Texture2D>, 2> encodeMasks;
	uint32_t width = 0, height = 0, guideWidth = 0, guideHeight = 0, eyeCount = 0, lastFrame = UINT32_MAX;
	/** @brief Model size when the model runs below the eye size; zero when it runs at the eye size. */
	uint32_t lowWidth = 0, lowHeight = 0;
	/** @brief Evaluates both eyes as one side-by-side image on a single instance. */
	bool sbsEnabled = false;
	/** @brief Size of the side-by-side texture set, which the eyes' crops or model sizes decide; zero while none exists. */
	uint32_t sbsWidth = 0, sbsHeight = 0;
	bool sbsNeedsClear = false;
	/** @brief The part of each eye the side-by-side image holds this frame, in the pixels of the textures it is copied from. */
	std::array<Util::Subrect::PixelRegion, 2> sbsCrop{};
	/** @brief Crop sizes the packed image was last laid out for; a change moves the gutter even when the total size is the same. */
	std::array<uint32_t, 4> sbsLayout{};
	/** @brief Model inputs and output of both eyes side by side, which the single instance evaluates. */
	struct SbsHost
	{
		std::unique_ptr<WrappedResource> color, depth, motion, output;
	} sbsHost;
	/** @brief Both eyes' material mask side by side, for the single-instance evaluation. */
	std::unique_ptr<WrappedResource> sbsMask;
	/** @brief Crop of the last frame NR evaluated; inactive means it covered the whole frame. */
	Util::Region::StereoRegion lastRegion;
	/** @brief Crop this frame's evaluation uses, published by the main thread and read by TransferColor. */
	Util::Region::StereoRegion region;
	/** @brief The tracked actor's unpadded projected box, published alongside the crop and drawn by the overlay. */
	Util::Region::StereoRegion actorBox;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	bool ready = false, failed = false;
	/** @brief Set from the tuning before Initialize; lets a 310.8.x build outside the pinned digests load. */
	bool allowUnverifiedRuntime = false;
	/** @brief Set from the tuning before Initialize; the runtime subfolder to load, empty for the default file. */
	std::string runtimeVariant;
	uint32_t lastDiagnosticOptions = 0;
	uint32_t lastModelPreset = 0;
	uint32_t debugOptions = 0;
	NR::Diagnostics::ColorConversion conversionMode = NR::Diagnostics::ColorConversion::Production;
	NR::Diagnostics::ExposureMode exposureMode = NR::Diagnostics::ExposureMode::Production;
	NR::Diagnostics::CompositeMode compositeMode = NR::Diagnostics::CompositeMode::Production;
	NR::Diagnostics::VisualMode visualMode = NR::Diagnostics::VisualMode::None;
	float manualExposure = 1.0f, differenceStrength = 1.0f, splitPosition = 0.5f;
	float shadowProtect = 0.0f, highlightProtect = 0.0f;
	float toneLowStrength = 1.0f, toneRadius = 1.0f, toneHighStrength = 1.0f;
	/** @brief Share of the model's colour shift the composite applies, from the tuning. */
	float colorStrength = 0.0f;
	/** @brief Per-category tone multipliers from the tuning, consumed by TransferColor's cbuffer. */
	std::array<float, 5> categoryToneStrength{ 1.0f, 1.0f, 1.0f, 1.0f, 1.0f };
	bool useResolutionMotionScale = true;
	/** @brief Draws the evaluated crop outline into the composite; read from the tuning each NR frame. */
	bool regionOverlay = false;
	/** @brief Material-map tint of the last frame, read from the tuning: the switch, the mode and the category filter. */
	bool materialMapEnabled = false;
	uint32_t materialMapMode = 0, materialMapFilter = NR::MaterialMap::kAllCategories;
	/** @brief Per-category by-material strengths of the last frame, in NeuralRenderingCategory id order. */
	std::array<float, NR::MaterialStrength::kCount> materialMapStrength{};
	uint32_t materialEdgeSoftness = 0;
	NR::Diagnostics* captureDiagnostics = nullptr;
	uint32_t captureFrame = UINT32_MAX;

	~Impl()
	{
		// Static destruction, where the interop wait can block on a GPU that is already gone.
		if (NR::processTerminating.load(std::memory_order_relaxed))
			return;
		try {
			interop.Drain();
		} catch (...) {
			logger::warn("[NeuralRendering] Device unavailable during resource retirement");
		}
	}

	void Initialize()
	{
		interop.Initialize();
		// Reuse the interfaces the interop already queried: they are the same device and context, and
		// the derived types satisfy the context-state and sampler calls below. Re-querying for the
		// base interfaces fails with E_NOINTERFACE on a device a Streamline wrapper fronts.
		auto* device = interop.Device1();
		if (!device || !interop.Context1())
			throw std::runtime_error("NR needs a D3D11.1 device and immediate context");
		context.copy_from(interop.Context1());
		isolation.Initialize(device, context.get(), "NeuralRendering::ContextState");
		D3D11_SAMPLER_DESC samplerDesc{};
		samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		samplerDesc.AddressU = samplerDesc.AddressV = samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
		samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
		DX::ThrowIfFailed(globals::d3d::device->CreateSamplerState(&samplerDesc, linearSampler.put()));
		Util::SetResourceName(linearSampler.get(), "NeuralRendering::LinearClamp Sampler");
		encodeBuffer = std::make_unique<ConstantBuffer>(ConstantBufferDesc<Upscaling::UpscalingDataCB>(), "NeuralRendering::Encode CB");
		colorBuffer = std::make_unique<ConstantBuffer>(ConstantBufferDesc<ColorTransferData>(), "NeuralRendering::ColorTransfer CB");
		categoryMaskBuffer = std::make_unique<ConstantBuffer>(ConstantBufferDesc<CategoryMaskData>(), "NeuralRendering::CategoryMask CB");
		gainReuseBuffer = std::make_unique<ConstantBuffer>(ConstantBufferDesc<GainReuseData>(), "NeuralRendering::GainReuse CB");
		lowResBuffer = std::make_unique<ConstantBuffer>(ConstantBufferDesc<LowResData>(), "NeuralRendering::LowRes CB");
		motionOffsetBuffer = std::make_unique<ConstantBuffer>(ConstantBufferDesc<MotionOffsetData>(), "NeuralRendering::MotionOffset CB");
		runtime.Initialize(interop.Device(), RuntimeDirectory(runtimeVariant), globals::state->IsDeveloperMode(), allowUnverifiedRuntime);
		ready = true;
	}

	/**
	 * @brief Releases the per-frame pass resources, keeping the D3D12 device and NGX instance.
	 *        Rebuilding those costs a driver-level re-init; the textures do not.
	 */
	void ReleasePassResources()
	{
		interop.Drain();
		runtime.ResetFeatures();
		eyes = {};
		original.reset();
		encodeMasks = {};
		materialMaskInFlight = materialStrengthBound = materialStrengthComposite = false;
		width = height = guideWidth = guideHeight = eyeCount = lowWidth = lowHeight = 0;
		sbsWidth = sbsHeight = 0;
		sbsMask.reset();
		sbsHost = {};
		format = DXGI_FORMAT_UNKNOWN;
		lastFrame = UINT32_MAX;
		lastRegion = {};
		modelCrop = {};
		cadence = {};
		reuseFrame = {};
		staggerActive = false;
	}

	/** @brief True while pass resources for a render size exist and can be released. */
	bool HasPassResources() const { return eyeCount != 0; }

	/** @brief Translates the existing source crop without changing the source-space composite mask. */
	Util::Subrect::PixelRegion ModelRegion(uint32_t eye) const
	{
		const uint32_t modelWidth = lowWidth ? lowWidth : width, modelHeight = lowWidth ? lowHeight : height;
		const Util::Subrect::PixelRegion full{ 0, 0, modelWidth, modelHeight };
		if (!region.active || (lowWidth && !peripheralPlan.Active()))
			return full;
		const auto crop = Util::Region::ClampToFrame(region.eye[eye], width, height);
		if (!crop.w || !crop.h)
			return Util::Region::kEmptyRegion;
		if (!peripheralPlan.Active())
			return crop;
		const auto [lower, upper] = peripheralPlan.mapping.TargetBounds(
			{ float(crop.x) / width, float(crop.y) / height }, { float(crop.x + crop.w) / width, float(crop.y + crop.h) / height });
		return Util::Region::PixelRegionFromBounds({ lower[0], lower[1], upper[0], upper[1] }, modelWidth, modelHeight,
			{ 0.0f, 1.0f, 1.0f, 1.0f }, NR::kModelExtentAlignment);
	}

	/** @brief Publishes this frame's crop for one eye; every kernel that reads a neural sample needs it. */
	void SetRegion(ColorTransferData& a_data, uint32_t a_eye) const
	{
		if (region.active) {
			const auto& crop = region.eye[a_eye];
			a_data.regionBaseX = crop.x;
			a_data.regionBaseY = crop.y;
			a_data.regionWidth = crop.w;
			a_data.regionHeight = crop.h;
		}
		if (actorBox.active) {
			const auto& box = actorBox.eye[a_eye];
			a_data.regionActorBaseX = box.x;
			a_data.regionActorBaseY = box.y;
			a_data.regionActorWidth = box.w;
			a_data.regionActorHeight = box.h;
		}
	}

	void EnsureResources(uint32_t w, uint32_t h, uint32_t gw, uint32_t gh, uint32_t count, DXGI_FORMAT colorFormat, bool force, uint32_t lw, uint32_t lh)
	{
		if (!force && width == w && height == h && guideWidth == gw && guideHeight == gh && eyeCount == count && format == colorFormat && lowWidth == lw && lowHeight == lh)
			return;
		ReleasePassResources();
		D3D11_TEXTURE2D_DESC maskDesc{};
		maskDesc.Width = gw;
		maskDesc.Height = gh;
		maskDesc.Format = DXGI_FORMAT_R8_UNORM;
		maskDesc.MipLevels = maskDesc.ArraySize = maskDesc.SampleDesc.Count = 1;
		maskDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
		D3D11_UNORDERED_ACCESS_VIEW_DESC maskUAV{};
		maskUAV.Format = maskDesc.Format;
		maskUAV.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
		for (uint32_t i = 0; i < encodeMasks.size(); ++i) {
			encodeMasks[i] = std::make_unique<Texture2D>(maskDesc, std::format("NeuralRendering::EncodeMask{}", i).c_str());
			encodeMasks[i]->CreateUAV(maskUAV);
		}
		D3D11_TEXTURE2D_DESC colorDesc = maskDesc;
		colorDesc.Width = w * count;
		colorDesc.Height = h;
		colorDesc.Format = colorFormat;
		colorDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = colorFormat;
		srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srv.Texture2D.MipLevels = 1;
		original = std::make_unique<Texture2D>(colorDesc, "NeuralRendering::OriginalHDR");
		original->CreateSRV(srv);
		colorDesc.Width = w;
		colorDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
		D3D11_UNORDERED_ACCESS_VIEW_DESC colorUAV = maskUAV;
		colorUAV.Format = colorFormat;
		for (uint32_t i = 0; i < count; ++i) {
			auto& eye = eyes[i];
			const auto name = std::format("NeuralRendering::Eye{}", i);
			eye.resolved = std::make_unique<Texture2D>(colorDesc, (name + " ResolvedHDR").c_str());
			eye.resolved->CreateUAV(colorUAV);
			eye.color = interop.CreateTexture(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, name + " HDRInput");
			eye.depth = interop.CreateTexture(gw, gh, DXGI_FORMAT_R32_FLOAT, name + " Depth");
			eye.motion = interop.CreateTexture(gw, gh, DXGI_FORMAT_R16G16_FLOAT, name + " Motion");
			eye.cropMotion = interop.CreateTexture(gw, gh, DXGI_FORMAT_R16G16_FLOAT, name + " CropMotion");
			eye.output = interop.CreateTexture(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, name + " HDROutput");
			if (lw) {
				eye.lowColor = interop.CreateTexture(lw, lh, DXGI_FORMAT_R16G16B16A16_FLOAT, name + " LowHDRInput");
				eye.lowDepth = interop.CreateTexture(lw, lh, DXGI_FORMAT_R32_FLOAT, name + " LowDepth");
				eye.lowMotion = interop.CreateTexture(lw, lh, DXGI_FORMAT_R16G16_FLOAT, name + " LowMotion");
				eye.lowOutput = interop.CreateTexture(lw, lh, DXGI_FORMAT_R16G16B16A16_FLOAT, name + " LowHDROutput");
			}
		}
		width = w;
		height = h;
		guideWidth = gw;
		guideHeight = gh;
		lowWidth = lw;
		lowHeight = lh;
		logger::debug("[NeuralRendering] Render-resolution NR {}x{}, guides {}x{}, model {}x{}, eyes {}", w, h, gw, gh, lw ? lw : w, lw ? lh : h, count);
		eyeCount = count;
		format = colorFormat;
	}

	uint32_t UpdateFrame(uint32_t i, uint32_t reset, NR::Diagnostics::Frame& diagnostic)
	{
		auto& eye = eyes[i];
		auto& cached = globals::game::frameBufferCached;
		const auto inverseView = cached.GetCameraViewInverse(i).Transpose();
		const auto projection = cached.GetCameraProjUnjittered(i).Transpose();
		const auto adjusted = cached.GetCameraPosAdjust(i);
		const DirectX::SimpleMath::Vector3 position{ adjusted.x, adjusted.y, adjusted.z };
		const DirectX::SimpleMath::Vector3 forward{ inverseView._31, inverseView._32, inverseView._33 };
		auto& sample = diagnostic.camera[i];
		const auto enginePrevious = cached.GetCameraPreviousPosAdjust(i);
		sample.position = { position.x, position.y, position.z };
		sample.previous = { eye.position.x, eye.position.y, eye.position.z };
		sample.enginePrevious = { enginePrevious.x, enginePrevious.y, enginePrevious.z };
		sample.viewTranslation = { inverseView._41, inverseView._42, inverseView._43 };
		sample.distance = (position - eye.position).Length();
		sample.directionDot = forward.Dot(eye.forward);
		sample.projectionDelta = std::max(std::abs(projection._11 - eye.frame.viewToClip._11), std::abs(projection._22 - eye.frame.viewToClip._22));
		uint32_t cameraReset = 0;
		if ((position - eye.position).LengthSquared() > NR::kCameraCutDistance * NR::kCameraCutDistance)
			cameraReset |= NR::Diagnostics::CameraPosition;
		if (forward.Dot(eye.forward) < NR::kCameraCutDirectionDot)
			cameraReset |= NR::Diagnostics::CameraDirection;
		if (std::abs(projection._11 - eye.frame.viewToClip._11) > NR::kProjectionCutThreshold ||
			std::abs(projection._22 - eye.frame.viewToClip._22) > NR::kProjectionCutThreshold)
			cameraReset |= NR::Diagnostics::Projection;
		sample.detected = cameraReset;
		if (diagnostic.options & NR::Diagnostics::ApplyCameraCuts) {
			if (diagnostic.options & NR::Diagnostics::IgnorePosition)
				cameraReset &= ~NR::Diagnostics::CameraPosition;
			reset |= cameraReset;
		}
		if (diagnostic.options & NR::Diagnostics::ForceReset)
			reset |= NR::Diagnostics::Requested;
		eye.frame.reset = reset != 0;
		eye.position = position;
		eye.forward = forward;
		eye.frame.worldToView = inverseView.Invert();
		eye.frame.viewToClip = projection;
		const auto jitter = globals::features::upscaling.jitter;
		eye.frame.jitterX = NR::SanitizeJitter(-jitter.x);
		eye.frame.jitterY = NR::SanitizeJitter(-jitter.y);
		eye.frame.frameTimeMs = NR::SanitizeFrameTimeMs(*globals::game::deltaTime * 1000.0f);
		eye.frame.feedCameraData = (diagnostic.options & NR::Diagnostics::FeedCameraData) != 0;
		if (diagnostic.options & NR::Diagnostics::ZeroJitter)
			eye.frame.jitterX = eye.frame.jitterY = 0;
		sample.jitterX = eye.frame.jitterX;
		sample.jitterY = eye.frame.jitterY;
		sample.frameTimeMs = eye.frame.frameTimeMs;
		return reset;
	}

	void Transition(ID3D12GraphicsCommandList* commands, Eye& eye, bool enter, bool low = false)
	{
		const auto& motion = low ? eye.lowMotion : (eye.cropMotionActive ? eye.cropMotion : eye.motion);
		TransitionResources(commands, { (low ? eye.lowColor : eye.color)->resource.get(), (low ? eye.lowDepth : eye.depth)->resource.get(), motion->resource.get(), (low ? eye.lowOutput : eye.output)->resource.get(), eye.materialMask ? eye.materialMask->resource.get() : nullptr },
			enter);
	}

	/** @brief Moves a model's color, depth, motion, output and optional control mask between the D3D11 owner state and what the model reads and writes. */
	void TransitionResources(ID3D12GraphicsCommandList* commands, const std::array<ID3D12Resource*, 5>& resources, bool enter)
	{
		const D3D12_RESOURCE_STATES states[5]{
			D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
			D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
			D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
		};
		D3D12_RESOURCE_BARRIER barriers[5]{};
		uint32_t count = 0;
		for (uint32_t i = 0; i < 5; ++i) {
			if (!resources[i])
				continue;
			barriers[count].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			barriers[count].Transition = { resources[i], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
				enter ? D3D12_RESOURCE_STATE_COMMON : states[i], enter ? states[i] : D3D12_RESOURCE_STATE_COMMON };
			++count;
		}
		commands->ResourceBarrier(count, barriers);
	}

	bool NeedsToneData() const
	{
		const bool showBands = visualMode == NR::Diagnostics::VisualMode::ToneLow || visualMode == NR::Diagnostics::VisualMode::ToneHigh;
		const bool useTone = compositeMode == NR::Diagnostics::CompositeMode::Production || visualMode == NR::Diagnostics::VisualMode::ToneLowGain;
		return toneRadius > 0.01f && (showBands || (useTone && toneLowStrength != toneHighStrength));
	}

	/** @brief Queues every shader and returns whether none is still compiling; a failed one stays null for its pass to report. */
	bool ShadersSettled()
	{
		prepareToneData.Get(L"Data/Shaders/Upscaling/NeuralRendering/ColorTransferCS.hlsl", {}, "cs_5_0", "PrepareToneData", "NeuralRendering::PrepareToneData CS");
		storeGain.Get(L"Data/Shaders/Upscaling/NeuralRendering/GainReuseCS.hlsl", {}, "cs_5_0", "StoreGain", "NeuralRendering::StoreGain CS");
		reuseGain.Get(L"Data/Shaders/Upscaling/NeuralRendering/GainReuseCS.hlsl", {}, "cs_5_0", "ReuseGain", "NeuralRendering::ReuseGain CS");
		offsetMotion.Get(L"Data/Shaders/Upscaling/NeuralRendering/MotionOffsetCS.hlsl", {}, "cs_5_0", "Offset", "NeuralRendering::MotionOffset CS");
		downsamplePeripheral[globals::features::reverseZ.IsActive()].Get(L"Data/Shaders/Upscaling/NeuralRendering/LowResCS.hlsl", { { "NR_PERIPHERAL_COMPRESSION", "1" } }, "cs_5_0", "Downsample", "NeuralRendering::PeripheralDownsample CS");
		expandPeripheral.Get(L"Data/Shaders/Upscaling/NeuralRendering/LowResCS.hlsl", { { "NR_PERIPHERAL_COMPRESSION", "1" } }, "cs_5_0", "ExpandGain", "NeuralRendering::PeripheralExpand CS");
		downsampleLow.Get(L"Data/Shaders/Upscaling/NeuralRendering/LowResCS.hlsl", {}, "cs_5_0", "Downsample", "NeuralRendering::Downsample CS");
		expandRgb[1].Get(L"Data/Shaders/Upscaling/NeuralRendering/LowResCS.hlsl", { { "NR_RGB_GUIDED_RECONSTRUCTION", "1" }, { "NR_PERIPHERAL_COMPRESSION", "1" } }, "cs_5_0", "ExpandGain", "NeuralRendering::ExpandRgbGain CS");
		expandRgb[0].Get(L"Data/Shaders/Upscaling/NeuralRendering/LowResCS.hlsl", { { "NR_RGB_GUIDED_RECONSTRUCTION", "1" } }, "cs_5_0", "ExpandGain", "NeuralRendering::ExpandRgbGain CS");
		expandLow.Get(L"Data/Shaders/Upscaling/NeuralRendering/LowResCS.hlsl", {}, "cs_5_0", "ExpandGain", "NeuralRendering::ExpandGain CS");
		materialMaskShader.Get(L"Data/Shaders/Upscaling/NeuralRendering/CategoryMaskCS.hlsl", {}, "cs_5_0", "main", "NeuralRendering::CategoryMask CS");
		prepareColor.Get(L"Data/Shaders/Upscaling/NeuralRendering/ColorTransferCS.hlsl", {}, "cs_5_0", "Prepare", "NeuralRendering::PrepareColor CS");
		compositeColor.Get(L"Data/Shaders/Upscaling/NeuralRendering/ColorTransferCS.hlsl", {}, "cs_5_0", "Composite", "NeuralRendering::CompositeHDR CS");
		const auto settled = [](const auto& shader) { return !shader.Pending(); };
		return settled(prepareColor) && settled(prepareToneData) && settled(compositeColor) && settled(materialMaskShader) &&
		       settled(storeGain) && settled(reuseGain) && settled(downsampleLow) && settled(expandLow) && settled(offsetMotion) &&
		       settled(expandPeripheral) && std::ranges::all_of(expandRgb, settled) && std::ranges::all_of(downsamplePeripheral, settled);
	}

	void PrepareToneData(uint32_t i)
	{
		if (!NeedsToneData())
			return;
		CS_GPU_PASS("Upscaling::NRPrepareTone");
		auto* shader = prepareToneData.get();
		if (!shader)
			throw std::runtime_error("NR tone-data shader unavailable");
		auto& eye = eyes[i];
		if (!eye.toneData) {
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = width;
			desc.Height = height;
			desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
			desc.Format = DXGI_FORMAT_R32G32_FLOAT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			auto texture = std::make_unique<Texture2D>(desc, std::format("NeuralRendering::Eye{} ToneData", i).c_str());
			D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
			srv.Format = desc.Format;
			srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			srv.Texture2D.MipLevels = 1;
			texture->CreateSRV(srv);
			D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
			uav.Format = desc.Format;
			uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
			texture->CreateUAV(uav);
			eye.toneData = std::move(texture);
		}
		ClearPipeline();
		ColorTransferData data{ width, height, i * width };
		SetRegion(data, i);
		colorBuffer->Update(data);
		auto buffer = colorBuffer->CB();
		context->CSSetConstantBuffers(0, 1, &buffer);
		ID3D11ShaderResourceView* inputs[]{ nullptr, eye.color->srv, reuseFrame[i] ? eye.reuseOutput->srv.get() : eye.output->srv };
		context->CSSetShaderResources(0, ARRAYSIZE(inputs), inputs);
		auto* output = eye.toneData->uav.get();
		context->CSSetUnorderedAccessViews(2, 1, &output, nullptr);
		context->CSSetShader(shader, nullptr, 0);
		context->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
		ClearPipeline();
	}

	/** @brief Creates one eye's stagger textures; only the eyes a stagger frame touches allocate them. */
	void EnsureGainResources(uint32_t i)
	{
		auto& eye = eyes[i];
		if (eye.gainHistory)
			return;
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = width;
		desc.Height = height;
		desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srv.Texture2D.MipLevels = 1;
		D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
		desc.Format = srv.Format = uav.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		eye.gainHistory = std::make_unique<Texture2D>(desc, std::format("NeuralRendering::Eye{} GainHistory", i).c_str());
		eye.gainHistory->CreateSRV(srv);
		eye.gainHistory->CreateUAV(uav);
		desc.Format = srv.Format = uav.Format = DXGI_FORMAT_R32_FLOAT;
		eye.depthHistory = std::make_unique<Texture2D>(desc, std::format("NeuralRendering::Eye{} DepthHistory", i).c_str());
		eye.depthHistory->CreateSRV(srv);
		eye.depthHistory->CreateUAV(uav);
		desc.Format = srv.Format = uav.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		eye.reuseOutput = std::make_unique<Texture2D>(desc, std::format("NeuralRendering::Eye{} ReuseOutput", i).c_str());
		eye.reuseOutput->CreateSRV(srv);
		eye.reuseOutput->CreateUAV(uav);
		desc.Format = srv.Format = uav.Format = DXGI_FORMAT_R16G16_FLOAT;
		for (uint32_t index = 0; index < eye.chainedMotion.size(); ++index) {
			auto& chained = eye.chainedMotion[index];
			chained = std::make_unique<Texture2D>(desc, std::format("NeuralRendering::Eye{} ChainedMotion{}", i, index).c_str());
			chained->CreateSRV(srv);
			chained->CreateUAV(uav);
		}
		eye.chainedMotionFrame = NR::Cadence::kNoModelFrame;
	}

	/** @brief Frees the stagger textures while the stagger is off, so a VR session does not hold two extra render-resolution surfaces. */
	void ReleaseGainResources()
	{
		for (auto& eye : eyes) {
			eye.gainHistory.reset();
			eye.depthHistory.reset();
			eye.reuseOutput.reset();
			eye.chainedMotion = {};
		}
	}

	/** @brief Binds the color-transfer block plus the GainReuseCS block, which carries the guide's depth convention. */
	void BindGainBuffers(uint32_t i, bool crossEye = false, bool chainMotion = false)
	{
		ColorTransferData data{ width, height, i * width };
		SetRegion(data, i);
		data.colorStrength = colorStrength;
		colorBuffer->Update(data);
		GainReuseData reuse{ Util::GetCameraData(), globals::features::reverseZ.IsActive() ? 1u : 0u, crossEye ? 1u : 0u, chainMotion ? 1u : 0u };
		if (crossEye) {
			const auto& frameBuffer = globals::game::frameBufferCached;
			const auto offset = frameBuffer.GetCameraPosAdjust(i) - frameBuffer.GetCameraPosAdjust(1 - i);
			// The engine's matrices act on column vectors, so the row-vector translation is transposed.
			reuse.stereoMap = frameBuffer.GetCameraViewProj(1 - i) * DirectX::SimpleMath::Matrix::CreateTranslation(offset.x, offset.y, offset.z).Transpose() * frameBuffer.GetCameraViewProjInverse(i);
		}
		gainReuseBuffer->Update(reuse);
		ClearPipeline();
		ID3D11Buffer* buffers[]{ colorBuffer->CB(), gainReuseBuffer->CB() };
		context->CSSetConstantBuffers(0, ARRAYSIZE(buffers), buffers);
		globals::state->BindSharedDataCS(context.get(), true);
	}

	/** @brief Records the model frame's tone delta and depth for one eye; the composite reads the same delta it would have computed itself. */
	void StoreGain(uint32_t i)
	{
		CS_GPU_PASS("Upscaling::NRStoreGain");
		auto* shader = storeGain.get();
		if (!shader)
			throw std::runtime_error("NR gain-store shader unavailable");
		auto& eye = eyes[i];
		BindGainBuffers(i);
		ID3D11ShaderResourceView* inputs[]{ eye.color->srv, eye.output->srv, eye.depth->srv };
		context->CSSetShaderResources(0, ARRAYSIZE(inputs), inputs);
		ID3D11UnorderedAccessView* outputs[]{ eye.gainHistory->uav.get(), eye.depthHistory->uav.get() };
		context->CSSetUnorderedAccessViews(0, ARRAYSIZE(outputs), outputs, nullptr);
		context->CSSetShader(shader, nullptr, 0);
		context->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
		ClearPipeline();
		eye.chainedMotionFrame = NR::Cadence::kNoModelFrame;
	}

	/** @brief Rebuilds one eye's proxy from its stored gain reprojected by motion, so the composite applies the same tone edit for a frame the model did not run. */
	void ReuseGain(uint32_t i, uint64_t frameNumber, bool crossEye = false)
	{
		CS_GPU_PASS("Upscaling::NRReuseGain");
		auto* shader = reuseGain.get();
		if (!shader)
			throw std::runtime_error("NR gain-reuse shader unavailable");
		auto& eye = eyes[i];
		const bool chainMotion = NR::Cadence::ContinuesMotionChain(frameNumber, eye.chainedMotionFrame);
		const uint32_t next = eye.chainedMotionLatest ^ 1u;
		BindGainBuffers(i, crossEye, chainMotion);
		ID3D11ShaderResourceView* inputs[]{ eye.color->srv, nullptr, eye.depth->srv, eye.motion->srv,
			eye.gainHistory->srv.get(), eye.depthHistory->srv.get(), eye.chainedMotion[eye.chainedMotionLatest]->srv.get() };
		context->CSSetShaderResources(0, ARRAYSIZE(inputs), inputs);
		if (crossEye) {
			ID3D11ShaderResourceView* otherInputs[]{ eyes[1 - i].gainHistory->srv.get(), eyes[1 - i].depthHistory->srv.get() };
			context->CSSetShaderResources(12, ARRAYSIZE(otherInputs), otherInputs);
		}
		auto* sampler = linearSampler.get();
		context->CSSetSamplers(0, 1, &sampler);
		ID3D11UnorderedAccessView* outputs[]{ eye.reuseOutput->uav.get(), eye.chainedMotion[next]->uav.get() };
		context->CSSetUnorderedAccessViews(2, ARRAYSIZE(outputs), outputs, nullptr);
		context->CSSetShader(shader, nullptr, 0);
		context->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
		ClearPipeline();
		eye.chainedMotionLatest = next;
		eye.chainedMotionFrame = frameNumber;
	}

	/**
	 * @brief Writes the eye's motion plus the crop's origin move since the model last ran, so the model's crop-local
	 *        history follows the scene when the crop moves. NGX motion points from the current to the previous
	 *        position, so the shift is the current origin minus the previous one, in the units the model reads.
	 */
	void ApplyCropMotion(uint32_t i, const NR::Tuning& tuning, uint64_t frameNumber)
	{
		auto& eye = eyes[i];
		eye.cropMotionActive = false;
		if (!region.active || !eye.cropMotion)
			return;
		float shiftX, shiftY;
		if (!Util::Region::CropOriginShift(Util::Region::ClampToFrame(region.eye[i], width, height), modelCrop[i], shiftX, shiftY) ||
			(shiftX == 0.0f && shiftY == 0.0f))
			return;
		float scaleX = useResolutionMotionScale ? static_cast<float>(width) : 1.0f;
		float scaleY = useResolutionMotionScale ? static_cast<float>(height) : 1.0f;
		const uint64_t previous = cadence.lastModelFrame[i];
		if (previous != NR::Cadence::kNoModelFrame && frameNumber - previous > 1 && tuning.skipFrameGapMode == 0) {
			const float gapScale = NR::Cadence::GapScale(frameNumber, previous);
			scaleX *= gapScale;
			scaleY *= gapScale;
		}
		CS_GPU_PASS("Upscaling::NRCropMotion");
		auto* shader = offsetMotion.get();
		if (!shader)
			throw std::runtime_error("NR motion-offset shader unavailable");
		motionOffsetBuffer->Update(MotionOffsetData{ guideWidth, guideHeight, shiftX / scaleX, shiftY / scaleY });
		auto buffer = motionOffsetBuffer->CB();
		context->CSSetConstantBuffers(0, 1, &buffer);
		ID3D11ShaderResourceView* input = eye.motion->srv;
		context->CSSetShaderResources(0, 1, &input);
		ID3D11UnorderedAccessView* output = eye.cropMotion->uav;
		context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
		context->CSSetShader(shader, nullptr, 0);
		context->Dispatch((guideWidth + 7) / 8, (guideHeight + 7) / 8, 1);
		ClearPipeline();
		eye.cropMotionActive = true;
	}

	/** @brief Preflights optional sampling resources before selecting the compressed model size. */
	NR::PeripheralCompressionReason PreparePeripheralResources()
	{
		if (peripheralResourcesFailed)
			return NR::PeripheralCompressionReason::ResourceUnavailable;
		peripheralDepthReversed = globals::features::reverseZ.IsActive();
		auto* prepare = downsamplePeripheral[peripheralDepthReversed].get();
		auto* expand = expandPeripheral.get();
		if (!prepare || !expand)
			return NR::PeripheralCompressionReason::ShaderUnavailable;
		try {
			if (!peripheralBuffer)
				peripheralBuffer = std::make_unique<ConstantBuffer>(ConstantBufferDesc<PeripheralData>(), "NeuralRendering::Peripheral CB");
		} catch (...) {
			if (interop.DeviceRemoved())
				throw;
			peripheralResourcesFailed = true;
			return NR::PeripheralCompressionReason::ResourceUnavailable;
		}
		return NR::PeripheralCompressionReason::Active;
	}

	/** @brief Binds the admitted full-eye map for both preparation and gain reconstruction. */
	void BindPeripheralMapping(uint32_t eye)
	{
		if (!peripheralPlan.Active())
			return;
		const auto crop = ModelRegion(eye);
		peripheralBuffer->Update(PeripheralData{ peripheralPlan.mapping, crop.x, crop.y, crop.w, crop.h });
		auto* buffer = peripheralBuffer->CB();
		context->CSSetConstantBuffers(2, 1, &buffer);
	}

	/** @brief Prepares one eye's model inputs using uniform or full-view peripheral sampling. */
	void DownsampleModelInputs(uint32_t i)
	{
		CS_GPU_PASS_SELECT(peripheralPlan.Active(), "Upscaling::NRPeripheralPrepare", "Upscaling::NRDownsample");
		auto* shader = peripheralPlan.Active() ? downsamplePeripheral[peripheralDepthReversed].get() : downsampleLow.get();
		if (!shader)
			throw std::runtime_error("NR downsample shader unavailable");
		auto& eye = eyes[i];
		ClearPipeline();
		BindPeripheralMapping(i);
		lowResBuffer->Update(LowResData{ lowWidth, lowHeight, guideWidth, guideHeight, 0.0f, 0 });
		auto buffer = lowResBuffer->CB();
		context->CSSetConstantBuffers(1, 1, &buffer);
		ID3D11ShaderResourceView* inputs[]{ eye.color->srv, nullptr, nullptr, eye.depth->srv, eye.motion->srv };
		context->CSSetShaderResources(0, ARRAYSIZE(inputs), inputs);
		auto* sampler = linearSampler.get();
		context->CSSetSamplers(0, 1, &sampler);
		ID3D11UnorderedAccessView* outputs[]{ eye.lowColor->uav, eye.lowDepth->uav, eye.lowMotion->uav };
		context->CSSetUnorderedAccessViews(0, ARRAYSIZE(outputs), outputs, nullptr);
		context->CSSetShader(shader, nullptr, 0);
		context->Dispatch((lowWidth + 7) / 8, (lowHeight + 7) / 8, 1);
		ClearPipeline();
	}

	/**
	 * @brief Fixes what the side-by-side image holds this frame, each eye's crop or its whole image at the model size,
	 *        and reallocates the texture set and the instance when that size changes.
	 */
	void PlanSbs()
	{
		const bool reduced = lowWidth != 0;
		for (uint32_t i = 0; i < eyeCount; ++i) {
			const auto crop = ModelRegion(i);
			sbsCrop[i] = (crop.w && crop.h) ? crop : Util::Subrect::PixelRegion{ 0, 0, reduced ? lowWidth : width, reduced ? lowHeight : height };
		}
		const uint32_t planWidth = sbsCrop[0].w + kSbsGutterPixels + sbsCrop[1].w;
		const uint32_t planHeight = std::max(sbsCrop[0].h, sbsCrop[1].h);
		const std::array<uint32_t, 4> layout{ sbsCrop[0].w, sbsCrop[0].h, sbsCrop[1].w, sbsCrop[1].h };
		if (layout != sbsLayout) {
			sbsLayout = layout;
			sbsNeedsClear = true;
		}
		if (sbsHost.color && planWidth == sbsWidth && planHeight == sbsHeight)
			return;
		ReleaseSbs();
		sbsHost.color = interop.CreateTexture(planWidth, planHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, "NeuralRendering::SBS HDRInput");
		sbsHost.depth = interop.CreateTexture(planWidth, planHeight, DXGI_FORMAT_R32_FLOAT, "NeuralRendering::SBS Depth");
		sbsHost.motion = interop.CreateTexture(planWidth, planHeight, DXGI_FORMAT_R16G16_FLOAT, "NeuralRendering::SBS Motion");
		sbsHost.output = interop.CreateTexture(planWidth, planHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, "NeuralRendering::SBS HDROutput");
		sbsWidth = planWidth;
		sbsHeight = planHeight;
		sbsNeedsClear = true;
		logger::debug("[NeuralRendering] Side-by-side NR {}x{}, eye crops {}x{} and {}x{}", planWidth, planHeight, sbsCrop[0].w, sbsCrop[0].h, sbsCrop[1].w, sbsCrop[1].h);
	}

	/** @brief Frees the side-by-side texture set and its instance once the GPU is done with them. */
	void ReleaseSbs()
	{
		if (!sbsWidth)
			return;
		interop.Drain();
		runtime.ResetFeature(NR::kSbsSlot);
		sbsHost = {};
		sbsMask.reset();
		sbsWidth = sbsHeight = 0;
	}

	/** @brief Places both eyes' model inputs, cropped or whole, side by side a gutter apart. */
	void CopySbsInputs()
	{
		CS_GPU_PASS("Upscaling::NRSbsPack");
		if (sbsNeedsClear) {
			constexpr float zero[4]{};
			for (auto* uav : { sbsHost.color->uav, sbsHost.depth->uav, sbsHost.motion->uav, sbsHost.output->uav }) {
				if (uav)
					context->ClearUnorderedAccessViewFloat(uav, zero);
			}
			sbsNeedsClear = false;
		}
		const bool reduced = lowWidth != 0;
		for (uint32_t i = 0; i < eyeCount; ++i) {
			auto& eye = eyes[i];
			const auto& crop = sbsCrop[i];
			const D3D11_BOX box{ crop.x, crop.y, 0, crop.x + crop.w, crop.y + crop.h, 1 };
			const uint32_t x = i ? sbsCrop[0].w + kSbsGutterPixels : 0;
			context->CopySubresourceRegion(sbsHost.color->resource11, 0, x, 0, 0, (reduced ? eye.lowColor : eye.color)->resource11, 0, &box);
			context->CopySubresourceRegion(sbsHost.depth->resource11, 0, x, 0, 0, (reduced ? eye.lowDepth : eye.depth)->resource11, 0, &box);
			context->CopySubresourceRegion(sbsHost.motion->resource11, 0, x, 0, 0, (reduced ? eye.lowMotion : eye.motion)->resource11, 0, &box);
		}
	}

	/**
	 * @brief Splits the side-by-side model output back into each eye's crop: into its model-size output when the
	 *        model runs reduced, else into its output, or into reuseOutput when a verify capture keeps the
	 *        eye's own full-size run in output.
	 */
	void CopySbsOutputs(bool verify)
	{
		CS_GPU_PASS("Upscaling::NRSbsSplit");
		const bool reduced = lowWidth != 0;
		for (uint32_t i = 0; i < eyeCount; ++i) {
			const auto& crop = sbsCrop[i];
			const uint32_t x = i ? sbsCrop[0].w + kSbsGutterPixels : 0;
			const D3D11_BOX box{ x, 0, 0, x + crop.w, crop.h, 1 };
			ID3D11Resource* target = reduced ? eyes[i].lowOutput->resource11 :
			                         verify  ? static_cast<ID3D11Resource*>(eyes[i].reuseOutput->resource.get()) :
			                                   eyes[i].output->resource11;
			context->CopySubresourceRegion(target, 0, crop.x, crop.y, 0, sbsHost.output->resource11, 0, &box);
		}
	}

	/** @brief Runs the single Feature 18 instance over both eyes at once. */
	bool EvaluateSbs(ID3D12GraphicsCommandList* commands, const NR::Tuning& tuning, NR::Diagnostics::Frame& diagnostic)
	{
		auto& host = eyes[0];
		auto* mask = materialMaskInFlight && sbsMask ? sbsMask->resource.get() : nullptr;
		const std::array<ID3D12Resource*, 5> resources{ sbsHost.color->resource.get(), sbsHost.depth->resource.get(),
			sbsHost.motion->resource.get(), sbsHost.output->resource.get(), mask };
		TransitionResources(commands, resources, true);
		const uint32_t modelWidth = lowWidth ? lowWidth : width, modelHeight = lowWidth ? lowHeight : height;
		const NR::GuideRegion whole{ 0, 0, sbsWidth, sbsHeight };
		NR::GuideParameters guides;
		guides.depth = guides.motion = guides.colorOutput = whole;
		// Motion is normalized to one eye, not to the combined texture.
		guides.motionScaleX = useResolutionMotionScale ? static_cast<float>(modelWidth) : 1.0f;
		guides.motionScaleY = useResolutionMotionScale ? static_cast<float>(modelHeight) : 1.0f;
		guides.depthInverted = globals::features::reverseZ.IsActive();
		const NR::ProtectionResources protection{ mask };
		const bool ok = runtime.Evaluate(commands, NR::kSbsSlot, sbsHost.color->resource.get(), sbsHost.depth->resource.get(),
			sbsHost.motion->resource.get(), sbsHost.output->resource.get(), protection, sbsWidth, sbsHeight, guides, host.frame, tuning);
		diagnostic.result[0] = host.frame.result;
		if (ok)
			diagnostic.evaluated |= (1u << eyeCount) - 1;
		if (host.frame.created) {
			diagnostic.created |= 1u;
			diagnostic.reset[0] |= NR::Diagnostics::FeatureCreated;
		}
		TransitionResources(commands, resources, false);
		return ok;
	}

	/** @brief Runs one eye alone at full size on its own instance: the reference a reduced or side-by-side result is compared with. */
	bool EvaluateReference(ID3D12GraphicsCommandList* commands, uint32_t i, const NR::Tuning& tuning)
	{
		auto& eye = eyes[i];
		Transition(commands, eye, true);
		const auto crop = region.active ? Util::Region::ClampToFrame(region.eye[i], width, height) : Util::Region::kEmptyRegion;
		NR::GuideParameters guides;
		guides.depth = guides.motion = guides.colorOutput = (crop.w && crop.h) ? NR::ToGuideRegion(crop) : NR::GuideRegion{ 0, 0, width, height };
		guides.motionScaleX = useResolutionMotionScale ? static_cast<float>(width) : 1.0f;
		guides.motionScaleY = useResolutionMotionScale ? static_cast<float>(height) : 1.0f;
		guides.depthInverted = globals::features::reverseZ.IsActive();
		const bool ok = runtime.Evaluate(commands, NR::kVerifySlot + i, eye.color->resource.get(), eye.depth->resource.get(),
			eye.motion->resource.get(), eye.output->resource.get(), NR::ProtectionResources{}, width, height, guides, eye.frame, tuning);
		Transition(commands, eye, false);
		return ok;
	}

	/** @brief Chooses one reconstruction for the stereo transaction, falling back if an optional shader is unavailable. */
	ID3D11ComputeShader* SelectReconstructionShader(NR::Reconstruction::Mode& mode)
	{
		using enum NR::Reconstruction::Mode;
		const bool compressed = peripheralPlan.Active();
		if (mode == RgbGuided) {
			auto* shader = compressed ?
			                   expandRgb[1].get() :
			                   expandRgb[0].get();
			if (shader)
				return shader;
			mode = Bilinear;
		}
		auto* shader = compressed ? expandPeripheral.get() : expandLow.get();
		if (!shader)
			throw std::runtime_error("NR gain-expand shader unavailable");
		return shader;
	}

	/** @brief Writes the eye's source proxy scaled by its reconstructed model gain. */
	void ExpandModelGain(uint32_t i, ID3D11ComputeShader* shader)
	{
		CS_GPU_PASS_SELECT(peripheralPlan.Active(), "Upscaling::NRPeripheralExpand", "Upscaling::NRExpandGain");
		auto& eye = eyes[i];
		ClearPipeline();
		BindPeripheralMapping(i);
		ColorTransferData data{ width, height, i * width };
		if (peripheralPlan.Active())
			SetRegion(data, i);
		colorBuffer->Update(data);
		lowResBuffer->Update(LowResData{ lowWidth, lowHeight, guideWidth, guideHeight, kModelGuideSigmaStops, 0u });
		ID3D11Buffer* buffers[]{ colorBuffer->CB(), lowResBuffer->CB() };
		context->CSSetConstantBuffers(0, ARRAYSIZE(buffers), buffers);
		ID3D11ShaderResourceView* inputs[]{ eye.color->srv, eye.lowColor->srv, eye.lowOutput->srv };
		context->CSSetShaderResources(0, ARRAYSIZE(inputs), inputs);
		auto* sampler = linearSampler.get();
		context->CSSetSamplers(0, 1, &sampler);
		ID3D11UnorderedAccessView* outputs[]{ nullptr, nullptr, nullptr, eye.reuseOutput->uav.get() };
		context->CSSetUnorderedAccessViews(0, ARRAYSIZE(outputs), outputs, nullptr);
		context->CSSetShader(shader, nullptr, 0);
		context->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
		ClearPipeline();
	}

	void TransferColor(uint32_t i, bool prepare)
	{
		CS_GPU_PASS_SELECT(prepare, "Upscaling::NRPrepare", "Upscaling::NRComposite");
		ClearPipeline();
		auto& eye = eyes[i];
		ColorTransferData data{ width, height, i * width };
		data.conversionMode = static_cast<uint32_t>((debugOptions & NR::Diagnostics::DisableColorTransform) ? NR::Diagnostics::ColorConversion::Raw : conversionMode);
		data.exposureMode = static_cast<uint32_t>((debugOptions & NR::Diagnostics::DisableExposure) ? NR::Diagnostics::ExposureMode::Ignore : exposureMode);
		data.compositeMode = static_cast<uint32_t>(compositeMode);
		data.visualMode = static_cast<uint32_t>(visualMode);
		if (debugOptions & (NR::Diagnostics::VisualizeMask | NR::Diagnostics::VisualizeSkinMask | NR::Diagnostics::VisualizeAutoMask))
			data.visualMode = static_cast<uint32_t>(NR::Diagnostics::VisualMode::Mask);
		data.manualExposure = manualExposure;
		data.differenceStrength = differenceStrength;
		data.splitPosition = splitPosition;
		data.dynamicRangeProtect = float4{ shadowProtect, highlightProtect, 0.0f, 0.0f };
		data.toneLowStrength = toneLowStrength;
		data.toneRadius = toneRadius;
		data.toneHighStrength = toneHighStrength;
		data.colorStrength = colorStrength;
		for (size_t category = 0; category < categoryToneStrength.size(); ++category)
			data.categoryStrength[category].x = categoryToneStrength[category];
		data.hasToneData = !prepare && NeedsToneData();
		// Never on the Prepare dispatch: that writes NGX's input proxy, which the overlay would corrupt.
		data.regionOverlayEnabled = (!prepare && regionOverlay) ? 1u : 0u;
		data.regionOutlineThickness = kRegionOutlineThicknessPixels;
		data.materialMapEnabled = (!prepare && materialMapEnabled) ? 1u : 0u;
		data.materialMapMode = materialMapMode;
		data.materialMapFilter = materialMapFilter;
		data.materialMapStrengthBound = materialStrengthBound ? 1u : 0u;
		data.materialSelectionEnabled = !prepare && materialStrengthComposite ? 1u : 0u;
		data.materialEdgeSoftness = materialEdgeSoftness;
		data.materialStrengthsA = float4{ materialMapStrength[NR::MaterialStrength::kNone], materialMapStrength[NR::MaterialStrength::kSkin],
			materialMapStrength[NR::MaterialStrength::kHair], materialMapStrength[NR::MaterialStrength::kEyes] };
		data.materialStrengthsB = float4{ materialMapStrength[NR::MaterialStrength::kFoliage], materialMapStrength[NR::MaterialStrength::kLandscape],
			materialMapStrength[NR::MaterialStrength::kCloth], materialMapStrength[NR::MaterialStrength::kMetal] };
		SetRegion(data, i);
		if (debugOptions & NR::Diagnostics::ForceMaskZero)
			data.maskMode = static_cast<uint32_t>(NR::Diagnostics::MaskMode::ForceZero);
		else if (debugOptions & NR::Diagnostics::ForceMaskOne)
			data.maskMode = static_cast<uint32_t>(NR::Diagnostics::MaskMode::ForceOne);
		else if (debugOptions & NR::Diagnostics::BypassMask)
			data.maskMode = static_cast<uint32_t>(NR::Diagnostics::MaskMode::ForceOne);
		ID3D11ShaderResourceView* exposure = nullptr;
		Feature::SceneExposure sceneExposure;
		if (prepare && Feature::FindSceneExposure(sceneExposure)) {
			exposure = sceneExposure.adaptedLuminance;
			if (captureDiagnostics && i == 0)
				captureDiagnostics->CaptureView("NR_exposure", exposure, captureFrame);
			data.hasExposure = exposure != nullptr;
			data.exposureCompensation = sceneExposure.compensationScale;
			data.exposureMin = sceneExposure.luminanceRange.x;
			data.exposureMax = sceneExposure.luminanceRange.y;
			if (!std::isfinite(data.exposureCompensation) || !std::isfinite(data.exposureMin) || !std::isfinite(data.exposureMax))
				data.hasExposure = 0;
		}
		colorBuffer->Update(data);
		auto buffer = colorBuffer->CB();
		context->CSSetConstantBuffers(0, 1, &buffer);
		globals::state->BindSharedDataCS(context.get(), true);
		auto* masks2 = Util::AsReal(globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kRAWINDIRECT_PREVIOUS_DOWNSCALED].SRV);
		ID3D11ShaderResourceView* inputs[]{ original->srv.get(), prepare ? nullptr : eye.color->srv,
			prepare ? nullptr : (reuseFrame[i] ? eye.reuseOutput->srv.get() : eye.output->srv), exposure,
			data.hasToneData ? eye.toneData->srv.get() : nullptr, masks2 };
		ID3D11UnorderedAccessView* outputs[]{ prepare ? eye.color->uav : eye.resolved->uav.get() };
		context->CSSetShaderResources(0, ARRAYSIZE(inputs), inputs);
		context->CSSetUnorderedAccessViews(0, ARRAYSIZE(outputs), outputs, nullptr);
		context->CSSetShader(prepare ? prepareColor.get() : compositeColor.get(), nullptr, 0);
		context->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
		ClearPipeline();
	}

	/**
	 * @brief Returns the Masks2 SRV only when it carries the R16G16 material category lane this
	 *        alpha decodes. Any other target would read as None everywhere and protect everything.
	 */
	ID3D11ShaderResourceView* MaterialLane()
	{
		const auto& target = globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kRAWINDIRECT_PREVIOUS_DOWNSCALED];
		if (!target.SRV)
			return nullptr;
		auto* srv = Util::AsReal(target.SRV);
		D3D11_SHADER_RESOURCE_VIEW_DESC view{};
		srv->GetDesc(&view);
		if (view.Format != DXGI_FORMAT_R16G16_UNORM || view.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D || view.Texture2D.MostDetailedMip != 0)
			return nullptr;
		D3D11_TEXTURE2D_DESC desc{};
		return Util::GetTexture2DDesc(srv, desc) && desc.Format == DXGI_FORMAT_R16G16_UNORM &&
		               desc.Width >= width * eyeCount && desc.Height >= height && desc.ArraySize == 1 && desc.SampleDesc.Count == 1 ?
		           srv :
		           nullptr;
	}

	/**
	 * @brief Builds each eye's DLSSNR.ControlMask from the Masks2 category lane for this frame.
	 * @param masks2 The deferred Masks2 SRV the categories are decoded from.
	 * @param strengths The per-category strengths, structure strengths and edge softness CategoryMaskCS.hlsl applies.
	 * @return False on a shader or texture failure; the caller then binds no mask.
	 */
	bool BuildMaterialMask(ID3D11ShaderResourceView* masks2, const NR::MaterialStrength::Values& strengths)
	{
		CS_GPU_PASS("Upscaling::NRMaterialMask");
		const bool edits = NR::MaterialStrength::HasMaskEdits(strengths);
		auto* shader = edits ? materialMaskShader.get() :
		                       nullptr;
		if (edits && !shader)
			return false;
		try {
			for (uint32_t i = 0; i < eyeCount; ++i) {
				auto& eye = eyes[i];
				if (!eye.materialMask) {
					const auto name = eyeCount > 1 ? std::format("NeuralRendering::MaterialMask{}", i) : std::string("NeuralRendering::MaterialMask");
					eye.materialMask = interop.CreateTexture(width, height, DXGI_FORMAT_R8G8B8A8_UNORM, name);
					eye.materialMaskIdentity = false;
				}
				const auto update = NR::MaterialStrength::PlanMaskUpdate(strengths, eye.materialMaskIdentity);
				if (update != NR::MaterialStrength::MaskUpdate::kDraw) {
					if (update == NR::MaterialStrength::MaskUpdate::kClear) {
						constexpr float identity[4]{ 1.0f, 1.0f, 1.0f, 1.0f };
						context->ClearUnorderedAccessViewFloat(eye.materialMask->uav, identity);
						eye.materialMaskIdentity = true;
					}
					continue;
				}
				eye.materialMaskIdentity = false;
				ClearPipeline();
				categoryMaskBuffer->Update(CategoryMaskData{ width, height, i * width, strengths.edgeSoftness,
					{ strengths.strength[NR::MaterialStrength::kNone], strengths.strength[NR::MaterialStrength::kSkin],
						strengths.strength[NR::MaterialStrength::kHair], strengths.strength[NR::MaterialStrength::kEyes] },
					{ strengths.strength[NR::MaterialStrength::kFoliage], strengths.strength[NR::MaterialStrength::kLandscape],
						strengths.strength[NR::MaterialStrength::kCloth], strengths.strength[NR::MaterialStrength::kMetal] },
					{ strengths.structure[NR::MaterialStrength::kNone], strengths.structure[NR::MaterialStrength::kSkin],
						strengths.structure[NR::MaterialStrength::kHair], strengths.structure[NR::MaterialStrength::kEyes] },
					{ strengths.structure[NR::MaterialStrength::kFoliage], strengths.structure[NR::MaterialStrength::kLandscape],
						strengths.structure[NR::MaterialStrength::kCloth], strengths.structure[NR::MaterialStrength::kMetal] } });
				auto buffer = categoryMaskBuffer->CB();
				context->CSSetConstantBuffers(0, 1, &buffer);
				context->CSSetShaderResources(0, 1, &masks2);
				auto* output = eye.materialMask->uav;
				context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
				context->CSSetShader(shader, nullptr, 0);
				context->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
				ClearPipeline();
			}
			if (sbsWidth) {
				if (!sbsMask)
					sbsMask = interop.CreateTexture(sbsWidth, sbsHeight, DXGI_FORMAT_R8G8B8A8_UNORM, "NeuralRendering::SBS MaterialMask");
				for (uint32_t i = 0; i < eyeCount; ++i) {
					const auto& crop = sbsCrop[i];
					const D3D11_BOX box{ crop.x, crop.y, 0, crop.x + crop.w, crop.y + crop.h, 1 };
					context->CopySubresourceRegion(sbsMask->resource11, 0, i ? sbsCrop[0].w + kSbsGutterPixels : 0, 0, 0, eyes[i].materialMask->resource11, 0, &box);
				}
			}
		} catch (...) {
			if (interop.DeviceRemoved())
				throw;
			return false;
		}
		return true;
	}

	bool Draw(ID3D11Texture2D* color, ID3D11ShaderResourceView* const* inputs, ID3D11ComputeShader* shader, uint32_t reset, bool materialStrengthWanted, const NR::MaterialStrength::Values& materialStrengths, const NR::Tuning& tuning, NR::Diagnostics::Frame& diagnostic, NR::Diagnostics& diagnostics)
	{
		CS_GPU_PASS("Upscaling::NeuralRendering");
		captureDiagnostics = &diagnostics;
		captureFrame = diagnostic.number;
		struct ContextScope
		{
			Util::ScopedContextStateSwap swap;
			ID3D11DeviceContext1* context;
			ComputeBindings saved;
			ContextScope(const Util::IsolatedContextState& a_isolation, ID3D11DeviceContext1* ctx) :
				swap(a_isolation), context(ctx)
			{
				if (swap.Active())
					return;
				saved.Save(context);
				ComputeBindings::Clear(context);
			}
			~ContextScope()
			{
				if (!swap.Active())
					saved.Restore(context);
			}
		} scope(isolation, context.get());
		// The stagger's own gain history would be blended into frame generation's interpolation, and a
		// second eye's evaluation is what frame generation expects, so it is off whenever it is active.
		const bool frameGeneration = FrameGenerationActive();
		if (frameGeneration != frameGenerationBlocked) {
			if (frameGeneration)
				logger::info("[NeuralRendering] eye-staggered gain reuse is off while frame generation is active");
			frameGenerationBlocked = frameGeneration;
		}
		const bool lowRes = lowWidth != 0;
		const auto requestedReconstruction = NR::Reconstruction::Select(
			tuning.modelGuidedUpsample, tuning.modelScale, width, height, lowWidth, lowHeight);
		auto selectedReconstruction = requestedReconstruction;
		auto* reconstructionShader = lowRes ? SelectReconstructionShader(selectedReconstruction) : nullptr;
		if (selectedReconstruction != reconstructionMode)
			reset |= NR::Diagnostics::Requested;
		reconstructionMode = selectedReconstruction;
		reconstructionFallback = requestedReconstruction != selectedReconstruction;
		const bool sbs = sbsEnabled;
		if (sbs)
			PlanSbs();
		else
			ReleaseSbs();
		const bool eyeStagger = tuning.skipFrameReuse && globals::game::isVR && eyeCount == 2;
		const bool flatReuse = tuning.flatReuseInterval > 1 && !globals::game::isVR && eyeCount == 1;
		staggerActive = !lowRes && !sbs && (eyeStagger || flatReuse) && !frameGeneration;
		const bool calibrationRunning = globals::features::upscaling.neuralRendering.GetCalibration().state == NR::CropCalibration::State::kRunning;
		reuseFrame = {};
		const bool gainResourcesWanted = staggerActive || lowRes || (sbs && tuning.modelVerify);
		if (!gainResourcesWanted && (eyes[0].gainHistory || eyes[1].gainHistory))
			ReleaseGainResources();
		const D3D11_BOX originalBox{ 0, 0, 0, width * eyeCount, height, 1 };
		context->CopySubresourceRegion(original->resource.get(), 0, 0, 0, 0, color, 0, &originalBox);
		const bool capture = diagnostics.BeginCapture(diagnostic.number);
		const bool verifyRequested = capture && diagnostics.ConsumeVerifyReuse();
		if (capture)
			diagnostics.DumpTexture("00_original_scene", original->resource.get(), diagnostic.number);
		if (capture) {
			diagnostics.CaptureView("NR_depth", inputs[3], diagnostic.number);
			diagnostics.CaptureView("NR_motion", inputs[2], diagnostic.number);
		}
		for (uint32_t i = 0; i < eyeCount; ++i)
			TransferColor(i, true);
		if (capture)
			diagnostics.DumpTexture("01_input", eyes[0].color->resource11, diagnostic.number);
		if (debugOptions & NR::Diagnostics::BypassEvaluation) {
			diagnostic.outcome = NR::Diagnostics::Outcome::Bypassed;
			diagnostics.FinishCapture(diagnostic.number);
			return true;
		}
		materialMaskInFlight = materialStrengthBound = materialStrengthComposite = false;
		if (materialStrengthWanted) {
			auto& degraded = lowRes ? materialCompositeDegraded : materialStrengthDegraded;
			auto* lane = MaterialLane();
			if (!lane) {
				degraded = true;
				logger::warn("[NeuralRendering] material strength unavailable: the deferred material lane is not present, so the whole frame is processed");
			} else if (lowRes) {
				materialStrengthBound = true;
				materialStrengthComposite = NR::MaterialStrength::HasEdits(materialStrengths);
			} else {
				auto maskStrengths = materialStrengths;
				if (!tuning.materialStrength)
					maskStrengths.strength = NR::MaterialStrength::kDefaults;
				if (BuildMaterialMask(lane, maskStrengths)) {
					materialMaskInFlight = true;
					materialStrengthBound = tuning.materialStrength;
				} else {
					degraded = true;
					logger::warn("[NeuralRendering] material strength unavailable: its shader or texture could not be created, so the whole frame is processed");
				}
			}
		}
		context->CSSetShader(shader, nullptr, 0);
		context->CSSetShaderResources(0, 4, inputs);
		globals::state->BindSharedDataCS(context.get(), true);
		{
			CS_GPU_PASS("Upscaling::NREncodeGuides");
			for (uint32_t i = 0; i < eyeCount; ++i) {
				auto& eye = eyes[i];
				diagnostic.reset[i] = UpdateFrame(i, reset, diagnostic);
				Upscaling::UpscalingDataCB data{ { float(guideWidth), float(guideHeight) }, i * guideWidth, 0 };
				encodeBuffer->Update(data);
				auto buffer = encodeBuffer->CB();
				context->CSSetConstantBuffers(0, 1, &buffer);
				// The shared encoder writes both masks even though NR only consumes motion and depth.
				ID3D11UnorderedAccessView* outputs[]{ encodeMasks[0]->uav.get(), encodeMasks[1]->uav.get(),
					eye.motion->uav, eye.depth->uav };
				context->CSSetUnorderedAccessViews(0, 4, outputs, nullptr);
				context->Dispatch((guideWidth + 7) / 8, (guideHeight + 7) / 8, 1);
				if (eye.frame.reset || (diagnostic.options & NR::Diagnostics::ZeroMotion)) {
					constexpr float zero[4]{};
					context->ClearUnorderedAccessViewFloat(eye.motion->uav, zero);
				}
			}
		}
		ClearPipeline();
		for (uint32_t i = 0; i < eyeCount; ++i) {
			eyes[i].cropMotionActive = false;
			if (!eyes[i].frame.reset && !sbs && !lowRes && !(diagnostic.options & NR::Diagnostics::ZeroMotion))
				ApplyCropMotion(i, tuning, static_cast<uint64_t>(diagnostic.number));
		}
		if (lowRes) {
			for (uint32_t i = 0; i < eyeCount; ++i)
				DownsampleModelInputs(i);
		}
		bool invalidate = reset != 0 || calibrationRunning ||
		                  (diagnostic.options & NR::Diagnostics::kHistoryIsolatingOptions) != 0 ||
		                  conversionMode != NR::Diagnostics::ColorConversion::Production;
		for (uint32_t i = 0; i < eyeCount; ++i)
			invalidate |= eyes[i].frame.reset;
		const std::array<uint64_t, 2> previousModel = cadence.lastModelFrame;
		const auto& cameraSample = diagnostic.camera[0];
		const bool highMotion = NR::Cadence::IsHighMotion(cameraSample.directionDot, cameraSample.distance,
			tuning.flatReuseMaxTurnDegrees, tuning.flatReuseMaxMoveUnits);
		const NR::Cadence::Inputs cadenceInputs{ staggerActive, static_cast<bool>(globals::game::isVR), eyeCount,
			static_cast<uint64_t>(diagnostic.number), invalidate, tuning.flatReuseInterval, highMotion, tuning.skipFrameInterval };
		const auto decision = NR::Cadence::Decide(cadenceInputs, cadence);
		const bool verifyReuse = verifyRequested && staggerActive;
		std::array<bool, 2> verifyEye{};
		for (uint32_t i = 0; verifyReuse && i < eyeCount; ++i) {
			verifyEye[i] = !decision.evaluate[i];
			if (verifyEye[i])
				cadence.lastModelFrame[i] = static_cast<uint64_t>(diagnostic.number);
		}
		for (uint32_t i = 0; i < eyeCount; ++i) {
			const bool gap = decision.evaluate[i] && previousModel[i] != NR::Cadence::kNoModelFrame &&
			                 static_cast<uint64_t>(diagnostic.number) - previousModel[i] > 1;
			if (gap && tuning.skipFrameGapMode != 0) {
				eyes[i].frame.reset = true;
				diagnostic.reset[i] |= NR::Diagnostics::FrameGap;
			}
		}
		// Resetting persistent NR history must not overlap its prior GPU evaluation.
		for (uint32_t i = 0; i < eyeCount; ++i) {
			if (eyes[i].frame.reset) {
				const auto started = std::chrono::steady_clock::now();
				interop.Drain();
				diagnostic.resetDrainMs += std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - started).count();
				break;
			}
		}
		bool success = true;
		if (tuning.mirrorEyes && eyeCount == 2) {
			context->CopyResource(eyes[1].color->resource11, eyes[0].color->resource11);
			context->CopyResource(eyes[1].depth->resource11, eyes[0].depth->resource11);
			context->CopyResource(eyes[1].motion->resource11, eyes[0].motion->resource11);
		}
		if (sbs) {
			eyes[0].frame.reset |= eyes[1].frame.reset;
			CopySbsInputs();
		}
		const bool modelVerify = (sbs || lowRes) && tuning.modelVerify;
		if (modelVerify) {
			EnsureGainResources(0);
			EnsureGainResources(1);
			if (verifyRequested)
				verifyEye = { true, true };
		}
		{
			CS_GPU_PASS("Upscaling::NREvaluate");
			auto* commands = interop.Begin();
			const bool parallelEyes = tuning.parallelEyes && eyeCount == 2;
			for (uint32_t i = 0; i < eyeCount && success; ++i) {
				auto& eye = eyes[i];
				if (sbs) {
					if (i == 0)
						success = EvaluateSbs(commands, tuning, diagnostic);
					if (success && modelVerify)
						success = EvaluateReference(commands, i, tuning);
					continue;
				}
				if (!decision.evaluate[i]) {
					reuseFrame[i] = true;
					if (!verifyEye[i]) {
						diagnostic.reused |= 1u << i;
						continue;
					}
				}
				auto* eyeCommands = parallelEyes && i == 1 ? interop.ParallelList() : nullptr;
				if (!eyeCommands)
					eyeCommands = commands;
				Transition(eyeCommands, eye, true, lowRes);
				if (debugOptions & (NR::Diagnostics::InteropRoundTrip | NR::Diagnostics::CopyInputToOutput)) {
					D3D12_RESOURCE_BARRIER copyBarriers[2]{};
					copyBarriers[0].Type = copyBarriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
					copyBarriers[0].Transition = { eye.color->resource.get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
						D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE };
					copyBarriers[1].Transition = { eye.output->resource.get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
						D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST };
					eyeCommands->ResourceBarrier(2, copyBarriers);
					eyeCommands->CopyResource(eye.output->resource.get(), eye.color->resource.get());
					copyBarriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
					copyBarriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
					copyBarriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
					copyBarriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
					eyeCommands->ResourceBarrier(2, copyBarriers);
				} else {
					// The encoder extracts render-resolution guides into zero-origin per-eye textures.
					const auto crop = ModelRegion(i);
					const uint32_t modelWidth = lowRes ? lowWidth : width, modelHeight = lowRes ? lowHeight : height;
					const auto eyeRegion = (crop.w && crop.h) ? NR::ToGuideRegion(crop) : NR::GuideRegion{ 0, 0, modelWidth, modelHeight };
					NR::GuideParameters guides;
					guides.depth = eyeRegion;
					guides.motion = eyeRegion;
					guides.colorOutput = eyeRegion;
					// MotionBlur produces normalized eye-UV displacement; NR consumes input-pixel displacement.
					guides.motionScaleX = useResolutionMotionScale ? static_cast<float>(modelWidth) : 1.0f;
					guides.motionScaleY = useResolutionMotionScale ? static_cast<float>(modelHeight) : 1.0f;
					guides.depthInverted = globals::features::reverseZ.IsActive();
					if (previousModel[i] != NR::Cadence::kNoModelFrame &&
						static_cast<uint64_t>(diagnostic.number) - previousModel[i] > 1 && tuning.skipFrameGapMode == 0) {
						const float gapScale = NR::Cadence::GapScale(static_cast<uint64_t>(diagnostic.number), previousModel[i]);
						guides.motionScaleX *= gapScale;
						guides.motionScaleY *= gapScale;
						eye.frame.frameTimeMs = NR::SanitizeFrameTimeMs(eye.frame.frameTimeMs * gapScale);
					}
					const NR::ProtectionResources protection{
						materialMaskInFlight && eye.materialMask ? eye.materialMask->resource.get() : nullptr
					};
					const auto& modelColor = lowRes ? eye.lowColor : eye.color;
					const auto& modelDepth = lowRes ? eye.lowDepth : eye.depth;
					const auto& modelMotion = lowRes ? eye.lowMotion : (eye.cropMotionActive ? eye.cropMotion : eye.motion);
					const auto& modelOutput = lowRes ? eye.lowOutput : eye.output;
					success = runtime.Evaluate(eyeCommands, i, modelColor->resource.get(), modelDepth->resource.get(),
						modelMotion->resource.get(), modelOutput->resource.get(), protection,
						modelWidth, modelHeight, guides, eye.frame, tuning);
				}
				diagnostic.result[i] = eye.frame.result;
				if (success)
					diagnostic.evaluated |= 1u << i;
				modelCrop[i] = success && !sbs && !lowRes ? Util::Region::ClampToFrame(region.eye[i], width, height) : Util::Region::kEmptyRegion;
				if (eye.frame.created) {
					diagnostic.created |= 1u << i;
					diagnostic.reset[i] |= NR::Diagnostics::FeatureCreated;
				}
				Transition(eyeCommands, eye, false, lowRes);
				if (success && modelVerify)
					success = EvaluateReference(eyeCommands, i, tuning);
			}
			interop.End();
		}
		if (success)
			materialMaskInFlight = false;
		if (diagnostic.options & NR::Diagnostics::SerializeGPU)
			interop.Drain();
		diagnostic.submittedFence = interop.SubmittedFence();
		diagnostic.completedFence = interop.CompletedFence();
		if (!success) {
			if (interop.UsedParallelLastSubmit()) {
				interop.DisableParallel();
				logger::warn("[NeuralRendering] an evaluate failed with the second eye on a parallel queue; Retry will use one queue");
			}
			diagnostics.FinishCapture(diagnostic.number);
			return false;
		}
		if (capture)
			interop.Drain();
		if (sbs) {
			CopySbsOutputs(modelVerify);
			if (modelVerify && !lowRes)
				reuseFrame = { true, true };
		}
		if (lowRes) {
			for (uint32_t i = 0; i < eyeCount; ++i) {
				EnsureGainResources(i);
				ExpandModelGain(i, reconstructionShader);
				reuseFrame[i] = true;
			}
		}
		if (staggerActive) {
			for (uint32_t i = 0; i < eyeCount; ++i) {
				EnsureGainResources(i);
				if (!reuseFrame[i]) {
					StoreGain(i);
					cadence.valid[i] = true;
				}
			}
			for (uint32_t i = 0; i < eyeCount; ++i) {
				if (!reuseFrame[i])
					continue;
				ReuseGain(i, static_cast<uint64_t>(diagnostic.number), tuning.crossEyeGain && globals::game::isVR && eyeCount == 2 && !reuseFrame[1 - i]);
			}
		}
		for (uint32_t i = 0; i < eyeCount; ++i) {
			if (!verifyEye[i])
				continue;
			const auto name = [i](const char* stage) { return std::format("{}_eye{}", stage, i); };
			diagnostics.DumpTexture(name("NR_verify_input").c_str(), eyes[i].color->resource11, diagnostic.number);
			diagnostics.DumpTexture(name("NR_verify_model").c_str(), eyes[i].output->resource11, diagnostic.number);
			diagnostics.DumpTexture(name("NR_verify_reuse").c_str(), eyes[i].reuseOutput->resource.get(), diagnostic.number);
		}
		if (capture)
			diagnostics.DumpTexture("02_output", reuseFrame[0] ? eyes[0].reuseOutput->resource.get() : eyes[0].output->resource11, diagnostic.number);
		if (diagnostic.options & NR::Diagnostics::BypassWriteback) {
			diagnostics.FinishCapture(diagnostic.number);
			return true;
		}
		for (uint32_t i = 0; i < eyeCount; ++i) {
			PrepareToneData(i);
			TransferColor(i, false);
		}
		if (capture) {
			diagnostics.DumpTexture("03_pre_composite", original->resource.get(), diagnostic.number);
		}
		const D3D11_BOX box{ 0, 0, 0, width, height, 1 };
		for (uint32_t i = 0; i < eyeCount; ++i) {
			context->CopySubresourceRegion(color, 0, i * width, 0, 0, eyes[i].resolved->resource.get(), 0, &box);
			diagnostic.copied |= 1u << i;
		}
		if (capture)
			diagnostics.DumpTexture("04_post_composite", color, diagnostic.number);
		// Capture stays open for Main_PostProcessing's pre-SR/post-SR stages; CaptureAfterUpscaling finishes it.
		captureDiagnostics = nullptr;
		return true;
	}
};

namespace
{
	/** @brief Actor-tracking call site, shared with GrassCollision; SKSE chains both hooks. */
	struct MainUpdate_UpdateRegionOfInterest
	{
		static void thunk();
		static inline REL::Relocation<decltype(thunk)> func;
	};

	void MainUpdate_UpdateRegionOfInterest::thunk()
	{
		func();
		globals::features::upscaling.neuralRendering.UpdateCombatState();
		globals::features::upscaling.neuralRendering.UpdateRegionOfInterest();
	}
}

NeuralRendering::NeuralRendering() :
	impl(std::make_unique<Impl>()) {}
NeuralRendering::~NeuralRendering() = default;

void NeuralRendering::InstallHooks()
{
	stl::write_thunk_call<MainUpdate_UpdateRegionOfInterest>(Util::MainUpdateCallSite());
	logger::debug("[NeuralRendering] Installed combat-state and actor-tracking hook");
}

void NeuralRendering::UpdateCombatState()
{
	std::optional<bool> inCombat;
	const auto* state = globals::state;
	auto* const ui = globals::game::ui;
	if (state && ui && !state->IsMainOrLoadingMenuOpen(ui) && globals::game::player)
		inCombat = globals::game::player->IsInCombat();
	combatState.Publish(inCombat, !state || state->IsPausedOrMenuOpen(ui));
}

void NeuralRendering::UpdateCalibration()
{
	const auto resources = GetStatus();
	if (FrameGenerationActive()) {
		calibration.Fail(NR::CropCalibration::Failure::kFrameGeneration);
	} else if (publishedState.load(std::memory_order_relaxed) != Status::State::kActive || !resources.eyes || !resources.width || !resources.height) {
		calibration.Fail(NR::CropCalibration::Failure::kNotActive);
	} else if (calibrationCropRejected.load(std::memory_order_relaxed)) {
		calibration.Fail(NR::CropCalibration::Failure::kReducedModel);
	} else {
		float gpuMs = 0.0f;
		if (globals::profiler) {
			globals::profiler->RequestCapture();
			if (NR::CropCalibration::ConsumeCapture(globals::profiler->GetCapturedGpuFrameCount(), lastCalibrationGpuFrame)) {
				for (const auto& timer : globals::profiler->GetResults()) {
					if (timer.valid && timer.activeGpu && timer.name == "Upscaling::NREvaluate")
						gpuMs = timer.gpuTimeMs;
				}
			}
		}
		calibration.AddFrame(gpuMs);
	}
	Util::Region::StereoRegion forced;
	if (calibration.Running() && calibration.CurrentFraction() < 1.0f) {
		const auto bounds = NR::CenteredBounds(calibration.CurrentFraction());
		for (uint32_t eye = 0; eye < resources.eyes; ++eye)
			forced.eye[eye] = Util::Region::PixelRegionFromBounds(bounds, resources.width, resources.height, NR::ActorRegion::kTightPadding);
		forced.active = true;
	}
	if (calibration.GetResult().state == NR::CropCalibration::State::kDone)
		calibratedKneeFraction = calibration.GetResult().kneeFraction;
	std::scoped_lock lock(regionMutex);
	regionStabilizer.Reset();
	region = forced;
	actorBox = {};
	calibrationResult = calibration.GetResult();
}

NR::CropCalibration::Result NeuralRendering::GetCalibration() const
{
	std::scoped_lock lock(regionMutex);
	return calibrationResult;
}

void NeuralRendering::UpdateRegionOfInterest()
{
	if (calibrationRequested.exchange(false, std::memory_order_relaxed)) {
		calibrationCropRejected.store(false, std::memory_order_relaxed);
		calibration.Start();
		std::scoped_lock lock(regionMutex);
		calibrationResult = calibration.GetResult();
	}
	if (calibration.Running()) {
		UpdateCalibration();
		return;
	}
	Util::Region::StereoRegion next, nextActorBox;
	uint32_t eyeWidth = 0, eyeHeight = 0;
	RE::ActorHandle winner;
	if (regionEnabled.load(std::memory_order_relaxed) && publishedState.load(std::memory_order_relaxed) == Status::State::kActive) {
		const auto resources = GetStatus();
		const auto eyes = resources.eyes;
		eyeWidth = eyes ? resources.width : 0u;
		eyeHeight = resources.height;
		if (eyeWidth && eyeHeight) {
			const auto fit = regionFit.load(std::memory_order_relaxed);
			const bool group = regionGroup.load(std::memory_order_relaxed);
			const auto camera = Util::GetEyePosition(0);
			constexpr float maxSqDistance = NR::ActorRegion::kMaxActorDistance * NR::ActorRegion::kMaxActorDistance;
			const auto* playerCamera = globals::game::playerCamera;
			const bool playerIsSeparateFromCamera = !globals::game::isVR && playerCamera && playerCamera->IsInThirdPerson();
			std::vector<RegionCandidate> candidates;
			Util::ForEachLoadedActor([&](RE::Actor* a_actor) {
				if (!a_actor || !a_actor->Is3DLoaded() || (a_actor == globals::game::player && !playerIsSeparateFromCamera))
					return;
				if (camera.GetSquaredDistance(a_actor->GetPosition()) > maxSqDistance)
					return;
				const auto handle = a_actor->GetHandle();
				const bool incumbent = static_cast<bool>(trackedActor) && handle == trackedActor;
				const float score = ActorProminenceScore(a_actor, eyes, incumbent);
				if (score > 0.0f)
					candidates.push_back({ handle, score });
			});
			std::sort(candidates.begin(), candidates.end(), [](const RegionCandidate& a_left, const RegionCandidate& a_right) {
				return a_left.score > a_right.score;
			});
			uint32_t members = 0, tested = 0;
			for (const auto& candidate : candidates) {
				auto actor = candidate.handle.get();
				if (!actor)
					continue;
				if (!winner) {
					if (!ProjectActorRegion(actor.get(), next, nextActorBox, eyeWidth, eyeHeight, eyes, fit))
						continue;
					next.active = true;
					winner = candidate.handle;
					if (!group)
						break;
					members = 1;
					continue;
				}
				if (members >= NR::ActorRegion::kMaxGroupActors || tested++ >= NR::ActorRegion::kMaxGroupCandidatesTested)
					break;
				Util::Region::StereoRegion memberRegion, memberBox;
				if (!ProjectActorRegion(actor.get(), memberRegion, memberBox, eyeWidth, eyeHeight, eyes, fit))
					continue;
				for (uint32_t eye = 0; eye < eyes; ++eye) {
					if (!memberBox.eye[eye].w || !memberBox.eye[eye].h)
						memberRegion.eye[eye] = Util::Region::kEmptyRegion;
				}
				if (!Util::Region::TryMergeRegions(next, memberRegion, eyeWidth, eyeHeight, eyes, NR::ActorRegion::GroupAreaCap(calibratedKneeFraction)))
					continue;
				for (uint32_t eye = 0; eye < eyes; ++eye)
					nextActorBox.eye[eye] = Util::Region::UnionNonEmpty(nextActorBox.eye[eye], memberBox.eye[eye]);
				++members;
			}
		}
	}
	trackedActor = winner;
	std::scoped_lock lock(regionMutex);
	if (eyeWidth && eyeHeight) {
		region = regionStabilizer.Update(next, eyeWidth, eyeHeight);
		Util::Region::MatchEyeSizes(region, eyeWidth, eyeHeight);
		actorBox = nextActorBox;
	} else {
		regionStabilizer.Reset();
		region = {};
		actorBox = {};
	}
}

Util::Region::StereoRegion NeuralRendering::GetRegionOfInterest() const
{
	std::scoped_lock lock(regionMutex);
	return region;
}

Util::Region::StereoRegion NeuralRendering::GetActorBox() const
{
	std::scoped_lock lock(regionMutex);
	return actorBox;
}

const char* NeuralRendering::RegionSourceName(RegionSource a_source)
{
	switch (a_source) {
	case RegionSource::kActor:
		return "actor";
	case RegionSource::kFovea:
		return "fovea";
	case RegionSource::kBoth:
		return "both";
	default:
		return "none";
	}
}

bool NeuralRendering::FrameGenerationActive()
{
	return Upscaling::FrameGenerationActive();
}

bool NeuralRendering::DialogueOpen()
{
	return globals::game::ui && globals::game::ui->IsMenuOpen(RE::DialogueMenu::MENU_NAME);
}

void NeuralRendering::SetupResources() { retryRequested = recreate = resetHistory = true; }
void NeuralRendering::ResetHistory() { resetHistory = true; }
void NeuralRendering::OnTuningReplaced(const NR::Tuning& previous, const NR::Tuning& current)
{
	if (current.CreationValuesDiffer(previous))
		recreate = true;
	resetHistory = true;
}
void NeuralRendering::ClearShaderCache() { retryRequested = clearShaders = resetHistory = true; }

NR::CombatPauseSnapshot NeuralRendering::ResolveCombatPause(bool enabled)
{
	std::scoped_lock lock(combatPauseMutex);
	const auto* state = globals::state;
	const auto frame = state ? state->frameCount : UINT32_MAX;
	if (combatPause.HasFrame(frame))
		return combatPause.GetSnapshot();
	const auto sample = combatState.GetSnapshot();
	const bool wasPaused = combatPause.GetSnapshot().IsPaused();
	const auto decision = combatPause.Update(frame, enabled, GetTickCount64(), sample.inCombat, sample.gamePaused);
	if (wasPaused != decision.IsPaused())
		resetHistory = true;
	return decision;
}

void NeuralRendering::Reset(bool enabled, bool pauseInCombat, bool regionOfInterest, uint32_t cropFit, bool cropGroup, bool allowUnverified, const std::string& variant)
{
	ResolveCombatPause(enabled && pauseInCombat);
	if (allowUnverifiedRuntime.exchange(allowUnverified, std::memory_order_relaxed) != allowUnverified)
		swapRuntime.store(true, std::memory_order_relaxed);
	{
		std::scoped_lock lock(variantMutex);
		if (runtimeVariant != variant) {
			runtimeVariant = variant;
			swapRuntime.store(true, std::memory_order_relaxed);
		}
	}
	regionEnabled.store(enabled && regionOfInterest, std::memory_order_relaxed);
	regionFit.store(cropFit, std::memory_order_relaxed);
	regionGroup.store(cropGroup, std::memory_order_relaxed);
	diagnostics.SetDeveloperMode(globals::state->IsDeveloperMode());
	if (enabled)
		diagnostics.EndFrame(globals::state->frameCount, globals::state->worldRenderedThisFrame, globals::state->IsPausedOrMenuOpen(globals::game::ui));
	if (!enabled)
		retryRequested = true;
	if (!enabled || !globals::state->worldRenderedThisFrame)
		resetHistory = true;
}

void NeuralRendering::PublishStatus(Status::State state, std::string text)
{
	Status next;
	next.state = state;
	next.text = std::move(text);
	next.failed = state == Status::State::kFailed;
	next.runtimeVersion = impl->runtime.Version();
	next.capability = impl->runtime.Capability();
	next.width = impl->width;
	next.height = impl->height;
	next.eyes = impl->eyeCount;
	next.modelWidth = impl->lowWidth ? impl->lowWidth : impl->width;
	next.modelHeight = impl->lowWidth ? impl->lowHeight : impl->height;
	std::scoped_lock lock(statusMutex);
	status = std::move(next);
	publishedState.store(state, std::memory_order_relaxed);
}

void NeuralRendering::PublishFailure(const std::string& detail)
{
	PublishStatus(Status::State::kFailed, std::format("{} {}", T(TKEY("status_failed"), "Neural Rendering stopped:"), detail));
}

void NeuralRendering::PublishResources()
{
	std::scoped_lock lock(statusMutex);
	status.width = impl->width;
	status.height = impl->height;
	status.eyes = impl->eyeCount;
	status.modelWidth = impl->lowWidth ? impl->lowWidth : impl->width;
	status.modelHeight = impl->lowWidth ? impl->lowHeight : impl->height;
}

NeuralRendering::Status NeuralRendering::GetStatus() const
{
	std::scoped_lock lock(statusMutex);
	auto snapshot = status;
	{
		std::scoped_lock combatLock(combatPauseMutex);
		snapshot.combatPause = combatPause.GetSnapshot();
	}
	if (snapshot.text.empty())
		snapshot.text = T(TKEY("status_off"), "Off");
	snapshot.lastAppliedFrame = appliedFrame.load(std::memory_order_relaxed);
	snapshot.appliedFrames = appliedFrames.load(std::memory_order_relaxed);
	snapshot.ngxResult = { lastNgxResult[0].load(std::memory_order_relaxed), lastNgxResult[1].load(std::memory_order_relaxed) };
	snapshot.materialStrengthActive = materialStrengthActive.load(std::memory_order_relaxed);
	snapshot.materialStrengthAvailable = materialStrengthAvailable.load(std::memory_order_relaxed);
	snapshot.skipFrameReuseActive = skipFrameReuseActive.load(std::memory_order_relaxed);
	snapshot.modelFrames = modelFrames.load(std::memory_order_relaxed);
	snapshot.reuseFrames = reuseFrames.load(std::memory_order_relaxed);
	snapshot.modelReconstruction = modelReconstruction.load(std::memory_order_relaxed);
	snapshot.modelReconstructionFallback = modelReconstructionFallback.load(std::memory_order_relaxed);
	const auto reuseMask = eyeReuseMask.load(std::memory_order_relaxed);
	snapshot.eyeReuse = { (reuseMask & 1u) != 0, (reuseMask & 2u) != 0 };
	for (size_t i = 0; i < snapshot.materialStrength.size(); ++i) {
		snapshot.materialStrength[i] = materialStrengthValues[i].load(std::memory_order_relaxed);
		snapshot.materialStructure[i] = materialStructureValues[i].load(std::memory_order_relaxed);
	}
	snapshot.materialEdgeSoftness = materialEdgeSoftness.load(std::memory_order_relaxed);
	snapshot.peripheralCompressionReason = peripheralCompressionReason.load(std::memory_order_relaxed);
	return snapshot;
}

std::string NeuralRendering::GetRuntimeVariant() const
{
	std::scoped_lock lock(variantMutex);
	return runtimeVariant;
}

std::vector<NeuralRendering::RuntimeBuild> NeuralRendering::GetRuntimeBuilds() const
{
	constexpr auto kRescanInterval = std::chrono::seconds(1);
	std::vector<std::string> variants;
	{
		std::scoped_lock lock(variantMutex);
		const auto now = std::chrono::steady_clock::now();
		if (now - variantScanTime >= kRescanInterval) {
			variantList = NR::DiscoverRuntimeVariants(RuntimeDirectory());
			variantScanTime = now;
		}
		variants = variantList;
	}
	std::vector<RuntimeBuild> builds;
	builds.push_back({ {}, NR::InspectRuntime(RuntimeDirectory()) });
	for (auto& variant : variants) {
		auto availability = NR::InspectRuntime(RuntimeDirectory(variant));
		builds.push_back({ std::move(variant), std::move(availability) });
	}
	return builds;
}

NR::RuntimeAvailability NeuralRendering::GetRuntimeAvailability() const
{
	return NR::InspectRuntime(RuntimeDirectory(GetRuntimeVariant()));
}

void NeuralRendering::DrawRuntimeDiagnostics() const
{
	// The Streamline table lists this file's version like any other DLL in that folder; the
	// verdict is what says whether that version is one the pass will actually load.
	const auto builds = GetRuntimeBuilds();
	const auto selected = GetRuntimeVariant();
	Util::DrawOpenFolderSelectable(T(TKEY("runtime_builds_title"), "Neural Rendering runtime builds (click to open folder)"), Upscaling::streamline.pluginDir.c_str());
	std::vector<std::string> headers = { T(TKEY("runtime_builds_build"), "Build"), T("ui.table.version", "Version"), T(TKEY("runtime_builds_status"), "Status"), T(TKEY("runtime_builds_in_use"), "In Use") };
	std::vector<std::vector<std::string>> rows;
	for (const auto& build : builds) {
		rows.push_back({ RuntimeBuildName(build.variant), build.availability.version.empty() ? "-" : build.availability.version,
			RuntimeStateLabel(build.availability.state), build.variant == selected ? T(TKEY("runtime_builds_yes"), "Yes") : "" });
	}
	const std::string validated = RuntimeStateLabel(NR::RuntimeAvailability::State::kReady);
	const std::string unverified = RuntimeStateLabel(NR::RuntimeAvailability::State::kUnvalidatedBuild);
	constexpr int kStatusColumn = 2;
	const std::string defaultName = RuntimeBuildName({});
	const std::vector<Util::TableSortFunc> sorters{
		[defaultName](const std::string& a, const std::string& b, bool ascending) {
			if (a == b)
				return false;
			if (a == defaultName || b == defaultName)
				return a == defaultName;
			return ascending ? a < b : a > b;
		},
		Util::VersionSortComparator
	};
	Util::ShowSortedStringTableStrings("nr_runtime_builds", headers, rows, 0, true, sorters, [&](int, int col, const std::string& value) {
		if (col != kStatusColumn) {
			ImGui::TextUnformatted(value.c_str());
			return;
		}
		const auto color = value == validated ? Util::Colors::GetSuccess() : value == unverified ? Util::Colors::GetWarning() :
		                                                                                           Util::Colors::GetTimerCritical();
		ImGui::TextColored(color, "%s", value.c_str());
	});
	const auto active = std::find_if(builds.begin(), builds.end(), [&](const RuntimeBuild& build) { return build.variant == selected; });
	const auto& availability = (active != builds.end() ? *active : builds.front()).availability;
	if (availability.Ready()) {
		Util::Text::Success(T(TKEY("runtime_validated"), "Neural Rendering runtime: %s %s is a validated build."), NR::kRuntimeFileName, availability.version.c_str());
		return;
	}
	Util::Text::WrappedWarning(T(TKEY("runtime_unavailable"), "Neural Rendering runtime: %s"), availability.reason.c_str());
	if (availability.AllowsLoad(globals::state && globals::state->IsDeveloperMode(), allowUnverifiedRuntime.load(std::memory_order_relaxed)))
		Util::Text::Disabled("%s", T(TKEY("runtime_developer_load"), "Loading this build because developer mode or the unverified-build option is on; its output is unverified."));
	else
		Util::Text::Disabled("%s", RuntimeFixHint(availability.state));
}

namespace
{
	constexpr uint32_t kMaterialChecklistColumns = 3;
	constexpr float kStrengthLegendWidthFraction = 0.6f;
	using MaterialSelection = std::array<uint8_t, NR::MaterialMap::kBits>;

	/** @brief NeuralRenderingCategory ids in the order the material checklists list them. */
	constexpr std::array<uint32_t, NR::MaterialMap::kBits> kMaterialListOrder{
		NR::MaterialStrength::kSkin, NR::MaterialStrength::kHair, NR::MaterialStrength::kEyes,
		NR::MaterialStrength::kFoliage, NR::MaterialStrength::kLandscape, NR::MaterialStrength::kCloth,
		NR::MaterialStrength::kMetal, NR::MaterialStrength::kNone
	};

	ImU32 ToColor(const NR::MaterialMap::Color& color)
	{
		return ImGui::ColorConvertFloat4ToU32(ImVec4(color.r, color.g, color.b, 1.0f));
	}

	/** @brief Draws one checkbox per material, three to a row, optionally led by its map colour; returns true when one changed. */
	bool DrawMaterialChecklist(MaterialSelection& selected, bool colourSwatches)
	{
		const std::array<const char*, NR::MaterialMap::kBits> labels{
			T(TKEY("category_skin"), "Skin"), T(TKEY("category_hair"), "Hair"), T(TKEY("category_eyes"), "Eyes"),
			T(TKEY("category_foliage"), "Foliage"), T(TKEY("category_landscape"), "Landscape"), T(TKEY("category_cloth"), "Cloth Gear"),
			T(TKEY("category_metal"), "Metal Gear"), T(TKEY("material_else"), "Everything Else")
		};
		bool changed = false;
		for (uint32_t i = 0; i < selected.size(); ++i) {
			ImGui::PushID(static_cast<int>(i));
			if (i % kMaterialChecklistColumns != 0)
				ImGui::SameLine();
			if (colourSwatches) {
				const auto& color = NR::MaterialMap::kColors[kMaterialListOrder[i]];
				ImGui::ColorButton("##swatch", ImVec4(color.r, color.g, color.b, 1.0f),
					ImGuiColorEditFlags_NoAlpha | ImGuiColorEditFlags_NoTooltip | ImGuiColorEditFlags_NoPicker | ImGuiColorEditFlags_NoDragDrop,
					ImVec2(ImGui::GetTextLineHeight(), ImGui::GetTextLineHeight()));
				ImGui::SameLine();
			}
			bool value = selected[i] != 0;
			if (ImGui::Checkbox(labels[i], &value)) {
				selected[i] = value ? 1 : 0;
				changed = true;
			}
			ImGui::PopID();
		}
		return changed;
	}

	/** @brief Select All and Select None for a material checklist; returns true when a button changed it. */
	bool DrawMaterialSelectionButtons(MaterialSelection& selected)
	{
		const auto before = selected;
		Util::DrawSelectionButtons(selected,
			T("feature.scene_manager.action.select_all", "Select All"),
			T("feature.scene_manager.action.select_none", "Select None"));
		return selected != before;
	}

	/** @brief Draws the colour bar the Strength map mode reads against, 0 at the left to 1 at the right. */
	void DrawStrengthLegend()
	{
		const ImVec2 origin = ImGui::GetCursorScreenPos();
		const float width = ImGui::GetContentRegionAvail().x * kStrengthLegendWidthFraction;
		const float height = ImGui::GetTextLineHeight();
		const auto& ramp = NR::MaterialMap::kStrengthRamp;
		const float segment = width / static_cast<float>(std::size(ramp) - 1);
		auto* drawList = ImGui::GetWindowDrawList();
		for (size_t i = 0; i + 1 < std::size(ramp); ++i) {
			const float left = origin.x + segment * static_cast<float>(i);
			drawList->AddRectFilledMultiColor(ImVec2(left, origin.y), ImVec2(left + segment, origin.y + height),
				ToColor(ramp[i]), ToColor(ramp[i + 1]), ToColor(ramp[i + 1]), ToColor(ramp[i]));
		}
		ImGui::Dummy(ImVec2(width, height));
		ImGui::TextUnformatted(T(TKEY("material_map_strength_legend"), "Strength: 0 at the left, 1 at the right"));
	}

	/** @brief Draws the by-material selection and the material map controls; returns true when any value changed. */
	/** @brief Draws the eye evaluation choice and, for Alternate eyes, how a skipped eye is handled. Returns true when something changed. */
	bool DrawEyeModeControls(NR::Tuning& tuning, bool developerMode)
	{
		bool changed = false;
		const std::array<const char*, NR::kEyeModeCount> labels{
			T(TKEY("eye_mode_parallel"), "Parallel eyes"),
			T(TKEY("eye_mode_side_by_side"), "Side by side (experimental)"),
			T(TKEY("eye_mode_alternate"), "Alternate eyes"),
			T(TKEY("eye_mode_separate"), "Separate eyes"),
		};
		const auto current = NR::GetEyeMode(tuning);
		if (ImGui::BeginCombo(T(TKEY("eye_mode"), "Eye Evaluation"), labels[static_cast<uint32_t>(current)])) {
			for (uint32_t i = 0; i < NR::kEyeModeCount; ++i) {
				const auto mode = static_cast<NR::EyeMode>(i);
				const bool experimental = mode == NR::EyeMode::kSideBySide;
				ImGui::BeginDisabled(experimental && !developerMode);
				if (Util::RoundedSelectable(labels[i], mode == current)) {
					NR::SetEyeMode(tuning, mode);
					changed = true;
				}
				ImGui::EndDisabled();
			}
			ImGui::EndCombo();
		}
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("eye_mode_tooltip"),
				"How the two eyes are evaluated. Parallel eyes runs each eye's model at once, the second on its own queue: the same image as separate eyes and about 1 ms faster (about 2 ms with Follow Foveation). Side by side evaluates both eyes as one image on a single instance: about 3 ms faster than separate eyes, with a small difference between the halves. Alternate eyes runs one eye's model per frame and reuses its gain on the other: about 3.5 ms faster than separate eyes, but it can mismatch the eyes where the reuse fails. Separate eyes runs one after the other and is the baseline to compare against. Side by side needs Developer Mode. The Performance profile selects Alternate eyes, with a per-eye interval of 3 unless you changed it."));
		if (current == NR::EyeMode::kAlternate) {
			int eyeInterval = static_cast<int>(tuning.skipFrameInterval);
			if (ImGui::SliderInt(T(TKEY("skip_frame_interval"), "Model Every Nth Frame (Per Eye)"), &eyeInterval, static_cast<int>(NR::Tuning::kMinSkipFrameInterval), static_cast<int>(NR::Tuning::kMaxSkipFrameInterval))) {
				tuning.skipFrameInterval = static_cast<uint32_t>(eyeInterval);
				changed = true;
			}
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T(TKEY("skip_frame_interval_tooltip"),
					"How many frames pass between model runs on each eye. 2 alternates the eyes every frame. 3 saves about 0.9 ms of GPU time per frame over 2 and 4 about 1.4 ms, at a small cost in accuracy that grows with the interval, so fast head and body motion can look softer."));
			const std::array<const char*, NR::Tuning::kMaxSkipFrameGapMode + 1> gapModeLabels{
				T(TKEY("skip_frame_gap_notify"), "Notify the model"),
				T(TKEY("skip_frame_gap_reset"), "Reset the eye's history"),
			};
			changed |= Util::Combo(T(TKEY("skip_frame_gap_mode"), "Gap Handling"), &tuning.skipFrameGapMode, gapModeLabels);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T(TKEY("skip_frame_gap_mode_tooltip"),
					"An eye the model skipped runs again after the per-eye interval. Notify the model scales the motion and the frame time it is given to cover the skipped frames; Reset the eye's history drops what it accumulated instead."));
			changed |= ImGui::Checkbox(T(TKEY("cross_eye_gain"), "Fill Gaps From The Other Eye"), &tuning.crossEyeGain);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T(TKEY("cross_eye_gain_tooltip"),
					"Where a reused eye could not take its own earlier gain (a surface that just came into view), it takes the gain the other eye's model frame computed this frame for the same surface. Costs one extra sample per such pixel and no extra model time."));
		}
		return changed;
	}

	/** @brief Draws the model scale and its guided upsample. The scale applies on release, because each size rebuilds the model. Returns true when it changed. */
	bool DrawModelScaleControls(NR::Tuning& tuning, bool developerMode)
	{
		bool changed = false;
		const bool unusedByMode = globals::game::isVR && NR::GetEyeMode(tuning) == NR::EyeMode::kAlternate;
		ImGui::BeginDisabled(unusedByMode);
		const char* label = T(TKEY("model_scale"), "Model Scale");
		const ImGuiID id = ImGui::GetID(label);
		ImGuiStorage* storage = ImGui::GetStateStorage();
		const ImGuiID draggingId = ImGui::GetID("modelScaleDragging");
		float dragged = storage->GetFloat(id, tuning.modelScale);
		if (!storage->GetBool(draggingId, false))
			dragged = tuning.modelScale;
		ImGui::SliderFloat(label, &dragged, NR::Tuning::kMinModelScale, NR::Tuning::kMaxModelScale, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		const bool dragActive = ImGui::IsItemActive();
		const bool dragDone = ImGui::IsItemDeactivatedAfterEdit();
		storage->SetFloat(id, dragged);
		storage->SetBool(draggingId, dragActive);
		if (dragDone) {
			tuning.modelScale = dragged;
			changed = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("model_scale_tooltip"),
				"Lower values can improve performance but reduce Neural Rendering quality and detail. Does not apply with Alternate eyes."));
		const ImGuiID compressionId = ImGui::GetID("peripheralCompression");
		const ImGuiID compressionDraggingId = ImGui::GetID("peripheralCompressionDragging");
		int compression = storage->GetBool(compressionDraggingId, false) ? storage->GetInt(compressionId, 0) : static_cast<int>(tuning.peripheralCompressionPercent);
		ImGui::SliderInt(T(TKEY("peripheral_compression"), "Peripheral Compression"), &compression, 0, NR::kMaximumPeripheralCompressionPercent, "%d%%", ImGuiSliderFlags_AlwaysClamp);
		storage->SetInt(compressionId, compression);
		storage->SetBool(compressionDraggingId, ImGui::IsItemActive());
		if (ImGui::IsItemDeactivatedAfterEdit()) {
			tuning.peripheralCompressionPercent = static_cast<uint32_t>(compression);
			changed = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("peripheral_compression_tooltip"),
				"Higher values can improve performance but reduce Neural Rendering quality toward the edges of the view. More detail is kept in the centre. Does not apply with Alternate eyes or when limited to a tracked actor."));
		if (developerMode) {
			ImGui::BeginDisabled(tuning.modelScale >= NR::Tuning::kMaxModelScale && tuning.peripheralCompressionPercent == 0);
			changed |= ImGui::Checkbox(T(TKEY("model_guided_upsample"), "Improve low-resolution NR"), &tuning.modelGuidedUpsample);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T(TKEY("model_guided_upsample_tooltip"),
					"Helps preserve edges when NR resolution is reduced or compression is used. On by default. Off can look softer."));
			ImGui::EndDisabled();
		}
		ImGui::EndDisabled();
		return changed;
	}

	bool DrawMaterialControls(NR::Tuning& tuning, bool materialStrengthAvailable)
	{
		bool changed = false;
		ImGui::TextUnformatted(T(TKEY("material_apply_to"), "Apply Neural Rendering To"));
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("material_apply_to_tooltip"),
				"Choose the materials Neural Rendering is applied to, using the labels the deferred pass writes. All selected is the normal behaviour. With a reduced Model Scale, strengths apply in the full-resolution composite. It changes where the effect shows, not how much model GPU time it costs, and needs the deferred pass. Fine-Tune Strengths sets partial amounts."));
		ImGui::PushID("materialSelection");
		MaterialSelection selected{};
		for (uint32_t i = 0; i < selected.size(); ++i)
			selected[i] = tuning.MaterialSelected(kMaterialListOrder[i]) ? 1 : 0;
		const auto before = selected;
		DrawMaterialSelectionButtons(selected);
		ImGui::SameLine();
		if (ImGui::SmallButton(T(TKEY("material_characters_only"), "Characters Only")))
			for (uint32_t i = 0; i < selected.size(); ++i)
				selected[i] = NR::MaterialStrength::kCharactersOnly[kMaterialListOrder[i]] > NR::MaterialStrength::kMinStrength ? 1 : 0;
		DrawMaterialChecklist(selected, false);
		ImGui::PopID();
		for (uint32_t i = 0; i < selected.size(); ++i) {
			if (selected[i] != before[i]) {
				tuning.SetMaterialSelected(kMaterialListOrder[i], selected[i] != 0);
				changed = true;
			}
		}
		if (ImGui::TreeNodeEx(T(TKEY("material_strengths"), "Fine-Tune Strengths"), ImGuiTreeNodeFlags_None)) {
			ImGui::PushID("materialStrength");
			bool strengthChanged = false;
			strengthChanged |= ImGui::SliderFloat(T(TKEY("category_skin"), "Skin"), &tuning.strengthSkin, NR::MaterialStrength::kMinStrength, NR::MaterialStrength::kMaxStrength, "%.2f", ImGuiSliderFlags_AlwaysClamp);
			strengthChanged |= ImGui::SliderFloat(T(TKEY("category_hair"), "Hair"), &tuning.strengthHair, NR::MaterialStrength::kMinStrength, NR::MaterialStrength::kMaxStrength, "%.2f", ImGuiSliderFlags_AlwaysClamp);
			strengthChanged |= ImGui::SliderFloat(T(TKEY("category_eyes"), "Eyes"), &tuning.strengthEyes, NR::MaterialStrength::kMinStrength, NR::MaterialStrength::kMaxStrength, "%.2f", ImGuiSliderFlags_AlwaysClamp);
			strengthChanged |= ImGui::SliderFloat(T(TKEY("category_foliage"), "Foliage"), &tuning.strengthFoliage, NR::MaterialStrength::kMinStrength, NR::MaterialStrength::kMaxStrength, "%.2f", ImGuiSliderFlags_AlwaysClamp);
			strengthChanged |= ImGui::SliderFloat(T(TKEY("category_landscape"), "Landscape"), &tuning.strengthLandscape, NR::MaterialStrength::kMinStrength, NR::MaterialStrength::kMaxStrength, "%.2f", ImGuiSliderFlags_AlwaysClamp);
			strengthChanged |= ImGui::SliderFloat(T(TKEY("category_cloth"), "Cloth Gear"), &tuning.strengthCloth, NR::MaterialStrength::kMinStrength, NR::MaterialStrength::kMaxStrength, "%.2f", ImGuiSliderFlags_AlwaysClamp);
			strengthChanged |= ImGui::SliderFloat(T(TKEY("category_metal"), "Metal Gear"), &tuning.strengthMetal, NR::MaterialStrength::kMinStrength, NR::MaterialStrength::kMaxStrength, "%.2f", ImGuiSliderFlags_AlwaysClamp);
			strengthChanged |= ImGui::SliderFloat(T(TKEY("material_else"), "Everything Else"), &tuning.strengthOther, NR::MaterialStrength::kMinStrength, NR::MaterialStrength::kMaxStrength, "%.2f", ImGuiSliderFlags_AlwaysClamp);
			if (strengthChanged) {
				tuning.SyncMaterialSwitch();
				changed = true;
			}
			int edgeSoftness = static_cast<int>(tuning.strengthEdgeSoftness);
			if (ImGui::SliderInt(T(TKEY("edge_softness"), "Edge Softness"), &edgeSoftness, 0, static_cast<int>(NR::MaterialStrength::kMaxEdgeSoftness))) {
				tuning.strengthEdgeSoftness = static_cast<uint32_t>(edgeSoftness);
				changed = true;
			}
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T(TKEY("edge_softness_tooltip"),
					"Blends each material's strength into its neighbours over this many pixels; 0 keeps a hard boundary between materials."));
			ImGui::PopID();
			ImGui::TreePop();
		}
		if (ImGui::TreeNodeEx(T(TKEY("structure_by_material"), "Structure by Material"), ImGuiTreeNodeFlags_None)) {
			ImGui::PushID("materialStructure");
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T(TKEY("structure_by_material_tooltip"),
					"Scales Neural Rendering's detail (structure) edit on each material: 0 removes that material's detail edit and 1 is the normal edit. Applies at full model size only and has no effect while the model runs reduced. While any material is reduced, NR's automatic mask is replaced by this material mask."));
			const std::array<const char*, NR::MaterialStrength::kCount> structureLabels{
				T(TKEY("material_else"), "Everything Else"), T(TKEY("category_skin"), "Skin"), T(TKEY("category_hair"), "Hair"),
				T(TKEY("category_eyes"), "Eyes"), T(TKEY("category_foliage"), "Foliage"), T(TKEY("category_landscape"), "Landscape"),
				T(TKEY("category_cloth"), "Cloth Gear"), T(TKEY("category_metal"), "Metal Gear")
			};
			const auto structureMembers = NR::Tuning::StructureMembers();
			bool structureChanged = false;
			for (uint32_t row = 1; row <= NR::MaterialStrength::kCount; ++row) {
				const uint32_t category = row % NR::MaterialStrength::kCount;
				structureChanged |= ImGui::SliderFloat(structureLabels[category], &(tuning.*structureMembers[category]),
					NR::MaterialStrength::kMinStrength, NR::MaterialStrength::kMaxStrength, "%.2f", ImGuiSliderFlags_AlwaysClamp);
			}
			if (structureChanged)
				changed = true;
			ImGui::PopID();
			ImGui::TreePop();
		}
		if ((tuning.materialStrength || NR::MaterialStrength::HasStructureEdits(tuning.MaterialStrengths())) && !materialStrengthAvailable)
			Util::Text::WrappedWarning("%s", T(TKEY("material_unavailable"), "Neural Rendering by material is unavailable this session, so the whole frame is processed. Check the log; Retry NR or restarting the game retries."));
		if (ImGui::Checkbox(T(TKEY("material_map"), "Show Material Map"), &tuning.showMaterialMap))
			changed = true;
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("material_map_tooltip"),
				"Tints each pixel by the material the deferred pass labelled it, so a character the classification mislabels is visible. The filter picks which materials show; the mode picks the category's colour or a colour ramp of the strength the by-material selection gives that pixel, read at the pixel without Edge Softness. Needs the deferred pass; unlabelled pixels follow Everything Else."));
		ImGui::BeginDisabled(!tuning.showMaterialMap);
		ImGui::PushID("materialMap");
		const std::array<const char*, NR::MaterialMap::kMaxMode + 1> materialMapModeLabels{
			T(TKEY("material_map_category"), "Category colours"),
			T(TKEY("material_map_strength"), "Strength"),
		};
		changed |= Util::Combo(T(TKEY("material_map_mode"), "Map Mode"), &tuning.materialMapMode, materialMapModeLabels);
		if (tuning.materialMapMode == static_cast<uint32_t>(NR::MaterialMap::Mode::kStrength))
			DrawStrengthLegend();
		ImGui::TextUnformatted(T(TKEY("material_map_filter"), "Show"));
		MaterialSelection shown{};
		for (uint32_t i = 0; i < shown.size(); ++i)
			shown[i] = NR::MaterialMap::Contains(tuning.materialMapFilter, kMaterialListOrder[i]) ? 1 : 0;
		bool filterChanged = DrawMaterialSelectionButtons(shown);
		filterChanged |= DrawMaterialChecklist(shown, true);
		if (filterChanged) {
			for (uint32_t i = 0; i < shown.size(); ++i)
				tuning.materialMapFilter = NR::MaterialMap::Set(tuning.materialMapFilter, kMaterialListOrder[i], shown[i] != 0);
			changed = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("material_map_filter_tooltip"),
				"Each swatch is the colour that material is drawn in. A material that is off keeps its normal pixels."));
		ImGui::PopID();
		ImGui::EndDisabled();
		return changed;
	}

	/** @brief Draws the dialogue section of the situation profiles; the crop override follows the crop's enable state. Returns true when the crop override changed. */
	bool DrawContextProfiles(NR::Context::Profiles& contexts, bool cropDisabled)
	{
		bool cropChanged = false;
		if (ImGui::CollapsingHeader(T(TKEY("dialogue"), "Dialogue"))) {
			ImGui::PushID("dialogueProfile");
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T(TKEY("dialogue_tooltip"),
					"Changes only what Neural Rendering does while a dialogue is open. The default changes nothing: the normal frame and dialogue both follow the settings above."));
			bool onlyInDialogue = !contexts.normal.run;
			if (ImGui::Checkbox(T(TKEY("dialogue_only"), "Only in dialogue"), &onlyInDialogue)) {
				contexts.normal.run = !onlyInDialogue;
				contexts.dialogue.run = true;
			}
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T(TKEY("dialogue_only_tooltip"),
					"Evaluates Neural Rendering only while a dialogue is open, and leaves the frame's rendering untouched the rest of the time. The pass stays initialized, so opening a dialogue resumes it without a rebuild."));
			const std::array<const char*, 4> dialogueScopeLabels{
				T(TKEY("dialogue_same_as_normal"), "Same as normal"),
				T(TKEY("dialogue_scope_everything"), "Everything"),
				T(TKEY("dialogue_scope_characters"), "Skin, hair and eyes"),
				T(TKEY("dialogue_scope_characters_foliage"), "Skin, hair, eyes and foliage"),
			};
			Util::Combo(T(TKEY("dialogue_scope"), "In dialogue, apply Neural Rendering to"), &contexts.dialogue.scope, dialogueScopeLabels);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T(TKEY("dialogue_scope_tooltip"),
					"What Neural Rendering applies to while a dialogue is open. Choosing a scope keeps the by-material lane bound the whole time, at a cost of about 0.04 ms, so entering and leaving dialogue never rebuilds Neural Rendering."));
			ImGui::BeginDisabled(cropDisabled);
			const std::array<const char*, 2> dialogueRegionLabels{
				T(TKEY("dialogue_same_as_normal"), "Same as normal"),
				T(TKEY("dialogue_region_full"), "Full frame"),
			};
			cropChanged |= Util::Combo(T(TKEY("dialogue_region"), "In dialogue, crop"), &contexts.dialogue.region, dialogueRegionLabels);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T(TKEY("dialogue_region_tooltip"),
					"Full frame evaluates the whole view during dialogue instead of the character's crop. It needs Limit to Tracked Actor on; Same as normal follows that setting."));
			ImGui::EndDisabled();
			ImGui::PopID();
		}
		return cropChanged;
	}
}

void NeuralRendering::DrawSettings(bool& enabled, NR::Context::Profiles& contexts, NR::Tuning& tuning)
{
	ImGui::PushID("NeuralRendering");
	const auto availability = GetRuntimeAvailability();
	const bool developerMode = globals::state->IsDeveloperMode();
	// An unavailable runtime must not strand a feature that is already on, so only the switch
	// from off is locked. The verdict is re-read when the file changes, so installing a build
	// mid-session unblocks the toggle without a restart.
	const bool loadable = availability.AllowsLoad(developerMode, tuning.allowUnverifiedRuntime);
	const bool lockEnable = !loadable && !enabled;
	ImGui::BeginDisabled(lockEnable);
	if (ImGui::Checkbox(T(TKEY("enable"), "Enable Neural Rendering"), &enabled))
		retryRequested = resetHistory = true;
	ImGui::EndDisabled();
	if (lockEnable) {
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted(availability.reason.c_str());
			ImGui::TextUnformatted(RuntimeFixHint(availability.state));
		}
	}
	if (!availability.Ready()) {
		if (loadable)
			Util::Text::WrappedWarning("%s", T(TKEY("runtime_developer_load"), "Loading this build because developer mode or the unverified-build option is on; its output is unverified."));
		else
			Util::Text::Disabled("%s", RuntimeFixHint(availability.state));
		if (availability.state == NR::RuntimeAvailability::State::kUnvalidatedBuild) {
			ImGui::Checkbox(T(TKEY("allow_unverified"), "Use This Build Anyway"), &tuning.allowUnverifiedRuntime);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T(TKEY("allow_unverified_tooltip"),
					"Loads a 310.8.x or 310.9.x runtime that is not one of the builds checked in game. Its colour channels may be wrong; turn this off if the picture looks tinted."));
		}
	}
	ImGui::TextWrapped("%s", T(TKEY("description"),
								 "One display-referred NR proxy pass at eye render resolution, composed back into scene-linear HDR before DLSS/FSR and frame-generation capture. Requires an NR-capable NVIDIA GPU and a validated 310.8 or 310.9 runtime build."));
	bool changed = false;
	if (const auto builds = GetRuntimeBuilds(); builds.size() > 1) {
		size_t selected = 0;
		for (size_t i = 0; i < builds.size(); ++i) {
			if (builds[i].variant == tuning.runtimeVariant)
				selected = i;
		}
		if (ImGui::BeginCombo(T(TKEY("runtime_variant"), "Runtime Build"), RuntimeBuildLabel(builds[selected]).c_str())) {
			for (size_t i = 0; i < builds.size(); ++i) {
				if (Util::RoundedSelectable(RuntimeBuildLabel(builds[i]).c_str(), i == selected) && i != selected) {
					tuning.runtimeVariant = builds[i].variant;
					changed = true;
					resetHistory = true;
				}
			}
			ImGui::EndCombo();
		}
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("runtime_variant_tooltip"),
				"Which nvngx_dlssnr.dll to load: the file in the Streamline folder, or one kept in a subfolder of it. Switching unloads the running one and loads the other, and each build is checked on its own."));
	}
	if (availability.modelPresets) {
		const std::array<const char*, NR::Tuning::kMaxModelPreset + 1> presetLabels{
			T(TKEY("model_preset_original"), "Original"),
			T(TKEY("model_preset_newest"), "Newest (faster)"),
		};
		changed |= Util::Combo(T(TKEY("model_preset"), "Network"), &tuning.modelPreset, presetLabels);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("model_preset_tooltip"),
				"This runtime ships two networks. Original is the network of the 310.8 runtime. Newest costs less GPU time but changes the picture, so compare faces and hair before keeping it. The change recreates the model."));
	}
	if (ImGui::CollapsingHeader(T(TKEY("performance"), "Performance"), ImGuiTreeNodeFlags_DefaultOpen)) {
		ImGui::PushID("performance");
		if (globals::game::isVR && DrawEyeModeControls(tuning, developerMode)) {
			changed = true;
			resetHistory = true;
		}
		if (ImGui::Checkbox(T(TKEY("pause_in_combat"), "Pause NR During Combat"), &tuning.pauseInCombat)) {
			changed = true;
			resetHistory = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("pause_in_combat_tooltip"),
				"Pauses Neural Rendering for both eyes during player combat. Ordinary upscaling continues. Resumes with fresh history after three continuous seconds of peaceful, unpaused gameplay; the runtime stays initialized."));
		if (globals::game::isVR) {
			if (ImGui::Checkbox(T(TKEY("region_follow_foveation"), "Follow Foveation"), &tuning.regionFollowFoveation)) {
				changed = true;
				resetHistory = true;
			}
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T(TKEY("region_follow_foveation_tooltip"),
					"With Foveation on, evaluates only the foveated region, narrowed to the tracked character's crop when that is set, so the periphery keeps its pre-Neural-Rendering content. The upscaler already replaces that periphery with the cheap stretched view."));
		}
		if (!globals::game::isVR) {
			int interval = static_cast<int>(tuning.flatReuseInterval);
			if (ImGui::SliderInt(T(TKEY("flat_reuse_interval"), "Model Every Nth Frame"), &interval, 1, static_cast<int>(NR::Tuning::kMaxFlatReuseInterval))) {
				tuning.flatReuseInterval = static_cast<uint32_t>(interval);
				changed = true;
				resetHistory = true;
			}
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T(TKEY("flat_reuse_interval_tooltip"),
					"Runs the model once per this many frames and carries its reprojected tone gain onto the frames between, which saves the model's GPU time on those frames: about 1.5 ms per frame at 2 and 2 ms at 3. A carried frame keeps the model's tone edit but not its detail, and a frame where the camera turns or moves quickly runs the model anyway. 1 runs the model every frame. Off while frame generation is active."));
			if (tuning.flatReuseInterval > 1 && developerMode) {
				if (ImGui::SliderFloat(T(TKEY("flat_reuse_max_turn"), "Run Model Above Turn (deg/frame)"), &tuning.flatReuseMaxTurnDegrees, 0.0f, NR::Tuning::kMaxFlatReuseTurnDegrees, "%.2f"))
					changed = true;
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::TextUnformatted(T(TKEY("flat_reuse_max_turn_tooltip"),
						"Runs the model on a frame where the camera turned more than this many degrees since the last frame, instead of carrying the old gain. 0 never falls back on turning."));
				if (ImGui::SliderFloat(T(TKEY("flat_reuse_max_move"), "Run Model Above Move (units/frame)"), &tuning.flatReuseMaxMoveUnits, 0.0f, NR::Tuning::kMaxFlatReuseMoveUnits, "%.1f"))
					changed = true;
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::TextUnformatted(T(TKEY("flat_reuse_max_move_tooltip"),
						"Runs the model on a frame where the camera moved more than this many world units since the last frame, instead of carrying the old gain. 0 never falls back on movement."));
			}
		}
		if (ImGui::Checkbox(T(TKEY("region_of_interest"), "Limit to Tracked Actor"), &tuning.regionOfInterest)) {
			changed = true;
			resetHistory = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("region_of_interest_tooltip"),
				"Restricts Neural Rendering to a crop around the most prominent visible character, the one covering the most of the view with the centre favoured, and leaves the rest of the frame at pre-NR quality. Costs less GPU time when a character is on screen."));
		// The crop controls act only through a tracked crop, so they follow the toggle and are greyed
		// out without it instead of accepting edits that the pass ignores.
		ImGui::BeginDisabled(!tuning.regionOfInterest);
		if (ImGui::Checkbox(T(TKEY("crop_group"), "Include Nearby Characters"), &tuning.regionGroup)) {
			changed = true;
			resetHistory = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("crop_group_tooltip"),
				"Grows the crop to also cover the next most prominent characters while it stays under half the view, so a group is evaluated together. Off tracks one character."));
		if (ImGui::Checkbox(T(TKEY("region_overlay"), "Show Region Overlay"), &tuning.regionOverlay))
			changed = true;
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("region_overlay_tooltip"),
				"Draws the evaluated crop: a green outline in the game frame and the same rectangle over the preview below. Only meaningful with Limit to Tracked Actor on, and it draws nothing while no character is tracked, since the whole frame is evaluated then."));
		ImGui::EndDisabled();
		if (DrawModelScaleControls(tuning, developerMode)) {
			changed = true;
			resetHistory = true;
		}
		ImGui::PopID();
	}
	changed |= ImGui::SliderFloat(T(TKEY("overall_strength"), "NR Strength"), &tuning.overallStrength, NR::Tuning::kMinStrength, NR::Tuning::kMaxStrength, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("overall_strength_tooltip"),
			"How strongly Neural Rendering changes the picture, at no extra GPU cost. 0 leaves the picture unchanged, 1 is the normal look, and about 1.6 to 1.8 is close to running the model twice. High values can crush shadows and exaggerate flicker. Colour Strength is never raised above its own setting."));
	const std::array<const char*, NR::Tuning::kMaxStyle + 1> styleLabels{
		T(TKEY("style_0"), "Style 0"),
		T(TKEY("style_1"), "Style 1"),
		T(TKEY("style_2"), "Style 2"),
	};
	const bool styleChanged = Util::Combo(T(TKEY("style"), "Style"), &tuning.style, styleLabels);
	changed |= styleChanged;
	bool recreateTuning = false;
	changed |= ImGui::SliderFloat(T(TKEY("intensity"), "Intensity"), &tuning.intensity, NR::Tuning::kMinStrength, NR::Tuning::kMaxIntensity, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	changed |= ImGui::SliderFloat(T(TKEY("local_tone"), "Local Tone Strength"), &tuning.localToneStrength, NR::Tuning::kMinStrength, NR::Tuning::kMaxStrength, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	changed |= ImGui::SliderFloat(T(TKEY("local_structure"), "Local Structure Strength"), &tuning.localStructureStrength, NR::Tuning::kMinStrength, NR::Tuning::kMaxStrength, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	changed |= ImGui::SliderFloat(T(TKEY("skin_structure"), "Skin Structure Strength"), &tuning.skinStructureStrength, NR::Tuning::kAutomaticSkinStructure, NR::Tuning::kMaxStrength,
		tuning.skinStructureStrength == NR::Tuning::kAutomaticSkinStructure ? T(TKEY("skin_auto"), "Auto") : "%.2f", ImGuiSliderFlags_AlwaysClamp);
	changed |= ImGui::SliderFloat(T(TKEY("color_strength"), "Colour Strength"), &tuning.colorStrength, NR::Tuning::kMinColorStrength, NR::Tuning::kMaxColorStrength, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("color_strength_tooltip"),
			"How much of Neural Rendering's colour shift is applied on top of its brightness edit. 0 keeps the game's own colours; 1 takes the model's shift in full. Also scaled by the Category Tone Strengths. High values can tint skin and flicker."));
	if (ImGui::CollapsingHeader(T(TKEY("category_tone"), "Category Tone Strengths"))) {
		ImGui::PushID("categoryTone");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("category_tone_tooltip"),
				"Scales Neural Rendering's tone edit and colour shift per material: 0 leaves a material's brightness and colour untouched, 1 is the normal edit, and 2 doubles the tone edit. Materials the deferred buffer does not label are unaffected."));
		changed |= ImGui::SliderFloat(T(TKEY("category_skin"), "Skin"), &tuning.skinToneStrength, NR::Tuning::kMinStrength, NR::Tuning::kMaxStrength, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		changed |= ImGui::SliderFloat(T(TKEY("category_hair"), "Hair"), &tuning.hairToneStrength, NR::Tuning::kMinStrength, NR::Tuning::kMaxStrength, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		changed |= ImGui::SliderFloat(T(TKEY("category_eyes"), "Eyes"), &tuning.eyeToneStrength, NR::Tuning::kMinStrength, NR::Tuning::kMaxStrength, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		changed |= ImGui::SliderFloat(T(TKEY("category_foliage"), "Foliage"), &tuning.foliageToneStrength, NR::Tuning::kMinStrength, NR::Tuning::kMaxStrength, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		changed |= ImGui::SliderFloat(T(TKEY("category_landscape"), "Landscape"), &tuning.landscapeToneStrength, NR::Tuning::kMinStrength, NR::Tuning::kMaxStrength, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::PopID();
	}
	changed |= DrawMaterialControls(tuning, materialStrengthAvailable.load(std::memory_order_relaxed));
	const bool cropDisabled = !tuning.regionOfInterest;
	if (DrawContextProfiles(contexts, cropDisabled))
		resetHistory = true;
	if (Util::Button(T(TKEY("restore_defaults"), "Restore NR Defaults"))) {
		tuning = {};
		contexts = {};
		changed = recreateTuning = true;
	}
	ImGui::SameLine();
	if (Util::Button(T(TKEY("reset_history"), "Reset NR History")))
		resetHistory = true;
	if (enabled && Util::Button(T(TKEY("retry"), "Retry NR")))
		RequestRetry();
	if (globals::state->IsDeveloperMode() && ImGui::TreeNodeEx(T(TKEY("developer"), "Developer"), ImGuiTreeNodeFlags_None)) {
		ImGui::SeparatorText(T(TKEY("developer_model"), "Model input"));
		const bool autoMaskChanged = ImGui::Checkbox(T(TKEY("use_auto_mask"), "Use NGX Automatic Mask"), &tuning.useAutoMask);
		changed |= autoMaskChanged;
		recreateTuning |= autoMaskChanged;
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("use_auto_mask_tooltip"),
				"NVIDIA's built-in automatic mask. On is the normal setting; turning it off with no mask supplied is an untested configuration."));
		ImGui::SeparatorText(T(TKEY("developer_crop"), "Crop"));
		ImGui::BeginDisabled(cropDisabled);
		const std::array<const char*, NR::Tuning::kMaxRegionFit + 1> fitLabels{
			T(TKEY("crop_fit_padded"), "Padded"),
			T(TKEY("crop_fit_tight"), "Tight"),
		};
		if (Util::Combo(T(TKEY("crop_fit"), "Crop Fit"), &tuning.regionFit, fitLabels)) {
			changed = true;
			resetHistory = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("crop_fit_tooltip"),
				"How much margin the crop keeps around the tracked character. Padded keeps the normal margin; Tight evaluates the character's own outline with no margin, for checking what the crop covers."));
		ImGui::EndDisabled();
		// The sweep forces its own centred crops, so it stays usable without a tracked actor.
		if (Util::Button(T(TKEY("crop_calibrate"), "Calibrate Crop Cost")))
			RequestCalibration();
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("crop_calibrate_tooltip"),
				"Measures how Neural Rendering's GPU time falls as the crop shrinks, over about half a minute, and finds the largest crop that is still about as cheap as the smallest. Turn frame generation off first; it skews the timing."));
		const auto calibrationState = GetCalibration();
		if (calibrationState.state == NR::CropCalibration::State::kRunning) {
			ImGui::TextUnformatted(T(TKEY("crop_calibrate_running"), "Calibrating..."));
		} else if (calibrationState.state == NR::CropCalibration::State::kFailed) {
			ImGui::TextUnformatted(T(TKEY("crop_calibrate_failed"), "Calibration failed: frame generation on, Model Scale below 1, Neural Rendering not running, or no timing data."));
		} else if (calibrationState.state == NR::CropCalibration::State::kDone) {
			for (size_t step = 0; step < NR::CropCalibration::kSteps; ++step)
				ImGui::Text("%3.0f%%: %.2f ms", NR::CropCalibration::kFractions[step] * 100.0f, calibrationState.stepMs[step]);
			ImGui::Text(T(TKEY("crop_calibrate_knee"), "Largest crop that is still cheap: %.0f%%"), calibrationState.kneeFraction * 100.0f);
			if (calibrationState.stabilityRatio > kCalibrationUnstableRatio)
				ImGui::TextUnformatted(T(TKEY("crop_calibrate_unstable"), "Timing was unsteady between passes; run it again."));
		}
		ImGui::SeparatorText(T(TKEY("developer_measurement"), "Measurement"));
		changed |= ImGui::Checkbox(T(TKEY("model_verify"), "Compare Against Full Size"), &tuning.modelVerify);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("model_verify_tooltip"),
				"With Side by side or a Model Scale below 1, also evaluates each eye alone at full size every frame so a verify capture can compare the two. Roughly doubles the model's GPU time."));
		changed |= ImGui::Checkbox(T(TKEY("mirror_eyes"), "Mirror Left Eye To Both Eyes"), &tuning.mirrorEyes);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("mirror_eyes_tooltip"),
				"Feeds the left eye's inputs to both eyes, to check that the two eyes get the same result. The right eye's picture is wrong while this is on."));
		ImGui::SeparatorText(T(TKEY("developer_diagnostics"), "Diagnostics"));
		if (ImGui::Checkbox("Use resolution-scaled NR motion", &impl->useResolutionMotionScale))
			resetHistory = true;
		diagnostics.DrawSettings();
		ImGui::TreePop();
	}
	if (changed)
		tuning.Sanitize();
	if (recreateTuning)
		recreate = resetHistory = true;
	const auto current = GetStatus();
	ImGui::TextWrapped("%s", current.text.c_str());
	if (enabled && tuning.pauseInCombat && current.combatPause.phase == NR::CombatPausePhase::Cooldown) {
		ImGui::TextUnformatted(T(TKEY("combat_resume_delay"), "Peaceful gameplay remaining:"));
		ImGui::SameLine();
		ImGui::Text("%.1f s", static_cast<double>(current.combatPause.remainingMs) / 1000.0);
	}
	if (current.capability.needsUpdatedDriver) {
		if (current.capability.minDriverMajor && current.capability.minDriverMinor) {
			const auto major = *current.capability.minDriverMajor;
			const auto minor = *current.capability.minDriverMinor;
			ImGui::TextWrapped("%s", std::vformat(T(TKEY("driver_update_needed"), "The runtime asks for NVIDIA driver {}.{} or newer."),
										 std::make_format_args(major, minor))
										 .c_str());
		} else {
			ImGui::TextWrapped("%s", T(TKEY("driver_update_needed_unknown"), "The runtime asks for a newer NVIDIA driver."));
		}
	}
	if (current.capability.hasMemory) {
		const auto mebibytes = current.capability.memoryBytes / kBytesPerMebibyte;
		ImGui::TextDisabled("%s", std::vformat(T(TKEY("model_memory"), "Model memory: {} MiB"), std::make_format_args(mebibytes)).c_str());
	}
	if (tuning.regionOverlay)
		DrawRegionPreview();
	ImGui::PopID();
}

void NeuralRendering::DrawRegionPreview()
{
	ImGui::Separator();
	// Panels draw on the rendering thread after the NR pass, so impl's preview texture needs no lock.
	const auto tracked = GetRegionOfInterest();
	const auto trackedBox = GetActorBox();
	const uint32_t sourceWidth = impl->width * impl->eyeCount;
	const uint32_t sourceHeight = impl->height;
	auto* preview = impl->original ? impl->original->srv.get() : nullptr;
	if (!preview || !sourceWidth || !sourceHeight) {
		ImGui::TextDisabled("%s", T(TKEY("region_overlay_unavailable"), "Crop preview appears once Neural Rendering runs a frame."));
		return;
	}
	const float maxWidth = std::min(kRegionPreviewMaxWidth, ImGui::GetContentRegionAvail().x);
	const float aspect = static_cast<float>(sourceWidth) / static_cast<float>(sourceHeight);
	const ImVec2 imageSize(maxWidth, maxWidth / aspect);
	const ImVec2 imageMin = ImGui::GetCursorScreenPos();
	Util::Subrect::ImageOpaque(preview, imageSize);
	std::array<Util::RegionOverlay::Region, kMaxPreviewRegions> rects{};
	size_t count = 0;
	const uint32_t eyes = std::min<uint32_t>(impl->eyeCount, 2);
	if (tracked.active) {
		for (uint32_t eye = 0; eye < eyes; ++eye) {
			const auto& crop = tracked.eye[eye];
			rects[count].rect = Util::Subrect::PixelRegion{ crop.x + eye * impl->width, crop.y, crop.w, crop.h };
			rects[count].label = eyes > 1 ? (eye == 0 ? "L" : "R") : nullptr;
			++count;
		}
	}
	if (trackedBox.active) {
		for (uint32_t eye = 0; eye < eyes; ++eye) {
			const auto& box = trackedBox.eye[eye];
			rects[count].rect = Util::Subrect::PixelRegion{ box.x + eye * impl->width, box.y, box.w, box.h };
			rects[count].color = kActorBoxPreviewColor;
			rects[count].label = "actor";
			++count;
		}
	}
	Util::RegionOverlay::Draw(imageMin, imageSize, sourceWidth, sourceHeight, std::span(rects.data(), count));
}

void NeuralRendering::DrawDiagnosticsOverlay()
{
	diagnostics.DrawOverlay(GetStatus().text);
}

void NeuralRendering::RecordStage(bool finishedPost)
{
	auto* main = globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN].texture;
	diagnostics.Stage(globals::state->frameCount, finishedPost, reinterpret_cast<uintptr_t>(main));
}

void NeuralRendering::CaptureBeforeUpscaling()
{
	if (!globals::state)
		return;
	auto& main = globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
	if (!diagnostics.VerifyReusePending() && !diagnostics.CaptureActive(globals::state->frameCount) && diagnostics.BeginCapture(globals::state->frameCount))
		diagnostics.CaptureStage("00_original_scene", Util::AsReal(main.texture), globals::state->frameCount);
	diagnostics.CaptureStage("05_pre_sr", Util::AsReal(main.texture), globals::state->frameCount);
}

void NeuralRendering::CaptureAfterUpscaling()
{
	if (!globals::state)
		return;
	auto& main = globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
	diagnostics.CaptureStage("06_post_sr", Util::AsReal(main.texture), globals::state->frameCount);
	diagnostics.FinishCapture(globals::state->frameCount);
}

void NeuralRendering::DrawBeforeUpscaling(bool enabled, const NR::Context::Profiles& contexts, const NR::Tuning& tuning, uint32_t target, float2 renderSize)
{
	using Outcome = NR::Diagnostics::Outcome;
	const auto context = NR::Context::Resolve(contexts, DialogueOpen(), contextState);
	const auto combat = ResolveCombatPause(enabled && tuning.pauseInCombat);
	auto& diagnostic = diagnostics.BeginHook(globals::state->frameCount, target);
	const bool retryPending = retryRequested.load();
	const auto action = NR::DecideFrame({ enabled, context.suspended || combat.IsPaused(), globals::state->worldRenderedThisFrame, impl->failed,
		retryPending, impl->ready, impl->lastFrame, globals::state->frameCount, swapRuntime.load(std::memory_order_relaxed) });
	if (context.resetHistory)
		resetHistory = true;
	if (action == NR::FrameAction::ReleasePassResources) {
		diagnostic.outcome = Outcome::Disabled;
		// A latched failure may be a wedged queue, so its resources wait for Retry's draining teardown.
		if (impl->HasPassResources() && !impl->failed) {
			std::string failure;
			try {
				impl->ReleasePassResources();
			} catch (const winrt::hresult_error& error) {
				failure = winrt::to_string(error.message());
			} catch (const std::exception& error) {
				failure = error.what();
			}
			if (!failure.empty()) {
				diagnostic.outcome = Outcome::Error;
				LatchFailure();
				PublishFailure(failure);
				logger::error("[NeuralRendering] {}", failure);
				retryRequested = resetHistory = true;
				return;
			}
		}
		if (!impl->failed && publishedState.load(std::memory_order_relaxed) != Status::State::kOff) {
			logger::debug("[NeuralRendering] Disabled");
			PublishStatus(Status::State::kOff, T(TKEY("status_off"), "Off"));
		}
		retryRequested = resetHistory = true;
		return;
	}
	if (action == NR::FrameAction::Suspend) {
		diagnostic.outcome = Outcome::Suspended;
		const auto phase = context.suspended ? NR::CombatPausePhase::Disabled : combat.phase;
		if (!impl->failed && (publishedState.load(std::memory_order_relaxed) != Status::State::kSuspended || publishedCombatPhase != phase)) {
			const char* text = T(TKEY("status_waiting_dialogue"), "Waiting for dialogue");
			if (phase == NR::CombatPausePhase::Combat)
				text = T(TKEY("status_combat"), "Neural Rendering paused during combat");
			else if (phase == NR::CombatPausePhase::Cooldown)
				text = T(TKEY("status_combat_cooldown"), "Waiting for peaceful gameplay before resuming Neural Rendering");
			else if (phase == NR::CombatPausePhase::Unavailable)
				text = T(TKEY("status_combat_unavailable"), "Neural Rendering waiting for active gameplay and combat state");
			logger::debug("[NeuralRendering] Suspended: {}", text);
			PublishStatus(Status::State::kSuspended, text);
			publishedCombatPhase = phase;
		}
		return;
	}
	auto* state = globals::state;
	if (action == NR::FrameAction::SkipNoWorld) {
		diagnostic.outcome = Outcome::NoWorld;
		if (publishedState.load(std::memory_order_relaxed) == Status::State::kOff)
			PublishStatus(Status::State::kStarting, T(TKEY("status_starting"), "Starting..."));
		resetHistory = true;
		return;
	}
	const auto effective = [&] {
		auto resolved = NR::Context::EffectiveTuning(tuning, contexts, context.kind);
		if (!globals::state->IsDeveloperMode()) {
			resolved.sbsEvaluate = resolved.modelVerify = resolved.mirrorEyes = false;
		}
		if (globals::game::isVR && NR::GetEyeMode(resolved) == NR::EyeMode::kAlternate) {
			resolved.modelScale = NR::Tuning::kMaxModelScale;
			resolved.peripheralCompressionPercent = 0;
		}
		return resolved;
	}();
	const auto materialStrengths = effective.MaterialStrengths();
	const auto publishMaterialStrength = [this, &materialStrengths] {
		materialStrengthActive.store(impl->materialStrengthBound, std::memory_order_relaxed);
		materialStrengthAvailable.store(NR::MaterialStrength::IsAvailable(impl->lowWidth != 0,
											materialStrengthRejected.load(std::memory_order_relaxed), impl->materialStrengthDegraded, impl->materialCompositeDegraded),
			std::memory_order_relaxed);
		for (size_t i = 0; i < materialStrengths.strength.size(); ++i) {
			materialStrengthValues[i].store(materialStrengths.strength[i], std::memory_order_relaxed);
			materialStructureValues[i].store(materialStrengths.structure[i], std::memory_order_relaxed);
		}
		materialEdgeSoftness.store(materialStrengths.edgeSoftness, std::memory_order_relaxed);
	};
	try {
		// A retry raised after the decision stays pending for the next frame instead of being consumed by a skip.
		const bool retry = retryPending && retryRequested.exchange(false);
		const bool starting = action == NR::FrameAction::InitializeThenRun || action == NR::FrameAction::RebuildThenRun;
		// Consumed before the drain, so a drain that throws latches instead of rebuilding every frame.
		if (starting)
			swapRuntime.store(false, std::memory_order_relaxed);
		if (action == NR::FrameAction::RebuildThenRun) {
			// Retire both APIs before releasing a failed runtime and its shared resources.
			impl->interop.Drain();
			impl = std::make_unique<Impl>();
			resetHistory = true;
		}
		auto& work = *impl;
		if (retry) {
			work.peripheralResourcesFailed = false;
			work.materialStrengthDegraded = work.materialCompositeDegraded = false;
			work.materialMaskShader.Reset();
			materialStrengthRejected.store(false, std::memory_order_relaxed);
		}
		const auto selected = diagnostics.Selected();
		diagnostic.options = selected.options;
		if (diagnostic.options != work.lastDiagnosticOptions) {
			resetHistory = true;
			if ((diagnostic.options ^ work.lastDiagnosticOptions) & NR::Diagnostics::FeedCameraData) {
				work.interop.Drain();
				work.runtime.ResetFeatures();
			}
			work.lastDiagnosticOptions = diagnostic.options;
		}
		if (effective.modelPreset != work.lastModelPreset) {
			// The network is chosen when a feature is created, so a new choice needs new features.
			work.interop.Drain();
			work.runtime.ResetFeatures();
			resetHistory = true;
			work.lastModelPreset = effective.modelPreset;
		}
		if (action == NR::FrameAction::SkipLatched) {
			diagnostic.outcome = Outcome::FailedLatch;
			return;
		}
		if (action == NR::FrameAction::SkipDuplicate) {
			++diagnostic.duplicates;
			return;
		}
		// A rebuilt runtime starts uninitialized, so both actions end in Initialize().
		if (starting) {
			work.allowUnverifiedRuntime = allowUnverifiedRuntime.load(std::memory_order_relaxed);
			work.runtimeVariant = GetRuntimeVariant();
			work.Initialize();
			const auto luid = work.interop.AdapterLuid();
			logger::debug("[NeuralRendering] D3D12 device on renderer adapter LUID {:08X}:{:08X}", luid.HighPart, luid.LowPart);
		}
		if (clearShaders.exchange(false)) {
			work.prepareColor.Reset();
			work.prepareToneData.Reset();
			work.compositeColor.Reset();
			work.materialMaskShader.Reset();
			work.storeGain.Reset();
			work.reuseGain.Reset();
			work.downsampleLow.Reset();
			work.expandLow.Reset();
			work.offsetMotion.Reset();
			for (auto& shader : work.expandRgb)
				shader.Reset();
			for (auto& shader : work.downsamplePeripheral)
				shader.Reset();
			work.expandPeripheral.Reset();
			work.peripheralResourcesFailed = false;
		}
		const auto encodeMethod = (diagnostic.options & NR::Diagnostics::DilateMotion) != 0 ? Upscaling::UpscaleMethod::kDLSS : Upscaling::UpscaleMethod::kNONE;
		auto* shader = globals::features::upscaling.GetEncodeTexturesCS(encodeMethod, Upscaling::EncodeOutput::kTypedDepth);
		if (!work.ShadersSettled() || globals::features::upscaling.IsEncodeTexturesPending(encodeMethod, Upscaling::EncodeOutput::kTypedDepth)) {
			diagnostic.outcome = Outcome::Suspended;
			if (publishedState.load(std::memory_order_relaxed) != Status::State::kStarting)
				PublishStatus(Status::State::kStarting, T(TKEY("status_starting"), "Starting..."));
			resetHistory = true;
			return;
		}
		auto& targets = globals::game::renderer->GetRuntimeData().renderTargets;
		auto* color = Util::AsReal(targets[RE::RENDER_TARGETS::kMAIN].texture);
		Upscaling::EncodeInputViews inputs{};
		const char* missingInput = nullptr;
		if (!globals::features::upscaling.GetEncodeInputs(inputs, missingInput))
			throw std::runtime_error(std::format("Missing NR guide input ({})", missingInput));
		const auto count = Util::EyeCount();
		const auto gw = NR::EyeRenderWidth(static_cast<uint32_t>(renderSize.x), count);
		const auto gh = static_cast<uint32_t>(renderSize.y);
		D3D11_TEXTURE2D_DESC desc{};
		if (color)
			color->GetDesc(&desc);
		const auto w = gw;
		const auto h = gh;
		diagnostic.width = w;
		diagnostic.height = h;
		diagnostic.eyeCount = count;
		diagnostic.format = desc.Format;
		diagnostic.proxyFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
		diagnostic.source = reinterpret_cast<uintptr_t>(color);
		if (!NR::IsSupportedOutput(desc, w, h, count))
			throw std::runtime_error(std::format("Unsupported NR output: {}x{}, DXGI format {}, array {}, samples {}, guides {}x{}",
				desc.Width, desc.Height, static_cast<uint32_t>(desc.Format), desc.ArraySize, desc.SampleDesc.Count, gw, gh));
		for (auto* input : inputs) {
			D3D11_TEXTURE2D_DESC guide{};
			if (!input || !Util::GetTexture2DDesc(input, guide) || guide.Width < gw * count || guide.Height < gh ||
				guide.ArraySize != 1 || guide.SampleDesc.Count != 1)
				throw std::runtime_error("Missing or incompatible NR guide texture");
		}
		const bool calibrationRunning = GetCalibration().state == NR::CropCalibration::State::kRunning;
		auto lowExtent = NR::ModelExtent(effective.modelScale, w, h);
		NR::PeripheralCompressionPlan compression;
		if (effective.peripheralCompressionPercent) {
			const bool supported = !effective.regionOfInterest && !calibrationRunning &&
			                       !effective.mirrorEyes && work.useResolutionMotionScale && !state->IsMainOrLoadingMenuOpen() && diagnostic.options == 0 && selected.conversion == NR::Diagnostics::ColorConversion::Production &&
			                       selected.exposure == NR::Diagnostics::ExposureMode::Production && selected.composite == NR::Diagnostics::CompositeMode::Production;
			compression = NR::BuildPeripheralCompressionPlan(w, h, lowExtent.first ? lowExtent.first : w, lowExtent.second ? lowExtent.second : h,
				effective.peripheralCompressionPercent, supported, NR::kModelExtentAlignment, NR::kMinModelExtent);
			if (compression.Active()) {
				const auto reason = work.PreparePeripheralResources();
				if (reason != NR::PeripheralCompressionReason::Active)
					compression = { .reason = reason };
			}
			if (compression.Active())
				lowExtent = { compression.width, compression.height };
		}
		if (compression.Active() != work.peripheralPlan.Active() || (compression.Active() && compression.mapping != work.peripheralPlan.mapping))
			resetHistory = true;
		work.peripheralPlan = compression;
		peripheralCompressionReason.store(static_cast<uint32_t>(compression.reason), std::memory_order_relaxed);
		const bool providerRejected = materialStrengthRejected.load(std::memory_order_relaxed);
		const bool maskWanted = effective.materialStrength || NR::MaterialStrength::HasStructureEdits(materialStrengths);
		const bool materialStrengthWanted = (lowExtent.first != 0 ? effective.materialStrength : maskWanted) &&
		                                    NR::MaterialStrength::IsAvailable(lowExtent.first != 0, providerRejected, work.materialStrengthDegraded, work.materialCompositeDegraded);
		const bool providerStrengthWanted = maskWanted && !providerRejected && lowExtent.first == 0;
		if (providerStrengthWanted != work.materialStrengthOn) {
			recreate = resetHistory = true;
			work.materialStrengthOn = providerStrengthWanted;
		}
		const bool forceRecreate = recreate.exchange(false);
		diagnostic.recreated = forceRecreate || work.width != w || work.height != h || work.guideWidth != gw || work.guideHeight != gh || work.eyeCount != count || work.format != desc.Format;
		diagnostic.recreated |= work.lowWidth != lowExtent.first || work.lowHeight != lowExtent.second;
		work.sbsEnabled = effective.sbsEvaluate && count == 2;
		work.EnsureResources(w, h, gw, gh, count, desc.Format, forceRecreate, lowExtent.first, lowExtent.second);
		if (diagnostic.recreated)
			PublishResources();
		auto* prepare = work.prepareColor.get();
		auto* composite = work.compositeColor.get();
		if (!shader || !prepare || !composite)
			throw std::runtime_error("NR encoder or color-transfer shader unavailable");
		work.debugOptions = diagnostic.options;
		work.conversionMode = selected.conversion;
		work.exposureMode = selected.exposure;
		work.compositeMode = selected.composite;
		work.visualMode = selected.visual;
		work.manualExposure = selected.manualExposure;
		work.differenceStrength = selected.differenceStrength;
		work.splitPosition = selected.splitPosition;
		work.shadowProtect = selected.shadowProtect;
		work.highlightProtect = selected.highlightProtect;
		work.toneRadius = selected.toneRadius;
		uint32_t reset = NR::Diagnostics::FrameResetReasons(resetHistory.exchange(false), work.lastFrame, state->frameCount);
		auto boundedTuning = effective;
		boundedTuning.Sanitize();
		const bool cropUsable = NR::ModelTakesCrop(lowExtent.first, compression.Active());
		const bool cropActive = cropUsable && (boundedTuning.regionOfInterest || calibrationRunning);
		if (calibrationRunning && !cropUsable)
			calibrationCropRejected.store(true, std::memory_order_relaxed);
		work.region = cropActive ? GetRegionOfInterest() : Util::Region::StereoRegion{};
		work.actorBox = cropActive ? GetActorBox() : Util::Region::StereoRegion{};
		const bool actorCrop = work.region.active && !calibrationRunning;
		const bool foveatedRouteSuspended = state->IsMainOrLoadingMenuOpen();
		bool foveaClip = false;
		if (cropUsable && boundedTuning.regionFollowFoveation && !calibrationRunning && !foveatedRouteSuspended) {
			const auto& foveated = globals::features::upscaling.foveatedRender;
			Util::Subrect::UVRegion leftUV, rightUV;
			if (foveated.GetClipUV(0, leftUV) && foveated.GetClipUV(1, rightUV)) {
				const auto clip = NR::FoveaClip::BuildClip(std::array<Util::Subrect::UVRegion, 2>{ leftUV, rightUV }, w, h);
				if (clip.active) {
					Util::Region::ClipRegion(work.region, clip);
					NR::FoveaClip::ClipSubject(work.actorBox, clip);
					foveaClip = true;
				}
			}
		}
		auto source = RegionSource::kNone;
		if (actorCrop)
			source = foveaClip ? RegionSource::kBoth : RegionSource::kActor;
		else if (foveaClip)
			source = RegionSource::kFovea;
		regionSource.store(static_cast<uint32_t>(source), std::memory_order_relaxed);
		const auto regionPolicy = work.sbsEnabled || work.peripheralPlan.Active() ? NR::ActorRegion::kResetPolicy : NR::ActorRegion::kCompensatedResetPolicy;
		if (Util::Region::ShouldResetForRegion(regionPolicy, work.region, work.lastRegion, NR::ActorRegion::kHistoryTolerancePixels))
			reset |= NR::Diagnostics::RegionChanged;
		work.lastRegion = work.region;
		if (diagnostic.options & NR::Diagnostics::DisableTone)
			boundedTuning.localToneStrength = 0.0f;
		if (diagnostic.options & NR::Diagnostics::DisableStructure)
			boundedTuning.localStructureStrength = 0.0f;
		if (diagnostic.options & NR::Diagnostics::DisableSkin)
			boundedTuning.skinStructureStrength = NR::Tuning::kAutomaticSkinStructure;
		const auto compositeStrengths = boundedTuning.ResolveCompositeStrengths();
		work.toneLowStrength = compositeStrengths.toneLow;
		work.toneHighStrength = compositeStrengths.toneHigh;
		work.colorStrength = compositeStrengths.color;
		work.categoryToneStrength = { boundedTuning.skinToneStrength, boundedTuning.hairToneStrength,
			boundedTuning.eyeToneStrength, boundedTuning.foliageToneStrength, boundedTuning.landscapeToneStrength };
		work.regionOverlay = boundedTuning.regionOverlay;
		work.materialMapEnabled = boundedTuning.showMaterialMap;
		work.materialMapMode = boundedTuning.materialMapMode;
		work.materialMapFilter = boundedTuning.materialMapFilter;
		work.materialMapStrength = materialStrengths.strength;
		work.materialEdgeSoftness = materialStrengths.edgeSoftness;
		diagnostic.conversion = static_cast<uint32_t>(work.conversionMode);
		diagnostic.exposureMode = static_cast<uint32_t>(work.exposureMode);
		diagnostic.compositeMode = static_cast<uint32_t>(work.compositeMode);
		diagnostic.visualMode = static_cast<uint32_t>(work.visualMode);
		diagnostic.manualExposure = work.manualExposure;
		diagnostic.differenceStrength = work.differenceStrength;
		diagnostic.splitPosition = work.splitPosition;
		diagnostic.intensity = boundedTuning.intensity;
		diagnostic.localTone = boundedTuning.localToneStrength;
		diagnostic.localStructure = boundedTuning.localStructureStrength;
		diagnostic.skinStructure = boundedTuning.skinStructureStrength;
		const bool processed = work.Draw(color, inputs.data(), shader, reset, materialStrengthWanted, materialStrengths, boundedTuning, diagnostic, diagnostics);
		publishMaterialStrength();
		modelFrames.fetch_add(std::popcount(diagnostic.evaluated), std::memory_order_relaxed);
		reuseFrames.fetch_add(std::popcount(diagnostic.reused), std::memory_order_relaxed);
		eyeReuseMask.store(diagnostic.reused, std::memory_order_relaxed);
		skipFrameReuseActive.store(work.staggerActive, std::memory_order_relaxed);
		if (!processed)
			throw std::runtime_error(std::format("the NVIDIA runtime failed to process a frame. Update the GPU driver, then press Retry (NGX L/R 0x{:08X}/0x{:08X})",
				diagnostic.result[0], diagnostic.result[1]));
		appliedFrame.store(state->frameCount, std::memory_order_relaxed);
		modelReconstruction.store(work.reconstructionMode, std::memory_order_relaxed);
		modelReconstructionFallback.store(work.reconstructionFallback, std::memory_order_relaxed);
		appliedFrames.fetch_add(1, std::memory_order_relaxed);
		const uint32_t frameResets = diagnostic.reset[0] | diagnostic.reset[1];
		diagnostics.RecordFrame(frameResets, diagnostic.resetDrainMs);
		lastNgxResult[0].store(diagnostic.result[0], std::memory_order_relaxed);
		lastNgxResult[1].store(diagnostic.result[1], std::memory_order_relaxed);
		if (publishedState.load(std::memory_order_relaxed) != Status::State::kActive) {
			const auto runtime = work.runtime.Version();
			const auto luid = work.interop.AdapterLuid();
			PublishStatus(Status::State::kActive, FormatActiveStatus(runtime));
			logger::info("[NeuralRendering] active: runtime {} on adapter LUID {:08X}:{:08X}", runtime, luid.HighPart, luid.LowPart);
		} else if (diagnostic.recreated) {
			PublishStatus(Status::State::kActive, FormatActiveStatus(work.runtime.Version()));
		}
		diagnostic.outcome = (diagnostic.options & NR::Diagnostics::BypassWriteback) ? Outcome::Bypassed : Outcome::Applied;
		work.lastFrame = state->frameCount;
	} catch (const winrt::hresult_error& error) {
		diagnostic.outcome = Outcome::Error;
		const bool strengthHandled = RevertMaterialStrengthOnFailure(winrt::to_string(error.message()).c_str());
		publishMaterialStrength();
		if (strengthHandled)
			return;
		LatchFailure();
		PublishFailure(winrt::to_string(error.message()));
		logger::error("[NeuralRendering] D3D initialization/dispatch failed: 0x{:08X}", static_cast<uint32_t>(error.code().value));
	} catch (const std::exception& error) {
		diagnostic.outcome = Outcome::Error;
		const bool strengthHandled = RevertMaterialStrengthOnFailure(error.what());
		publishMaterialStrength();
		if (strengthHandled)
			return;
		LatchFailure();
		PublishFailure(error.what());
		logger::error("[NeuralRendering] {}", error.what());
	}
}

bool NeuralRendering::RevertMaterialStrengthOnFailure(const char* detail)
{
	if (!impl->materialMaskInFlight || impl->interop.DeviceRemoved())
		return false;
	impl->materialMaskInFlight = false;
	impl->materialStrengthBound = false;
	materialStrengthRejected.store(true, std::memory_order_relaxed);
	logger::warn("[NeuralRendering] material strength rejected ({}); Neural Rendering by material is off for this session", detail);
	return true;
}

void NeuralRendering::LatchFailure()
{
	if (NR::OnFailure(impl->interop.DeviceRemoved()) == NR::FailureAction::TeardownThenLatch) {
		// A removed device cannot be reused: the replacement starts latched, so only Retry rebuilds it.
		impl = std::make_unique<Impl>();
	}
	impl->failed = true;
}

#undef I18N_KEY_PREFIX
