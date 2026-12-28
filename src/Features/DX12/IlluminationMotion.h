#pragma once

#include "Utils/AsyncShaderSet.h"

#include <d3d12.h>
#include <memory>

struct GraphicsBackend;

namespace DX12Native
{
	struct TopLevel;

	/** @brief Samples raster vegetation fields and refits one private TLAS shared by both secondary paths. */
	class IlluminationMotion
	{
	public:
		/** @brief Record before the receiver handoff and retain resources until the trace fence retires. */
		D3D12_GPU_VIRTUAL_ADDRESS Record(const GraphicsBackend& backend, const std::shared_ptr<const TopLevel>& scene,
			ID3D12GraphicsCommandList4* commands, std::shared_ptr<void>& retention);

	private:
		struct Resources;
		std::shared_ptr<Resources> current;
		std::weak_ptr<const TopLevel> last;
		Util::AsyncShaderSet shaders;
		winrt::com_ptr<ID3D11ComputeShader> grass, trees;
	};
}
