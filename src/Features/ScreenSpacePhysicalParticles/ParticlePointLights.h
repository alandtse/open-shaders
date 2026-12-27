#pragma once

#include "Buffer.h"
#include "Utils/AsyncShaderSet.h"

#include <array>
#include <cstdint>
#include <memory>
#include <winrt/base.h>

namespace ScreenSpacePhysicalParticles::Core
{
	struct ParticleRenderContext;
}

namespace ScreenSpacePhysicalParticles
{
	/** @brief Sums Light Limit Fix clustered point and spot lights per particle in a compute pass. */
	class ParticlePointLights final
	{
	public:
		/** @brief Thread group size of ParticlePointLightCS.hlsl, for renderers' dispatch arguments. */
		static constexpr std::uint32_t kThreadGroupSize = 256U;

		static ParticlePointLights& GetSingleton() noexcept;
		~ParticlePointLights();

		/** @brief True when Light Limit Fix exposes its clustered-light views. */
		[[nodiscard]] bool Active() const noexcept;
		/** @brief Drops the cached compute shaders. */
		void ClearShaderCache();
		/** @brief Drops the light buffers and parameters after a resource reset. */
		void Reset();

		/**
		 * @brief Sums clustered lights for one render class's visible particles.
		 * @param a_context The render class's per-frame particle bindings.
		 * @param a_nativeEffect Selects the native effect colour model instead of snow.
		 * @return The shared per-particle light buffer SRV to bind for the draw, or null.
		 */
		ID3D11ShaderResourceView* DispatchVisible(const Core::ParticleRenderContext& a_context, bool a_nativeEffect);

		/**
		 * @brief Sums clustered lights for one settled-snow terminal pool.
		 * @param a_context The render class's per-frame particle bindings.
		 * @param a_records The pool's SnowTerminal record SRV.
		 * @param a_arguments The pool's raw indirect-argument SRV.
		 * @param a_capacity The pool's record capacity.
		 * @param a_kind 0 for solid snow, 1 for water snow.
		 * @return The pool's light buffer SRV to bind for the draw, or null.
		 */
		ID3D11ShaderResourceView* DispatchSettled(const Core::ParticleRenderContext& a_context,
			ID3D11ShaderResourceView* a_records, ID3D11ShaderResourceView* a_arguments,
			std::uint32_t a_capacity, std::uint32_t a_kind);

		/** @brief The shared per-particle light buffer SRV, or null unless the last dispatch wrote it. */
		[[nodiscard]] ID3D11ShaderResourceView* VisibleSRV() const noexcept
		{
			return visibleValid && visibleLight ? visibleLight->srv.get() : nullptr;
		}

		/** @brief A settled pool's light buffer SRV, or null unless its last dispatch wrote it. */
		[[nodiscard]] ID3D11ShaderResourceView* SettledSRV(std::uint32_t a_kind) const noexcept
		{
			return a_kind < settledLights.size() && settledValid[a_kind] && settledLights[a_kind] ? settledLights[a_kind]->srv.get() : nullptr;
		}

	private:
		ParticlePointLights();

		struct alignas(16) Parameters
		{
			std::uint32_t visibleBase{};
			std::uint32_t capacity{};
			std::uint32_t renderClass{};
			std::uint32_t nativeEffect{};
			std::uint32_t applyShadow{};
			std::uint32_t pad[3]{};
		};
		STATIC_ASSERT_ALIGNAS_16(Parameters);

		[[nodiscard]] bool EnsureShaders();
		bool visibleValid{};
		std::array<bool, 2> settledValid{};
		static bool EnsureLight(std::unique_ptr<Buffer>& a_light, std::uint32_t a_capacity, const char* a_name);
		void BindSharedState(ID3D11DeviceContext* a_context, ID3D11Buffer* a_frameConstants, ID3D11Buffer* a_gamePerFrameConstants);
		void Unbind(ID3D11DeviceContext* a_context, bool a_shadowsBound) const;

		std::unique_ptr<ConstantBuffer> parameters;
		std::unique_ptr<Buffer> visibleLight;
		std::array<std::unique_ptr<Buffer>, 2> settledLights{};
		std::unique_ptr<Buffer> settledArguments;
		Util::AsyncShaderSet shaders;
		winrt::com_ptr<ID3D11ComputeShader> visibleCS, settledCS, settledArgumentsCS;
	};
}
