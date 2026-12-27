#pragma once

#include <cstring>
#include <d3d11_1.h>
#include <optional>
#include <utility>
#include <winrt/base.h>

namespace Util
{
	/** @brief Logical bindings tracked by the immediate context hooks outside D3D11. */
	struct D3D11ContextBindings
	{
		winrt::com_ptr<ID3D11DepthStencilState> requestedState;
		ID3D11DepthStencilState* boundState{};
		UINT requestedStencilRef{};
		winrt::com_ptr<ID3D11RasterizerState> requestedRasterState;
		ID3D11RasterizerState* boundRasterState{};
		bool reverseTargetBound{};
		ID3D11RenderTargetView* lastClearedCubeFace{};
		bool pixelShaderBound{};
		ID3D11VertexShader* boundVertexShader{};
		D3D11_VIEWPORT requestedViewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
		D3D11_VIEWPORT mappedViewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
		UINT requestedViewportCount{};

		/** @brief Retains the caller's depth state while the driver may hold a mapped state. */
		void SetDepthStencilState(ID3D11DepthStencilState* requested, UINT stencilRef, ID3D11DepthStencilState* bound)
		{
			requestedState.copy_from(requested);
			requestedStencilRef = stencilRef;
			boundState = bound;
		}

		/** @brief Tracks the validated array before mapping it for the current target. */
		void SetViewports(UINT count, const D3D11_VIEWPORT* viewports, bool flip)
		{
			std::memcpy(requestedViewports, viewports, sizeof(D3D11_VIEWPORT) * count);
			requestedViewportCount = count;
			MapViewports(flip);
		}

		/** @brief Maps the requested viewport array for the current target and camera. */
		void MapViewports(bool flip)
		{
			for (UINT i = 0; i < requestedViewportCount; ++i)
				mappedViewports[i] = flip ? MirrorViewportDepth(requestedViewports[i]) : requestedViewports[i];
		}

		/** @brief Returns whether the target change requires remapping the requested bindings. */
		[[nodiscard]] bool UpdateBoundDepthTarget(bool reverseBound) noexcept
		{
			if (reverseTargetBound == reverseBound)
				return false;
			reverseTargetBound = reverseBound;
			return true;
		}

	private:
		static D3D11_VIEWPORT MirrorViewportDepth(const D3D11_VIEWPORT& a_viewport)
		{
			D3D11_VIEWPORT mirrored = a_viewport;
			mirrored.MinDepth = 1.0f - a_viewport.MaxDepth;
			mirrored.MaxDepth = 1.0f - a_viewport.MinDepth;
			return mirrored;
		}
	};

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
		explicit ScopedContextStateSwap(const IsolatedContextState& a_state) :
			ScopedContextStateSwap(a_state.Context(), a_state.State())
		{}

		/** @brief Swaps an existing private state into the immediate context. */
		ScopedContextStateSwap(ID3D11DeviceContext1* a_context, ID3DDeviceContextState* a_state)
		{
			if (!a_context || !a_state)
				return;
			context = a_context;
			context->SwapDeviceContextState(a_state, previous.put());
			if (context == trackedContext)
				previousBindings = std::exchange(currentBindings, &privateBindings.emplace());
			context->ClearState();
		}

		~ScopedContextStateSwap()
		{
			if (!context)
				return;
			context->ClearState();
			context->SwapDeviceContextState(previous.get(), nullptr);
			if (previousBindings)
				currentBindings = previousBindings;
		}

		/** @brief Identifies the immediate context whose setters track logical bindings. */
		static void TrackBindings(ID3D11DeviceContext* a_context) noexcept { trackedContext = a_context; }

		/** @brief Logical state for the bindings currently in the immediate context. */
		[[nodiscard]] static D3D11ContextBindings& Bindings() noexcept { return *currentBindings; }

		ScopedContextStateSwap(const ScopedContextStateSwap&) = delete;
		ScopedContextStateSwap& operator=(const ScopedContextStateSwap&) = delete;

		/** @brief Whether the isolated state is swapped in; false means the caller must protect its own bindings. */
		[[nodiscard]] bool Active() const noexcept { return context != nullptr; }

	private:
		inline static ID3D11DeviceContext* trackedContext{};
		inline static D3D11ContextBindings worldBindings;
		inline static D3D11ContextBindings* currentBindings = &worldBindings;
		std::optional<D3D11ContextBindings> privateBindings;
		D3D11ContextBindings* previousBindings{};
		ID3D11DeviceContext1* context{};
		winrt::com_ptr<ID3DDeviceContextState> previous;
	};
}
