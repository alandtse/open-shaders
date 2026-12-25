#pragma once

#include <winrt/base.h>

namespace ScreenSpacePhysicalParticles
{
	/** @brief Pipeline setup of draws that lay premultiplied color over the lit scene and test the scene depth in their pixel shader. */
	class SceneOverlay final
	{
	public:
		static constexpr UINT kSharedDataSlot = 5;
		static constexpr UINT kCameraSlot = 12;
		static constexpr UINT kStereoSlot = 13;
		static constexpr UINT kSceneDepthSlot = 2;

		/**
		 * @param a_name Prefix of the state objects' debug names; must outlive this object.
		 * @param a_clipsDepth False keeps geometry that reaches behind the near plane.
		 */
		SceneOverlay(const char* a_name, D3D11_CULL_MODE a_cullMode, bool a_clipsDepth) noexcept :
			name(a_name), cullMode(a_cullMode), clipsDepth(a_clipsDepth) {}

		/** @brief Binds the scene as target and all shared state for triangle lists without vertex buffers; false when there is no scene. */
		[[nodiscard]] bool Bind(ID3D11Buffer* a_camera, ID3D11Buffer* a_stereo);
		/** @brief Releases the scene depth for later passes. */
		static void Unbind();

	private:
		void EnsureStates();

		const char* name;
		D3D11_CULL_MODE cullMode;
		bool clipsDepth;
		winrt::com_ptr<ID3D11BlendState> blendState;
		winrt::com_ptr<ID3D11DepthStencilState> depthState;
		winrt::com_ptr<ID3D11RasterizerState> rasterizerState;
	};
}
