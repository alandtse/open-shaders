#pragma once

#include "Buffer.h"
#include "IlluminationShorePolicy.h"
#include "Utils/AsyncShaderSet.h"

namespace DX12
{
	/** @brief Applies the placed shore motion to the engine's own water draws. */
	class IlluminationShore
	{
	public:
		/** @brief Allocate shared placement data and enqueue the hull and domain shaders. */
		void SetupResources();
		/** @brief Release compiled shader stages and queued work. */
		void ClearShaderCache();
		/** @brief Forget water placements across world transitions. */
		void Reset();
		/** @brief Freeze one set of footprints before receiver preparation and all water draws. */
		void BeginWorld();
		/** @brief Record an eligible wave rig and report whether its sheets can be suppressed. */
		bool Capture(const RE::NiAVObject& rig, uint32_t flags);
		/** @brief Check whether an engine water pass needs subdivision. */
		bool Begin(const RE::BSRenderPass& pass);
		/** @brief Bind matching stages after the engine has committed topology and the vertex shader. */
		void Bind();
		/** @brief Restore engine topology before the next draw. */
		void End();
		/** @brief Expose the same shore sources for ray-traced water reflections. */
		ID3D11Buffer* Placements() const { return active ? constants->CB() : nullptr; }

	private:
		enum Layout : size_t
		{
			Standard,
			Flow,
			Local,
			LocalFlow,
			Simple,
			Stencil,
			Lod,
			Count
		};
		struct Stages
		{
			winrt::com_ptr<ID3D11HullShader> hull;
			winrt::com_ptr<ID3D11DomainShader> domain;
		};
		void UpdateShaders();

		Util::AsyncShaderSet shaders;
		std::array<Stages, Count> stages;
		std::unique_ptr<ConstantBuffer> constants;
		ShoreBatch pending;
		float previousTime{};
		bool ready{}, active{}, bound{};
	};
}
