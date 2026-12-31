#pragma once

#include "Buffer.h"
#include "IlluminationFireSources.h"
#include "Utils/AsyncShaderSet.h"
#include "Utils/IsolatedContextState.h"

namespace DX12
{
	/** @brief Collects world flame emitters and composites their volumes before first-person rendering. */
	class IlluminationFire
	{
	public:
		/** @brief Create the draw resources and queue both shader stages. */
		void SetupResources();
		/** @brief Drop unfinished compiles and return ownership to the engine. */
		void ClearShaderCache();
		/** @brief Start collecting once both replacement shaders are ready. */
		void BeginWorld();
		/** @brief True only when the replacement can take ownership of this draw. */
		[[nodiscard]] bool Capture(const RE::BSRenderPass& pass, uint32_t flags);
		/** @brief Composite the captured volumes once in back-to-front order. */
		void Draw();

	private:
		void UpdateShaders();
		[[nodiscard]] bool SnapshotView();

		FireSources sources;
		Util::AsyncShaderSet shaders;
		Util::IsolatedContextState isolation;
		winrt::com_ptr<ID3D11VertexShader> vertex;
		winrt::com_ptr<ID3D11PixelShader> pixel;
		winrt::com_ptr<ID3D11BlendState> blend;
		winrt::com_ptr<ID3D11DepthStencilState> depth;
		winrt::com_ptr<ID3D11RasterizerState> rasterizer;
		std::unique_ptr<ConstantBuffer> instances;
		winrt::com_ptr<ID3D11Buffer> camera;
		winrt::com_ptr<ID3D11RenderTargetView> target;
		winrt::com_ptr<ID3D11ShaderResourceView> sceneDepth;
		D3D11_VIEWPORT viewport{};
		float3 eye{};
		bool collecting{};
	};
}
