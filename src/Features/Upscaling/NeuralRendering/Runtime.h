#pragma once

#include "Tuning.h"
#include "Utils/StringUtils.h"
#include "Utils/Subrect.h"

#include <Windows.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <d3d11.h>
#include <d3d12.h>
#include <filesystem>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace NR
{
	/** @brief True while the process is exiting: NGX teardown is skipped and nothing may log. */
	inline std::atomic<bool> processTerminating{ false };

	/** @brief Prefix that marks a failure as happening while the runtime starts up. */
	inline constexpr const char* kInitializationPrefix = "initialization failed: ";

	/** @brief Major version of the nvngx_dlssnr.dll builds this pass accepts. */
	inline constexpr uint32_t kRequiredRuntimeMajor = 310;
	/** @brief Minor version of the validated nvngx_dlssnr.dll builds. */
	inline constexpr uint32_t kRequiredRuntimeMinor = 8;
	/** @brief First minor version of the 310.9 line, which is accepted but never validated. */
	inline constexpr uint32_t kNewerRuntimeMinor = 9;
	/** @brief Name of the runtime file, resolved inside Streamline's plugin directory. */
	inline constexpr const char* kRuntimeFileName = "nvngx_dlssnr.dll";
	/** @brief Leading digest characters echoed back when a runtime build is refused. */
	inline constexpr size_t kRuntimeDigestPrefix = 16;

	/**
	 * @brief Marks process teardown. Declare it as the LAST member of the object that owns the
	 *        runtime: members are destroyed in reverse order, so it flips before any NGX teardown.
	 */
	struct TerminationSentinel
	{
		~TerminationSentinel() { processTerminating.store(true, std::memory_order_relaxed); }
	};

	/** @brief Reason a runtime version cannot be used, or empty when it is an accepted 310.8.x or 310.9.x. */
	template <class V>
	std::string UnsupportedRuntimeReason(const std::optional<V>& version, std::string_view directory)
	{
		if (!version)
			return std::format("nvngx_dlssnr.dll in {} has no version information", directory);
		if (version->major() != kRequiredRuntimeMajor || (version->minor() != kRequiredRuntimeMinor && version->minor() != kNewerRuntimeMinor))
			return std::format("unsupported runtime version {} (needs {}.{} or {}.{})", version->string("."), kRequiredRuntimeMajor, kRequiredRuntimeMinor, kRequiredRuntimeMajor, kNewerRuntimeMinor);
		return {};
	}

	/** @brief `DLSSNR.Hint.Render.Preset` value for each Tuning::modelPreset: 1 the original network, 2 the newest. */
	inline constexpr std::array<uint32_t, Tuning::kMaxModelPreset + 1> kRuntimeModelPreset{ 1u, 2u };

	// SHA-256 of the nvngx_dlssnr.dll builds whose channel order was verified in game. A build
	// outside this list is refused, not rendered on trust.
	inline constexpr std::array<std::string_view, 4> kValidatedRuntimeSha256{
		"8270B350CD82DE5CE89806872CDD6B6A9249B80836B91BBEB3573470744CC206",
		"E16BCF15E16E13F527491CDF7845B2FE6521A738D8F7C9C721866A8496E1FC8E",
		"2BC19BC09A7B89DD44F73E2AC0108FCC586E2154BDD0830F242F4F040E28789F",
		"CDFA6C1EC784867182164C7836F324F087B5C9F374D0C9FE46F54999FEABF3ED",
	};

	/** @brief True when a SHA-256 hex digest names a validated build; hex case is ignored. */
	inline bool IsValidatedRuntimeHash(std::string_view digest)
	{
		for (const auto validated : kValidatedRuntimeSha256) {
			if (Util::IEquals(validated, digest))
				return true;
		}
		return false;
	}

	/** @brief Whether the runtime on disk can be loaded, and why not when it cannot. */
	struct RuntimeAvailability
	{
		enum class State : uint8_t
		{
			kReady,               ///< The validated 310.8.x runtime is on disk.
			kMissing,             ///< No runtime file in the plugin directory.
			kUnsupportedVersion,  ///< Present, but not a 310.8.x build.
			kUnvalidatedBuild     ///< Present and 310.8.x, but not one of the pinned SHA-256 builds.
		};

		State state = State::kMissing;
		/** @brief File version, empty when the file is missing or carries no version information. */
		std::string version;
		/** @brief Plain-language reason it cannot be used; empty when it is ready. */
		std::string reason;
		/** @brief True for a 310.9 or newer accepted build, which ships the networks Tuning::modelPreset selects between. */
		bool modelPresets = false;

		/** @brief True when the runtime is the validated build the pass accepts. */
		[[nodiscard]] bool Ready() const { return state == State::kReady; }

		/**
		 * @brief True when the pass may load this runtime: the validated build, in developer mode
		 *        one it would refuse, or with allowUnverified a 310.8.x build outside the pinned digests.
		 *        A missing file can never load, and the pinned digests guard the output's channel
		 *        order, so a forced build is loaded unverified rather than validated.
		 */
		[[nodiscard]] bool AllowsLoad(bool developerMode, bool allowUnverified = false) const
		{
			return Ready() || (developerMode && state != State::kMissing) || (allowUnverified && state == State::kUnvalidatedBuild);
		}
	};

	/**
	 * @brief Verdict for the runtime from facts already read off the file.
	 *        Runtime::Initialize refuses exactly these, so the panel's verdict and the load agree;
	 *        a divergence would offer an Enable that fails on the next world frame.
	 * @param present True when the runtime file exists.
	 * @param version File version, or nullopt when it carries none.
	 * @param digest SHA-256 of the file, empty when it could not be computed.
	 * @param directory Directory the file was read from, named in the reasons.
	 */
	template <class V>
	RuntimeAvailability ClassifyRuntime(bool present, const std::optional<V>& version, std::string_view digest, std::string_view directory)
	{
		if (!present)
			return { RuntimeAvailability::State::kMissing, {}, std::format("{} not found in {}", kRuntimeFileName, directory) };
		const auto rejected = UnsupportedRuntimeReason(version, directory);
		if (!rejected.empty())
			return { RuntimeAvailability::State::kUnsupportedVersion, version ? version->string(".") : std::string{}, rejected };
		const bool modelPresets = version->minor() >= kNewerRuntimeMinor;
		if (!IsValidatedRuntimeHash(digest)) {
			return { RuntimeAvailability::State::kUnvalidatedBuild, version->string("."),
				std::format("unsupported runtime build (SHA-256 {}...); Neural Rendering is validated with specific {}.{} builds",
					digest.empty() ? std::string_view{ "unavailable" } : digest.substr(0, kRuntimeDigestPrefix),
					kRequiredRuntimeMajor, kRequiredRuntimeMinor),
				modelPresets };
		}
		return { RuntimeAvailability::State::kReady, version->string("."), {}, modelPresets };
	}

	/** @brief Directory holding a runtime variant: the plugin directory itself for the default, else its subfolder. */
	inline std::filesystem::path RuntimeVariantDirectory(const std::filesystem::path& directory, std::string_view variant)
	{
		return IsValidRuntimeVariant(variant) ? directory / std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(variant.data()), variant.size())) : directory;
	}

	/** @brief Name of a runtime subfolder as the UTF-8 string settings and devbench carry. */
	inline std::string RuntimeVariantName(const std::filesystem::path& folder)
	{
		const auto utf8 = folder.filename().u8string();
		return { reinterpret_cast<const char*>(utf8.data()), utf8.size() };
	}

	/** @brief Names of the subfolders of a plugin directory that hold their own runtime file, sorted. */
	std::vector<std::string> DiscoverRuntimeVariants(const std::filesystem::path& directory);

	/**
	 * @brief Verdict for the runtime in a plugin directory.
	 *        SHA-256 of the 165 MB runtime costs about a fifth of a second, so an unchanged file
	 *        answers from the last verdict instead of hashing again on every settings frame.
	 */
	RuntimeAvailability InspectRuntime(const std::filesystem::path& directory);

	/** @brief True when an image path sits under <systemDirectory>\DriverStore\, i.e. NVIDIA's own core. */
	inline bool IsUnderDriverStore(std::wstring_view image, std::wstring_view systemDirectory)
	{
		const std::wstring prefix = std::wstring(systemDirectory) + L"\\DriverStore\\";
		if (image.size() < prefix.size())
			return false;
		return CompareStringOrdinal(image.data(), static_cast<int>(prefix.size()),
				   prefix.c_str(), static_cast<int>(prefix.size()), TRUE) == CSTR_EQUAL;
	}

	/** @brief True when an image sits directly in <systemDirectory>, with no subfolder: Wine's own NGX core. */
	inline bool IsDirectlyInSystemDirectory(std::wstring_view image, std::wstring_view systemDirectory)
	{
		const std::wstring prefix = std::wstring(systemDirectory) + L"\\";
		if (image.size() <= prefix.size())
			return false;
		if (CompareStringOrdinal(image.data(), static_cast<int>(prefix.size()),
				prefix.c_str(), static_cast<int>(prefix.size()), TRUE) != CSTR_EQUAL)
			return false;
		return image.find(L'\\', prefix.size()) == std::wstring_view::npos;
	}

	/** @brief Per-eye render width; the NR pass and Upscale() must derive it identically. */
	inline uint32_t EyeRenderWidth(uint32_t renderWidth, uint32_t eyes)
	{
		return eyes ? renderWidth / eyes : renderWidth;
	}

	/**
	 * @brief Feature 18 instances the runtime holds: one per eye, one for both eyes evaluated as a single
	 *        side-by-side image, and one per eye at full size that a verify capture compares against.
	 */
	constexpr uint32_t kFeatureSlots = 5, kSbsSlot = 2, kVerifySlot = 3;

	/** @brief True when a colour target can host NR's proxy for this per-eye render size. */
	inline bool IsSupportedOutput(const D3D11_TEXTURE2D_DESC& desc, uint32_t width, uint32_t height, uint32_t eyes)
	{
		const bool formatSupported = desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT || desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM ||
		                             desc.Format == DXGI_FORMAT_R10G10B10A2_UNORM || desc.Format == DXGI_FORMAT_R11G11B10_FLOAT;
		return width && height && desc.Width >= width * eyes && desc.Height >= height &&
		       desc.ArraySize == 1 && desc.SampleDesc.Count == 1 && formatSupported;
	}

	/** @brief Active texel region of a guide resource supplied to Feature 18. */
	struct GuideRegion
	{
		uint32_t baseX = 0, baseY = 0, width = 0, height = 0;
	};

	/** @brief Maps a pixel crop from the shared region helper onto the runtime bridge's guide rect. */
	inline GuideRegion ToGuideRegion(const Util::Subrect::PixelRegion& a_region)
	{
		return { a_region.x, a_region.y, a_region.w, a_region.h };
	}

	/**
	 * @brief Independent guide regions and motion conversion to NR input pixels.
	 *        Depth, motion and colorOutput must name the same region: cropping the colour alone would
	 *        leave NGX scaling full-size guides into it.
	 */
	struct GuideParameters
	{
		GuideRegion depth, motion;
		/** @brief Color and Output crop, which always match; zero-sized means the whole frame. */
		GuideRegion colorOutput;
		float motionScaleX = 1.0f, motionScaleY = 1.0f;
		/** @brief The depth guide is reverse-Z (1 is near), which Feature 18 must be told because it does not detect it. */
		bool depthInverted = false;
	};

	struct FrameParameters
	{
		float jitterX = 0, jitterY = 0, frameTimeMs = 0;
		DirectX::SimpleMath::Matrix worldToView, viewToClip;
		bool feedCameraData = false;
		bool reset = true;
		bool created = false;
		uint32_t result = 0;
	};

	/** @brief Graded protection Feature 18 binds alongside its shipped inputs; a null alpha is the shipped path. */
	struct ProtectionResources
	{
		ID3D12Resource* alpha = nullptr;       ///< DLSSNR.UIAlpha: per-pixel protection, 0 applies NR, 1 bypasses it.
		ID3D12Resource* backbuffer = nullptr;  ///< DLSSNR.Backbuffer: the pixels a protected region restores.
	};

	/** @brief What the NR runtime reports about itself through its NGX parameter block. */
	struct RuntimeCapability
	{
		bool queried = false;                       ///< True once a creation has read the block.
		bool reportsAvailability = false;           ///< True when the block carries DLSSNR.Available.
		bool available = false;                     ///< DLSSNR.Available; meaningful only when reportsAvailability.
		bool reportsDriver = false;                 ///< True when the block carries DLSSNR.NeedsUpdatedDriver.
		bool needsUpdatedDriver = false;            ///< DLSSNR.NeedsUpdatedDriver; meaningful only when reportsDriver.
		std::optional<uint32_t> minDriverMajor;     ///< DLSSNR.MinDriverVersionMajor; empty when not reported.
		std::optional<uint32_t> minDriverMinor;     ///< DLSSNR.MinDriverVersionMinor; empty when not reported.
		bool hasMemory = false;                     ///< True when the stats callback reported the model allocation.
		uint64_t memoryBytes = 0;                   ///< Aggregate model allocation the runtime reports.
		std::optional<uint32_t> optimizationLevel;  ///< Optimization level of the runtime's snippet; empty when not reported.
		std::optional<bool> developmentBranch;      ///< True for a development snippet branch; empty when not reported.
	};

	/** @brief Owns the cached NGX ABI and one persistent Feature 18 handle per eye. */
	class Runtime
	{
	public:
		Runtime();
		~Runtime();
		Runtime(const Runtime&) = delete;
		Runtime& operator=(const Runtime&) = delete;
		/**
		 * @brief Loads the NR runtime and resolves its function table once.
		 * @param developerMode True to load a build the pass would otherwise refuse, which leaves the
		 *        runtime's output unverified; see RuntimeAvailability::AllowsLoad.
		 * @param allowUnverified True to load a 310.8.x build outside the pinned digests.
		 */
		void Initialize(ID3D12Device* device, const std::filesystem::path& directory, bool developerMode, bool allowUnverified);
		/** @brief Releases temporal instances after the caller has retired GPU work. */
		void ResetFeatures();

		/** @brief Drops one instance, so its next evaluate creates it again at the size that evaluate names. */
		void ResetFeature(uint32_t slot);
		/** @brief Version of the accepted nvngx_dlssnr.dll; empty until Initialize succeeds. */
		[[nodiscard]] std::string Version() const;
		/** @brief The runtime's self-reported capability and memory, as of the last creation. */
		[[nodiscard]] RuntimeCapability Capability() const;
		/**
		 * @brief Creates or evaluates a full-resolution display-referred proxy for one OS eye.
		 * @param protection Optional graded protection resources; a null alpha clears DLSSNR.UIAlpha
		 *        and DLSSNR.Backbuffer. A bound alpha writes its four UIAlphaSubrect and four
		 *        BackbufferSubrect keys equal to the output subrect.
		 */
		bool Evaluate(ID3D12GraphicsCommandList* commands, uint32_t eye,
			ID3D12Resource* color, ID3D12Resource* depth, ID3D12Resource* motion, ID3D12Resource* output,
			const ProtectionResources& protection, uint32_t width, uint32_t height, const GuideParameters& guides,
			FrameParameters& frame, const Tuning& tuning);

	private:
		struct Impl;
		std::unique_ptr<Impl> impl;
	};
}
