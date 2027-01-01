#pragma once

#include <DirectXPackedVector.h>

#include <array>
#include <cstdint>
#include <cstring>

namespace Util
{
	/** @brief Decodes an XYZ position from a raw vertex, as floats or packed halves. */
	inline std::array<float, 3> DecodeVertexPosition(const uint8_t* a_vertex, bool a_halfPrecision) noexcept
	{
		std::array<float, 3> position;
		if (a_halfPrecision) {
			uint16_t halves[3];
			std::memcpy(halves, a_vertex, sizeof(halves));
			for (size_t component = 0; component < 3; ++component)
				position[component] = DirectX::PackedVector::XMConvertHalfToFloat(halves[component]);
		} else {
			std::memcpy(position.data(), a_vertex, sizeof(position));
		}
		return position;
	}
}
