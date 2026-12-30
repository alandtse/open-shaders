#include "VideoMemoryTracker.h"

#include "Utils/VideoMemorySize.h"

#include <array>
#include <atomic>
#include <filesystem>
#include <format>
#include <memory>

namespace Util::VideoMemoryTracker
{
	namespace
	{
		constexpr uint64_t kMinTrackedBytes = 16 * 1024;  // Smaller resources number in the thousands and add little
		constexpr ULONG kStackFrames = 12;
		constexpr ULONG kHookFrames = 2;  // Track() and the hook that called it

		/// Layers between D3D and the code that asked for the resource.
		constexpr std::array<std::string_view, 4> kPassThroughModules = { "d3d11", "dxgi", "sl.interposer", "KERNELBASE" };

		/// Streamline allocates DLSS memory itself; only our Upscaling feature loads it.
		constexpr std::string_view kStreamlineModule = "sl.common";
		constexpr std::string_view kStreamlineOwner = "Upscaling";

		std::shared_ptr<VideoMemoryLedger> ownedLedger;
		std::atomic<VideoMemoryLedger*> activeLedger = nullptr;
		std::atomic<uint64_t> nextId = 1;

		struct __declspec(uuid("3a5d7c1e-52b4-4f0a-8c61-1d9e27b840f3")) ITrackingTag : ::IUnknown
		{
			virtual uint64_t Id() const = 0;
		};

		/// Rides on a resource as D3D private data, so D3D destroys it together with the resource.
		struct TrackingTag : winrt::implements<TrackingTag, ITrackingTag>
		{
			TrackingTag(std::shared_ptr<VideoMemoryLedger> a_ledger, uint64_t a_id) :
				ledger(std::move(a_ledger)), id(a_id) {}
			~TrackingTag() { ledger->Remove(id); }
			uint64_t Id() const override { return id; }

			std::shared_ptr<VideoMemoryLedger> ledger;
			uint64_t id;
		};

		struct Module
		{
			const std::byte* base = nullptr;
			std::string name;
			bool passThrough = false;
		};

		Module FindModule(const void* a_address)
		{
			void* base = nullptr;
			if (!RtlPcToFileHeader(const_cast<void*>(a_address), &base))
				return {};

			static std::mutex mutex;
			static std::unordered_map<void*, Module> modules;
			const std::scoped_lock lock(mutex);
			const auto [it, inserted] = modules.try_emplace(base);
			if (inserted) {
				wchar_t path[MAX_PATH]{};
				GetModuleFileNameW(static_cast<HMODULE>(base), path, MAX_PATH);
				it->second.base = static_cast<const std::byte*>(base);
				it->second.name = winrt::to_string(std::filesystem::path(path).stem().native());
				it->second.passThrough = std::ranges::any_of(kPassThroughModules, [&](std::string_view a_name) {
					return _stricmp(a_name.data(), it->second.name.c_str()) == 0;
				});
			}
			return it->second;
		}

		// noinline: kHookFrames counts this function's own stack frame.
		__declspec(noinline) void Track(ID3D11DeviceChild* a_resource, D3D11_RESOURCE_DIMENSION a_dimension, D3D11_USAGE a_usage, UINT a_bindFlags, uint64_t a_bytes)
		{
			auto* ledger = GetLedger();
			if (!ledger || a_usage == D3D11_USAGE_STAGING || a_bytes < kMinTrackedBytes)
				return;

			static const void* const gameBase = GetModuleHandleW(nullptr);
			static const void* const pluginBase = FindModule(reinterpret_cast<const void*>(&Install)).base;

			std::array<void*, kStackFrames> frames{};
			const auto frameCount = RtlCaptureStackBackTrace(kHookFrames, kStackFrames, frames.data(), nullptr);
			VideoMemoryAllocation allocation{ .owner = "Unknown", .bytes = a_bytes };
			for (USHORT i = 0; i < frameCount; ++i) {
				const auto module = FindModule(frames[i]);
				if (!module.base || module.passThrough)
					continue;
				allocation.origin = std::format("{}+0x{:X}", module.name, static_cast<const std::byte*>(frames[i]) - module.base);
				allocation.owner.clear();
				if (module.base == gameBase)
					allocation.group = GameGroup(a_dimension, a_bindFlags);
				else if (module.base == pluginBase)
					allocation.group = VideoMemoryGroup::OpenShaders;
				else if (_stricmp(kStreamlineModule.data(), module.name.c_str()) == 0) {
					allocation.group = VideoMemoryGroup::OpenShaders;
					allocation.owner = kStreamlineOwner;
				} else
					allocation.owner = module.name;
				break;
			}

			const auto id = nextId++;
			ledger->Add(id, std::move(allocation));
			// If D3D refuses the tag, releasing it here removes the entry again.
			const auto tag = winrt::make<TrackingTag>(ownedLedger, id);
			a_resource->SetPrivateDataInterface(__uuidof(ITrackingTag), tag.get());
		}

		struct ID3D11Device_CreateBuffer
		{
			static HRESULT STDMETHODCALLTYPE thunk(ID3D11Device* This, const D3D11_BUFFER_DESC* pDesc, const D3D11_SUBRESOURCE_DATA* pInitialData, ID3D11Buffer** ppBuffer)
			{
				const HRESULT hr = func(This, pDesc, pInitialData, ppBuffer);
				if (hr == S_OK && ppBuffer && *ppBuffer)
					Track(*ppBuffer, D3D11_RESOURCE_DIMENSION_BUFFER, pDesc->Usage, pDesc->BindFlags, pDesc->ByteWidth);
				return hr;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct ID3D11Device_CreateTexture2D
		{
			static HRESULT STDMETHODCALLTYPE thunk(ID3D11Device* This, const D3D11_TEXTURE2D_DESC* pDesc, const D3D11_SUBRESOURCE_DATA* pInitialData, ID3D11Texture2D** ppTexture2D)
			{
				const HRESULT hr = func(This, pDesc, pInitialData, ppTexture2D);
				if (hr == S_OK && ppTexture2D && *ppTexture2D) {
					D3D11_TEXTURE2D_DESC desc{};
					(*ppTexture2D)->GetDesc(&desc);
					const auto bytes = TextureBytes(desc.Format, desc.Width, desc.Height, 1, desc.MipLevels) * desc.ArraySize * desc.SampleDesc.Count;
					Track(*ppTexture2D, D3D11_RESOURCE_DIMENSION_TEXTURE2D, desc.Usage, desc.BindFlags, bytes);
				}
				return hr;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct ID3D11Device_CreateTexture3D
		{
			static HRESULT STDMETHODCALLTYPE thunk(ID3D11Device* This, const D3D11_TEXTURE3D_DESC* pDesc, const D3D11_SUBRESOURCE_DATA* pInitialData, ID3D11Texture3D** ppTexture3D)
			{
				const HRESULT hr = func(This, pDesc, pInitialData, ppTexture3D);
				if (hr == S_OK && ppTexture3D && *ppTexture3D) {
					D3D11_TEXTURE3D_DESC desc{};
					(*ppTexture3D)->GetDesc(&desc);
					Track(*ppTexture3D, D3D11_RESOURCE_DIMENSION_TEXTURE3D, desc.Usage, desc.BindFlags,
						TextureBytes(desc.Format, desc.Width, desc.Height, desc.Depth, desc.MipLevels));
				}
				return hr;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void Install(ID3D11Device* a_device)
	{
		if (!a_device || ownedLedger)
			return;
		ownedLedger = std::make_shared<VideoMemoryLedger>();
		// Published before the hooks: another thread can create a resource as soon as one is attached.
		activeLedger.store(ownedLedger.get(), std::memory_order_release);
		stl::detour_vfunc<3, ID3D11Device_CreateBuffer>(a_device);
		stl::detour_vfunc<5, ID3D11Device_CreateTexture2D>(a_device);
		stl::detour_vfunc<6, ID3D11Device_CreateTexture3D>(a_device);
		logger::info("Tracking video memory by owner");
	}

	VideoMemoryLedger* GetLedger()
	{
		return activeLedger.load(std::memory_order_acquire);
	}

	void OnResourceNamed(ID3D11DeviceChild* a_resource, std::string_view a_name)
	{
		auto* ledger = GetLedger();
		if (!ledger)
			return;
		winrt::com_ptr<::IUnknown> tag;
		UINT size = sizeof(::IUnknown*);
		if (SUCCEEDED(a_resource->GetPrivateData(__uuidof(ITrackingTag), &size, tag.put())) && tag)
			ledger->Rename(static_cast<ITrackingTag*>(tag.get())->Id(), a_name);
	}
}
