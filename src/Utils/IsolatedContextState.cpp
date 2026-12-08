#include "IsolatedContextState.h"

#include "Features/RenderDoc.h"
#include "Utils/D3D.h"

namespace Util
{
	bool IsolatedContextState::Initialize(ID3D11Device1* a_device, ID3D11DeviceContext1* a_context, const char* a_name)
	{
		Reset();
		if (!a_device || !a_context)
			return false;
		context.copy_from(a_context);
		if (RenderDoc::IsLoaded()) {
			logger::info("{}: RenderDoc cannot swap context states; saving bindings instead", a_name);
			return false;
		}
		const auto level = a_device->GetFeatureLevel();
		if (const HRESULT result = a_device->CreateDeviceContextState(0, &level, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), nullptr, state.put()); FAILED(result)) {
			logger::warn("{}: CreateDeviceContextState failed ({:#x}); saving bindings instead", a_name, static_cast<uint32_t>(result));
			state = nullptr;
			return false;
		}
		SetResourceName(state.get(), "%s", a_name);
		return true;
	}

	void IsolatedContextState::Reset() noexcept
	{
		state = nullptr;
		context = nullptr;
	}

	ScopedContextStateSwap::ScopedContextStateSwap(const IsolatedContextState& a_state)
	{
		if (!a_state.Available())
			return;
		context = a_state.Context();
		context->SwapDeviceContextState(a_state.State(), previous.put());
		context->ClearState();
	}

	ScopedContextStateSwap::~ScopedContextStateSwap()
	{
		if (!context)
			return;
		context->ClearState();
		context->SwapDeviceContextState(previous.get(), nullptr);
	}
}
