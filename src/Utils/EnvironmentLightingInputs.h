#pragma once

#include <cstdint>

struct ID3D11ShaderResourceView;

// Borrowed render-thread inputs, resolved by the deferred renderer. Consumers do
// not own the optional feature objects or extend the lifetime of their views.
namespace EnvironmentLighting
{
	struct ProbeSources
	{
		ID3D11ShaderResourceView* interiorFaces[6] = {};
		ID3D11ShaderResourceView* interiorInfo = nullptr;
		ID3D11ShaderResourceView* farLayer = nullptr;
		ID3D11ShaderResourceView* zenithDepth = nullptr;
		ID3D11ShaderResourceView* albedoMap = nullptr;
		std::uint32_t farDims[3] = {};
		int albedoOrigin[2] = {};
		float farSky = 0;
		float farBounce = 0.2f;
		float interiorStrength = 0;
		std::uint32_t frame = 0;
		bool valid = false;
		ID3D11ShaderResourceView* composite = nullptr;
	};

	bool HasProbeShaders();
	bool HasAtmosphereShaders();
	bool HasOpaqueSpecularGI();
	bool NeedsReflectionAlbedo();
	ID3D11ShaderResourceView* GetSunVisibilityProbes();
	ID3D11ShaderResourceView* GetSunTransmittance();
	ProbeSources GetIndirectProbes(std::uint32_t frame);
}
