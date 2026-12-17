#pragma once

#include "ReferencePlacement.h"

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace DX12
{
	struct CapturedMeshSlice
	{
		std::vector<uint8_t> vertices;
		std::vector<uint16_t> indices;
		uint32_t vertexCount = 0, stride = 0;
	};

	struct AlphaBakeMaterial
	{
		std::string path;
		float scaleU = 1, scaleV = 1, offsetU = 0, offsetV = 0;
		float materialAlpha = 1, threshold = 0;
		uint32_t comparison = 0, clampMode = 3;
		uint32_t uvOffset = 0, colorOffset = 0;
		bool vertexAlpha = false;
	};

	struct AlphaBakeInput
	{
		uint64_t identity = 0;
		std::shared_ptr<const CapturedMeshSlice> mesh;
		std::array<float, 12> transform{};
		AlphaBakeMaterial material;
		bool primaryReceiver = true, shadowCaster = true;
		ReferencePlacement source;
	};

	struct AlphaBakeStats
	{
		uint64_t discovered = 0, completed = 0, reused = 0, transparent = 0, failed = 0;
		uint64_t originalTriangles = 0, generatedTriangles = 0, bytes = 0;
		bool memoryDeferred = false;
	};
}
