#pragma once

#include <cstdint>

struct ID3D11DeviceContext;
struct ID3D11Resource;

namespace GrassFlutterProbe
{
	/**
	 * @brief Publishes the grass spring flutter (Response.w) at four fixed world points to the devbench probe tool.
	 *
	 * The points are latched near the player the first time the field runs and again if the field leaves them.
	 * Does nothing without a devbench host that supports probes.
	 */
	void Update(ID3D11DeviceContext* a_context, ID3D11Resource* a_response, float a_fieldMinimumX, float a_fieldMinimumY,
		float a_fieldSize, uint32_t a_textureSize, float a_playerX, float a_playerY);
}
