#pragma once

#include <d3d11_1.h>
#include <winrt/base.h>

namespace Util
{
	/**
	 * @brief A private D3D11.1 device context state that a pass swaps in, so it neither sees nor disturbs the game's bindings.
	 * @details Unavailable under RenderDoc, whose wrapped context cannot swap context states; callers then save and restore
	 * the bindings they use themselves.
	 */
	class IsolatedContextState
	{
	public:
		/**
		 * @brief Creates the state at the device's feature level.
		 * @param a_device The device; pass the interface already held rather than re-querying, which fails on a device a
		 * Streamline wrapper fronts.
		 * @param a_context The immediate context the state is swapped into.
		 * @param a_name RenderDoc name for the state object.
		 * @return True when isolation is available.
		 */
		bool Initialize(ID3D11Device1* a_device, ID3D11DeviceContext1* a_context, const char* a_name);

		/** @brief Releases the state and the context reference. */
		void Reset() noexcept;

		/** @brief Whether Initialize created a state that can be swapped in. */
		[[nodiscard]] bool Available() const noexcept { return state != nullptr; }

		/** @brief The immediate context the state swaps into, or null before Initialize. */
		[[nodiscard]] ID3D11DeviceContext1* Context() const noexcept { return context.get(); }

		/** @brief The private state, or null when isolation is unavailable. */
		[[nodiscard]] ID3DDeviceContextState* State() const noexcept { return state.get(); }

	private:
		winrt::com_ptr<ID3D11DeviceContext1> context;
		winrt::com_ptr<ID3DDeviceContextState> state;
	};

	/**
	 * @brief Swaps an IsolatedContextState in with cleared bindings for one scope, then clears it and swaps the caller's
	 * state back. Does nothing when the state is unavailable.
	 */
	class ScopedContextStateSwap
	{
	public:
		explicit ScopedContextStateSwap(const IsolatedContextState& a_state);
		~ScopedContextStateSwap();

		ScopedContextStateSwap(const ScopedContextStateSwap&) = delete;
		ScopedContextStateSwap& operator=(const ScopedContextStateSwap&) = delete;

		/** @brief Whether the isolated state is swapped in; false means the caller must protect its own bindings. */
		[[nodiscard]] bool Active() const noexcept { return context != nullptr; }

	private:
		ID3D11DeviceContext1* context{};
		winrt::com_ptr<ID3DDeviceContextState> previous;
	};
}
