#pragma once

#include "NativeShadowReceiverPolicy.h"
#include <memory>
#include <string>

namespace DX12Native::ReceiverGeometry
{
	// Engine-pointer-free description copied at scene observation time.
	struct MaterialSource
	{
		Material material;
		std::string opacityPath;
		uint32_t uvOffset = kInvalid, colorOffset = kInvalid;
		uint64_t roomIdentity = 0;
		bool caster = true;
	};

	struct OpacityTexture
	{
		uint32_t width = 0, height = 0;
		std::vector<uint8_t> texels;
		AlphaImage View() const { return { width, height, texels }; }
	};

	struct Surface
	{
		Material material;
		uint64_t roomIdentity = 0;
		bool caster = true;
		std::vector<std::array<float, 3>> attributes;
		std::shared_ptr<const OpacityTexture> opacity;
		uint64_t ByteSize() const { return attributes.size() * sizeof(attributes.front()) + (opacity ? opacity->texels.size() : 0); }
	};
}
