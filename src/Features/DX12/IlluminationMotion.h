#pragma once

#include "Utils/AsyncShaderSet.h"

#include <d3d12.h>
#include <memory>

struct GraphicsBackend;

namespace DX12Native
{
	struct TopLevel;

	/** @brief Samples vegetation once for the primary, direct and indirect passes. */
	class IlluminationMotion
	{
	public:
		void ClearShader()
		{
			shaders.Cancel();
			grass = nullptr;
			trees = nullptr;
		}

		struct Resources;
		struct Pose
		{
			std::shared_ptr<Resources> current;
			std::weak_ptr<const TopLevel> last;
		};
		/** @brief Each receiver slot owns its writable TLAS until all readers retire. */
		D3D12_GPU_VIRTUAL_ADDRESS Record(const GraphicsBackend& backend, const std::shared_ptr<const TopLevel>& scene,
			ID3D12GraphicsCommandList4* commands, Pose& pose);

	private:
		Util::AsyncShaderSet shaders;
		winrt::com_ptr<ID3D11ComputeShader> grass, trees;
	};
}
