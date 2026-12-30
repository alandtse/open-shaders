#pragma once

#include <cstdint>
#include <d3d12.h>
#include <memory>
#include <winrt/base.h>

namespace DX12
{
	struct IlluminationSettings;
}

namespace DX12Native
{
	namespace Shaders
	{
		struct Bytecode;
	}

	/** @brief Sampling and reconstruction parameters for a shared receiver grid. */
	struct IlluminationFilterInputs
	{
		ID3D12Resource* receivers;           // Seven layers, NON_PIXEL_SHADER_RESOURCE.
		ID3D12Resource *diffuse, *specular;  // UAV, with receiver class and coverage in alpha.
		ID3D12Resource* distances;           // UAV with signed GI/reflection ray lengths in xy, a miss is -1, and the folded GI ray direction in zw.
		uint32_t frame, scope, signals, checker;
		uint32_t resetSignals;
		uint32_t quarter;
		const DX12::IlluminationSettings* settings;
	};

	/** @brief Back off allocation failures while keeping incompatible configurations disabled until changed. */
	struct FilterRetry
	{
		struct Variant
		{
			uint32_t signals, checker = 0, quarter = 0;
			bool operator==(const Variant&) const = default;
		};

		/** @brief Allow a different configuration immediately. */
		bool Blocked(Variant requested);
		/** @brief Record the active exception without throwing from a fallback path. */
		void Fail(Variant requested, const char* fallback) noexcept;

	private:
		Variant failed{};
		uint32_t memoryFailures = 0;
		int64_t retryAfter = 0;
	};

	/** @brief Shared descriptor layout and shader loader for reconstruction passes. */
	struct IlluminationFilter
	{
		winrt::com_ptr<ID3D12RootSignature> root;
		winrt::com_ptr<ID3D12PipelineState> pipeline;

		void Load(ID3D12Device* device, UINT srvs, UINT uavs, UINT words, const Shaders::Bytecode& program, const wchar_t* name);
	};
}
