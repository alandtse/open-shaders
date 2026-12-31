#pragma once

#include <cstdint>
#include <d3d11.h>
#include <filesystem>

namespace ScreenSpacePhysicalParticles
{
	/// Actor coating channels; values match the blood and snow lanes of the coating shaders.
	enum class CoatingChannel : std::uint32_t
	{
		kBlood,
		kSnow,
		kCount
	};

	/// Per-frame state a feature reports for the coating channel it owns.
	struct CoatingChannelState
	{
		bool enabled{};
		/// Seconds until the coating fades to 1/256 of its initial amount; zero disables fading.
		float lifetime{};
		/// Seconds meltwater stays on bare skin once the coating melts there; zero fades skin like other surfaces.
		float skinMeltwaterDuration{};
		/// Deposit footprint relative to the particle.
		float depositScale{};
		float roughness{};
		float brightness{};
		/// Pigment sampled when painting and shading the channel; may be null.
		ID3D11ShaderResourceView* pigment{};
	};

	/// Implemented by the feature that owns a coating channel.
	class ICoatingChannelProvider
	{
	public:
		virtual ~ICoatingChannelProvider() = default;
		[[nodiscard]] virtual CoatingChannelState CoatingState() const noexcept = 0;
		/// Binds the water field that washes coatings off immersed actors; returns false when none is active.
		virtual bool BindCoatingWashWater(float4& a_mapping)
		{
			a_mapping = float4{};
			return false;
		}
		/// Writes provider-owned textures next to the coating diagnostics dump.
		virtual void DumpCoatingDiagnostics(const std::filesystem::path&) {}
	};
}
