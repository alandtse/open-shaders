#include "Runtime.h"

#include "Utils/FileDigest.h"
#include "Utils/FileSystem.h"
#include "Utils/SehGuard.h"
#include "Utils/WinApi.h"

#include <detours/detours.h>
#include <nvsdk_ngx.h>
#include <nvsdk_ngx_defs_dlssd.h>

#include <algorithm>
#include <map>
#include <mutex>

namespace NR
{
	namespace
	{
		using Init = NVSDK_NGX_Result(NVSDK_CONV*)(unsigned long long, const wchar_t*, ID3D12Device*, NVSDK_NGX_Version, const NVSDK_NGX_Parameter*);
		using Shutdown = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12Device*);
		using Allocate = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter**);
		using Destroy = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter*);
		using Populate = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter*);
		using Create = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
		using Evaluate = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, PFN_NVSDK_NGX_ProgressCallback);
		using Release = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Handle*);
		using Identity = unsigned int(NVSDK_CONV*)();

		struct ModuleDeleter
		{
			void operator()(HMODULE module) const { FreeLibrary(module); }
		};
		using Module = std::unique_ptr<std::remove_pointer_t<HMODULE>, ModuleDeleter>;

		/** @brief Applies the runtime gates to the file on disk; the load path refuses whatever this rejects. */
		RuntimeAvailability InspectRuntimeFile(const std::filesystem::path& directory)
		{
			const auto path = directory / kRuntimeFileName;
			std::error_code error;
			const auto displayDirectory = Util::PathHelpers::ToUtf8(directory);
			if (!std::filesystem::is_regular_file(path, error))
				return ClassifyRuntime(false, std::optional<REL::Version>{}, {}, displayDirectory);
			const auto digest = Util::FileDigest::Sha256FileHex(path);
			return ClassifyRuntime(true, Util::GetDllVersion(path.wstring()), digest ? std::string_view(*digest) : std::string_view{}, displayDirectory);
		}

		template <class T>
		T Resolve(HMODULE module, const char* name)
		{
			auto function = GetProcAddress(module, name);
			if (!function)
				throw std::runtime_error(std::format("{}nvngx_dlssnr.dll is missing the export {}", kInitializationPrefix, name));
			return reinterpret_cast<T>(function);
		}

		void Check(NVSDK_NGX_Result result, const char* operation, const char* prefix = "")
		{
			if (NVSDK_NGX_FAILED(result))
				throw std::runtime_error(std::format("{}{} failed: NGX 0x{:08X}", prefix, operation, static_cast<uint32_t>(result)));
		}

		// SEH guard: /EHsc catch blocks never see a fault inside the DLL, so this is the only
		// thing between it and the game's crash handler. call may only touch existing objects,
		// since a fault skips destructors in its frame.
		template <class T, class F>
		T GuardNgxCall(T sentinel, F&& call, const char* prefix = "")
		{
			T value = sentinel;
			DWORD fault = 0;
			if (!Util::SehGuarded([&] { value = call(); }, &fault))
				throw std::runtime_error(std::format("{}an NGX call faulted (exception 0x{:08X})", prefix, fault));
			return value;
		}

		using GetStats = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter*);

		/** @brief Reads the runtime's capability keys and, when it registers one, its stats callback. */
		RuntimeCapability ReadCapability(NVSDK_NGX_Parameter* parameters)
		{
			RuntimeCapability capability;
			capability.queried = true;
			int flag = 0;
			unsigned int value = 0;
			capability.reportsAvailability = parameters->Get("DLSSNR.Available", &flag) == NVSDK_NGX_Result_Success;
			capability.available = capability.reportsAvailability && flag != 0;
			capability.reportsDriver = parameters->Get("DLSSNR.NeedsUpdatedDriver", &flag) == NVSDK_NGX_Result_Success;
			capability.needsUpdatedDriver = capability.reportsDriver && flag != 0;
			if (parameters->Get("DLSSNR.MinDriverVersionMajor", &value) == NVSDK_NGX_Result_Success)
				capability.minDriverMajor = value;
			if (parameters->Get("DLSSNR.MinDriverVersionMinor", &value) == NVSDK_NGX_Result_Success)
				capability.minDriverMinor = value;
			void* callback = nullptr;
			if (parameters->Get("DLSSNRGetStatsCallback", &callback) != NVSDK_NGX_Result_Success || !callback)
				return capability;
			const auto stats = reinterpret_cast<GetStats>(callback);
			if (NVSDK_NGX_FAILED(GuardNgxCall(NVSDK_NGX_Result_Fail, [&] { return stats(parameters); })))
				return capability;
			unsigned long long bytes = 0;
			if (parameters->Get(NVSDK_NGX_Parameter_SizeInBytes, &bytes) == NVSDK_NGX_Result_Success) {
				capability.hasMemory = true;
				capability.memoryBytes = bytes;
			}
			if (parameters->Get(NVSDK_NGX_EParameter_OptLevel, &value) == NVSDK_NGX_Result_Success)
				capability.optimizationLevel = value;
			if (parameters->Get(NVSDK_NGX_EParameter_IsDevSnippetBranch, &value) == NVSDK_NGX_Result_Success)
				capability.developmentBranch = value != 0;
			return capability;
		}

		/** @brief Buffer for GetModuleFileNameW: an extended-length image path can run past MAX_PATH. */
		constexpr DWORD kModuleImageChars = MAX_PATH * 4;

		/** @brief Applies a (image, systemDirectory) path predicate to a loaded module's image path. */
		bool ModuleImageMatches(HMODULE module, bool (*predicate)(std::wstring_view, std::wstring_view))
		{
			wchar_t image[kModuleImageChars]{};
			if (!GetModuleFileNameW(module, image, kModuleImageChars))
				return false;
			wchar_t systemDirectory[MAX_PATH]{};
			if (!GetSystemDirectoryW(systemDirectory, MAX_PATH))
				return false;
			return predicate(image, systemDirectory);
		}

		/** @brief True under Wine/Proton, which has no DriverStore and ships its NGX core in the prefix System32. */
		bool IsRunningUnderWine()
		{
			const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
			return ntdll && GetProcAddress(ntdll, "wine_get_version");
		}

		/** @brief True when a module is NVIDIA's NGX core: in the DriverStore, or in System32 under Wine. */
		bool IsTrustedCoreModule(HMODULE module)
		{
			if (ModuleImageMatches(module, IsUnderDriverStore))
				return true;
			return IsRunningUnderWine() && ModuleImageMatches(module, IsDirectlyInSystemDirectory);
		}

		struct CoreApi
		{
			Module module;
			Allocate allocate = nullptr;
			Destroy destroy = nullptr;
		};

		/**
		 * @brief Binds the NGX parameter API by name, never by scanning loaded modules.
		 *        A module that only looks like nvngx.dll (a third-party proxy) must not be bound:
		 *        its parameter block is a different ABI, and the resulting handle would be garbage.
		 */
		CoreApi BindCore()
		{
			for (const auto* name : { L"_nvngx.dll", L"nvngx.dll" }) {
				HMODULE module = GetModuleHandleW(name);
				if (!module || !IsTrustedCoreModule(module))
					continue;
				auto allocate = GetProcAddress(module, "NVSDK_NGX_D3D12_AllocateParameters");
				auto destroy = GetProcAddress(module, "NVSDK_NGX_D3D12_DestroyParameters");
				if (!allocate || !destroy)
					continue;
				CoreApi api;
				HMODULE retained = nullptr;
				if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(allocate), &retained))
					continue;
				api.module.reset(retained);
				api.allocate = reinterpret_cast<Allocate>(allocate);
				api.destroy = reinterpret_cast<Destroy>(destroy);
				return api;
			}
			return {};
		}

		/** @brief Writes Feature 18 parameters through the public NGX parameter overloads. */
		class ParameterWriter
		{
		public:
			explicit ParameterWriter(NVSDK_NGX_Parameter* parameters) :
				parameters(parameters) {}

			void SetUInt(const char* name, unsigned int value) const { parameters->Set(name, value); }
			void SetFloat(const char* name, float value) const { parameters->Set(name, value); }
			void SetResource(const char* name, ID3D12Resource* resource) const { parameters->Set(name, resource); }

		private:
			NVSDK_NGX_Parameter* parameters;
		};

		/** @brief Writes the appearance parameters Feature 18 needs at creation and evaluation. */
		void WriteTuning(ParameterWriter& writer, const Tuning& tuning, const ProtectionResources& protection)
		{
			writer.SetUInt("DLSSNR.Style", tuning.style);
			writer.SetFloat("DLSSNR.Intensity", tuning.intensity);
			writer.SetFloat("DLSSNR.LocalToneStrength", tuning.localToneStrength);
			writer.SetFloat("DLSSNR.LocalStructureStrength", tuning.localStructureStrength);
			writer.SetFloat("DLSSNR.SkinStructureStrength", tuning.skinStructureStrength);
			// UIAlpha is the graded lane; ControlMask stays on the shipped null path so the two are
			// never bound together, which can collapse the network contribution.
			writer.SetResource("DLSSNR.ControlMask", nullptr);
			// The parameter block outlives an evaluate, so a skipped write would leave the last mask bound.
			writer.SetResource("DLSSNR.UIAlpha", protection.alpha);
			writer.SetResource("DLSSNR.Backbuffer", protection.alpha ? protection.backbuffer : nullptr);
			writer.SetUInt("DLSSNR.UseAutoMask", tuning.useAutoMask ? 1u : 0u);
		}

		// The NR import checks this synthetic caller identity during scoped NGX calls.
		class RuntimePath
		{
		public:
			void Install(HMODULE runtime, const std::filesystem::path& callerIdentity)
			{
				spoofedCallerPath = callerIdentity.wstring();
				caller = DetourGetContainingModule(reinterpret_cast<void*>(&Proxy));
				DetourEnumerateImportsEx(runtime, this, nullptr, [](void* data, DWORD, const char* name, void** function) -> BOOL {
					if (name && std::strcmp(name, "GetModuleFileNameW") == 0)
						static_cast<RuntimePath*>(data)->slot = function;
					return TRUE;
				});
				if (!caller || !slot)
					throw std::runtime_error("NR caller-path import unavailable");
				original = reinterpret_cast<decltype(original)>(*slot);
				DWORD protection;
				if (!VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &protection))
					winrt::throw_last_error();
				InterlockedExchangePointer(slot, reinterpret_cast<void*>(&Proxy));
				DWORD ignored;
				VirtualProtect(slot, sizeof(*slot), protection, &ignored);
				installed = true;
			}
			~RuntimePath()
			{
				if (!installed)
					return;
				DWORD protection;
				if (VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &protection)) {
					InterlockedExchangePointer(slot, reinterpret_cast<void*>(original));
					DWORD ignored;
					VirtualProtect(slot, sizeof(*slot), protection, &ignored);
				}
			}
			struct Scope
			{
				explicit Scope(RuntimePath& path) :
					previous(active) { active = &path; }
				~Scope() { active = previous; }
				Scope(const Scope&) = delete;
				Scope& operator=(const Scope&) = delete;
				RuntimePath* previous;
			};

		private:
			static inline thread_local RuntimePath* active = nullptr;
			static inline decltype(&GetModuleFileNameW) original = &GetModuleFileNameW;
			HMODULE caller = nullptr;
			std::wstring spoofedCallerPath;
			void** slot = nullptr;
			bool installed = false;
			static DWORD WINAPI Proxy(HMODULE module, LPWSTR filename, DWORD size)
			{
				if (!active || module != active->caller || !filename || !size)
					return original(module, filename, size);
				const auto length = static_cast<DWORD>(active->spoofedCallerPath.size());
				const auto count = std::min(length, size - 1);
				std::memcpy(filename, active->spoofedCallerPath.data(), count * sizeof(wchar_t));
				filename[count] = L'\0';
				if (count < length)
					SetLastError(ERROR_INSUFFICIENT_BUFFER);
				return count < length ? size : length;
			}
		};
	}

	struct Runtime::Impl
	{
		Module module, core;
		RuntimePath compatibility;
		winrt::com_ptr<ID3D12Device> device;
		Init initialize = nullptr;
		Shutdown shutdown = nullptr;
		Allocate allocate = nullptr;
		Destroy destroy = nullptr;
		Populate populate = nullptr;
		Create create = nullptr;
		NR::Evaluate evaluate = nullptr;
		Release release = nullptr;
		std::string version;
		bool modelPresets = false;
		mutable std::mutex capabilityMutex;
		RuntimeCapability capability;
		bool initialized = false;
		struct FeatureDeleter
		{
			Impl* owner = nullptr;
			void operator()(NVSDK_NGX_Handle* handle) const
			{
				RuntimePath::Scope scope(owner->compatibility);
				NVSDK_NGX_Result result = NVSDK_NGX_Result_Fail;
				try {
					result = GuardNgxCall(NVSDK_NGX_Result_Fail, [&] { return owner->release(handle); });
				} catch (const std::exception& error) {
					logger::error("[NeuralRendering] {}", error.what());
					return;
				}
				if (NVSDK_NGX_FAILED(result))
					logger::warn("[NeuralRendering] Feature release failed: 0x{:08X}", static_cast<uint32_t>(result));
			}
		};
		struct ParameterDeleter
		{
			Impl* owner = nullptr;
			void operator()(NVSDK_NGX_Parameter* parameters) const
			{
				try {
					GuardNgxCall(NVSDK_NGX_Result_Fail, [&] { return owner->destroy(parameters); });
				} catch (const std::exception& error) {
					logger::error("[NeuralRendering] {}", error.what());
				}
			}
		};
		struct Eye
		{
			std::unique_ptr<NVSDK_NGX_Parameter, ParameterDeleter> parameters{ nullptr, {} };
			std::unique_ptr<NVSDK_NGX_Handle, FeatureDeleter> feature{ nullptr, {} };
		};
		std::array<Eye, kFeatureSlots> eyes;

		~Impl()
		{
			if (processTerminating.load(std::memory_order_relaxed)) {
				// Static destruction: NGX may already be unloaded and logger is gone, so the
				// handles, blocks and modules are abandoned instead of released.
				for (auto& eye : eyes) {
					eye.feature.release();
					eye.parameters.release();
				}
				module.release();
				core.release();
				return;
			}
			for (auto& eye : eyes) {
				eye.feature.reset();
				eye.parameters.reset();
			}
			if (initialized) {
				RuntimePath::Scope scope(compatibility);
				try {
					GuardNgxCall(NVSDK_NGX_Result_Fail, [&] { return shutdown(device.get()); });
				} catch (const std::exception& error) {
					logger::error("[NeuralRendering] NGX shutdown failed: {}", error.what());
				}
			}
		}
	};

	Runtime::Runtime() :
		impl(std::make_unique<Impl>()) {}
	Runtime::~Runtime() = default;

	void Runtime::Initialize(ID3D12Device* device, const std::filesystem::path& directory, bool developerMode, bool allowUnverified)
	{
		if (impl->initialized)
			return;
		auto pending = std::make_unique<Impl>();
		auto& state = *pending;
		const auto path = directory / kRuntimeFileName;
		const auto availability = InspectRuntimeFile(directory);
		if (!availability.AllowsLoad(developerMode, allowUnverified))
			throw std::runtime_error(availability.reason);
		if (!availability.Ready())
			logger::warn("[NeuralRendering] Loaded an unverified runtime ({}): {}", developerMode ? "developer mode" : "unverified-build option", availability.reason);
		state.module.reset(LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS));
		if (!state.module)
			winrt::throw_last_error();
		state.initialize = Resolve<Init>(state.module.get(), "NVSDK_NGX_D3D12_Init_Ext");
		state.shutdown = Resolve<Shutdown>(state.module.get(), "NVSDK_NGX_D3D12_Shutdown1");
		state.create = Resolve<Create>(state.module.get(), "NVSDK_NGX_D3D12_CreateFeature");
		state.evaluate = Resolve<NR::Evaluate>(state.module.get(), "NVSDK_NGX_D3D12_EvaluateFeature");
		state.release = Resolve<Release>(state.module.get(), "NVSDK_NGX_D3D12_ReleaseFeature");
		state.populate = Resolve<Populate>(state.module.get(), "NVSDK_NGX_D3D12_PopulateParameters_Impl");
		const auto getApplicationId = Resolve<Identity>(state.module.get(), "NVSDK_NGX_GetApplicationId");
		const auto getApiVersion = Resolve<Identity>(state.module.get(), "NVSDK_NGX_GetAPIVersion");
		const auto appId = GuardNgxCall(0u, [&] { return getApplicationId(); }, kInitializationPrefix);
		const auto api = GuardNgxCall(0u, [&] { return getApiVersion(); }, kInitializationPrefix);
		// This is an NGX caller identity string only; nvngx.dll need not exist on disk.
		const auto spoofedCallerIdentity = directory / L"nvngx.dll";
		state.compatibility.Install(state.module.get(), spoofedCallerIdentity);
		const auto cache = std::filesystem::temp_directory_path() / L"OpenShaders-NGX";
		std::filesystem::create_directories(cache);
		state.device.copy_from(device);
		{
			RuntimePath::Scope scope(state.compatibility);
			const auto started = GuardNgxCall(NVSDK_NGX_Result_Fail, [&] { return state.initialize(appId, cache.c_str(), device, static_cast<NVSDK_NGX_Version>(api), nullptr); }, kInitializationPrefix);
			Check(started, "NR initialization", kInitializationPrefix);
			state.initialized = true;
		}
		auto core = BindCore();
		if (!core.module)
			throw std::runtime_error(std::format("{}no DriverStore nvngx.dll is loaded, so the NGX parameter API is unavailable", kInitializationPrefix));
		state.core = std::move(core.module);
		state.allocate = core.allocate;
		state.destroy = core.destroy;
		for (auto& eye : state.eyes) {
			NVSDK_NGX_Parameter* parameters = nullptr;
			const auto allocated = GuardNgxCall(NVSDK_NGX_Result_Fail, [&] { return state.allocate(&parameters); }, kInitializationPrefix);
			eye.parameters = { parameters, { &state } };
			eye.feature = { nullptr, { &state } };
			Check(allocated, "NR parameter allocation", kInitializationPrefix);
			if (!parameters)
				throw std::runtime_error(std::format("{}NGX returned null parameters", kInitializationPrefix));
		}
		// A forced build may carry no version resource, which would otherwise read as an empty runtime.
		state.version = availability.version.empty() ? std::string{ "unknown" } : availability.version;
		state.modelPresets = availability.modelPresets;
		logger::debug("[NeuralRendering] Feature 18 runtime initialized ({})", state.version);
		impl = std::move(pending);
	}

	RuntimeAvailability InspectRuntime(const std::filesystem::path& directory)
	{
		const auto path = directory / kRuntimeFileName;
		std::error_code error;
		const auto size = std::filesystem::file_size(path, error);
		// A runtime that is simply absent is rechecked every call: it costs one stat, and the
		// cache would otherwise hide the file that appears when the user installs it.
		if (error)
			return InspectRuntimeFile(directory);
		const auto written = std::filesystem::last_write_time(path, error);
		if (error)
			return InspectRuntimeFile(directory);

		struct Cached
		{
			std::uintmax_t size = 0;
			std::filesystem::file_time_type written;
			RuntimeAvailability availability;
		};
		static std::mutex mutex;
		static std::map<std::filesystem::path, Cached> cache;
		std::scoped_lock lock(mutex);
		auto& entry = cache[path];
		if (entry.size != size || entry.written != written) {
			entry = { size, written, InspectRuntimeFile(directory) };
		}
		return entry.availability;
	}

	std::vector<std::string> DiscoverRuntimeVariants(const std::filesystem::path& directory)
	{
		std::vector<std::string> names;
		for (const auto& child : Util::PathHelpers::SafeChildDirectories(directory)) {
			const auto name = RuntimeVariantName(child);
			if (IsValidRuntimeVariant(name) && Util::PathHelpers::SafeExists(child / kRuntimeFileName))
				names.push_back(name);
		}
		std::sort(names.begin(), names.end());
		return names;
	}

	void Runtime::ResetFeatures()
	{
		for (auto& eye : impl->eyes)
			eye.feature.reset();
	}

	void Runtime::ResetFeature(uint32_t slot)
	{
		impl->eyes.at(slot).feature.reset();
	}

	std::string Runtime::Version() const
	{
		return impl->version;
	}

	RuntimeCapability Runtime::Capability() const
	{
		std::scoped_lock lock(impl->capabilityMutex);
		return impl->capability;
	}

	bool Runtime::Evaluate(ID3D12GraphicsCommandList* commands, uint32_t eyeIndex,
		ID3D12Resource* color, ID3D12Resource* depth, ID3D12Resource* motion, ID3D12Resource* output,
		const ProtectionResources& protection, uint32_t width, uint32_t height, const GuideParameters& guides,
		FrameParameters& frame, const Tuning& tuning)
	{
		auto& state = *impl;
		auto& eye = state.eyes.at(eyeIndex);
		frame.created = false;
		frame.result = 0;
		const auto clampRegion = [](ID3D12Resource* resource, GuideRegion region) {
			if (!resource)
				throw std::runtime_error("Missing NR guide resource");
			const auto desc = resource->GetDesc();
			region.baseX = static_cast<uint32_t>(std::min<uint64_t>(region.baseX, desc.Width));
			region.baseY = std::min(region.baseY, desc.Height);
			region.width = static_cast<uint32_t>(std::min<uint64_t>(region.width, desc.Width - region.baseX));
			region.height = std::min(region.height, desc.Height - region.baseY);
			if (!region.width || !region.height)
				throw std::runtime_error("Empty NR guide subrect");
			return region;
		};
		const auto depthRegion = clampRegion(depth, guides.depth);
		const auto motionRegion = clampRegion(motion, guides.motion);
		// A zero-sized colorOutput evaluates the whole frame.
		const auto outputRegion = clampRegion(color, guides.colorOutput.width && guides.colorOutput.height ?
														 guides.colorOutput :
														 GuideRegion{ 0, 0, width, height });
		auto* parameters = eye.parameters.get();
		ParameterWriter writer(parameters);
		RuntimePath::Scope scope(state.compatibility);
		if (!eye.feature) {
			parameters->Reset();
			Check(GuardNgxCall(NVSDK_NGX_Result_Fail, [&] { return state.populate(parameters); }), "NR parameter population");
			writer.SetUInt("DLSSNR.Width", width);
			writer.SetUInt("DLSSNR.Height", height);
			writer.SetUInt("PerfQualityValue", static_cast<unsigned int>(NVSDK_NGX_PerfQuality_Value_Balanced));
			writer.SetUInt("CreationNodeMask", 1u);
			writer.SetUInt("VisibilityNodeMask", 1u);
			writer.SetFloat("DLSSNR.ScalingRatio", 1.0f);
			writer.SetUInt("DLSSNR.Hint.Render.Preset", state.modelPresets ? kRuntimeModelPreset[std::min(tuning.modelPreset, Tuning::kMaxModelPreset)] : 0u);
			WriteTuning(writer, tuning, protection);
			writer.SetUInt("DLSSNR.UICorrection", 1u);
			NVSDK_NGX_Handle* handle = nullptr;
			const auto result = GuardNgxCall(NVSDK_NGX_Result_Fail, [&] {
				return state.create(commands, NVSDK_NGX_Feature_Reserved18, parameters, &handle);
			});
			frame.result = static_cast<uint32_t>(result);
			eye.feature.reset(handle);
			if (NVSDK_NGX_FAILED(result) || !handle) {
				logger::error("[NeuralRendering] Eye {} HDR-proxy creation failed: 0x{:08X}", eyeIndex, static_cast<uint32_t>(result));
				if (result == NVSDK_NGX_Result_FAIL_OutOfDate) {
					auto capability = ReadCapability(parameters);
					capability.reportsDriver = capability.needsUpdatedDriver = true;
					capability.hasMemory = false;
					std::scoped_lock lock(state.capabilityMutex);
					state.capability = capability;
				}
				return false;
			}
			const auto capability = ReadCapability(parameters);
			{
				std::scoped_lock lock(state.capabilityMutex);
				state.capability = capability;
			}
			logger::debug("[NeuralRendering] Eye {} HDR-proxy Feature 18 created (populated parameters)", eyeIndex);
			frame.created = true;
			frame.reset = true;
		}
		writer.SetResource("DLSSNR.Color", color);
		writer.SetResource("DLSSNR.Depth", depth);
		writer.SetResource("DLSSNR.MVec", motion);
		writer.SetResource("DLSSNR.Output", output);
		for (auto key : { "DLSSNR.ColorSubrectBaseX", "DLSSNR.OutputSubrectBaseX" })
			writer.SetUInt(key, outputRegion.baseX);
		for (auto key : { "DLSSNR.ColorSubrectBaseY", "DLSSNR.OutputSubrectBaseY" })
			writer.SetUInt(key, outputRegion.baseY);
		for (auto key : { "DLSSNR.ColorSubrectWidth", "DLSSNR.OutputSubrectWidth" })
			writer.SetUInt(key, outputRegion.width);
		for (auto key : { "DLSSNR.ColorSubrectHeight", "DLSSNR.OutputSubrectHeight" })
			writer.SetUInt(key, outputRegion.height);
		// The runtime restores a protected pixel from DLSSNR.Backbuffer, so the alpha and backbuffer
		// subrects must both name the output subrect that alpha was built at, crop included.
		if (protection.alpha) {
			writer.SetUInt("DLSSNR.UIAlphaSubrectBaseX", outputRegion.baseX);
			writer.SetUInt("DLSSNR.UIAlphaSubrectBaseY", outputRegion.baseY);
			writer.SetUInt("DLSSNR.UIAlphaSubrectWidth", outputRegion.width);
			writer.SetUInt("DLSSNR.UIAlphaSubrectHeight", outputRegion.height);
			writer.SetUInt("DLSSNR.BackbufferSubrectBaseX", outputRegion.baseX);
			writer.SetUInt("DLSSNR.BackbufferSubrectBaseY", outputRegion.baseY);
			writer.SetUInt("DLSSNR.BackbufferSubrectWidth", outputRegion.width);
			writer.SetUInt("DLSSNR.BackbufferSubrectHeight", outputRegion.height);
		}
		writer.SetUInt("DLSSNR.DepthSubrectBaseX", depthRegion.baseX);
		writer.SetUInt("DLSSNR.DepthSubrectBaseY", depthRegion.baseY);
		writer.SetUInt("DLSSNR.DepthSubrectWidth", depthRegion.width);
		writer.SetUInt("DLSSNR.DepthSubrectHeight", depthRegion.height);
		writer.SetUInt("DLSSNR.MVecSubrectBaseX", motionRegion.baseX);
		writer.SetUInt("DLSSNR.MVecSubrectBaseY", motionRegion.baseY);
		writer.SetUInt("DLSSNR.MVecSubrectWidth", motionRegion.width);
		writer.SetUInt("DLSSNR.MVecSubrectHeight", motionRegion.height);
		writer.SetFloat("DLSSNR.MVecScaleX", guides.motionScaleX);
		writer.SetFloat("DLSSNR.MVecScaleY", guides.motionScaleY);
		writer.SetUInt("DLSSNR.DepthInverted", guides.depthInverted ? 1u : 0u);
		writer.SetUInt("DLSSNR.Enabled", 1u);
		writer.SetUInt("DLSSNR.Reset", frame.reset ? 1u : 0u);
		writer.SetFloat("DLSSNR.ScalingRatio", 1.0f);
		WriteTuning(writer, tuning, protection);
		if (frame.feedCameraData) {
			parameters->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, frame.jitterX);
			parameters->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, frame.jitterY);
			parameters->Set(NVSDK_NGX_Parameter_FrameTimeDeltaInMsec, frame.frameTimeMs);
			parameters->Set(NVSDK_NGX_Parameter_DLSS_WORLD_TO_VIEW_MATRIX, static_cast<void*>(&frame.worldToView));
			parameters->Set(NVSDK_NGX_Parameter_DLSS_VIEW_TO_CLIP_MATRIX, static_cast<void*>(&frame.viewToClip));
		}
		const auto result = GuardNgxCall(NVSDK_NGX_Result_Fail, [&] { return state.evaluate(commands, eye.feature.get(), parameters, nullptr); });
		frame.result = static_cast<uint32_t>(result);
		return !NVSDK_NGX_FAILED(result);
	}
}
