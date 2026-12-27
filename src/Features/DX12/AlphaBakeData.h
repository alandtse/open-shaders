#pragma once

#include "NativeCasterSource.h"
#include "ReferencePlacement.h"

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace DX12
{
	struct IlluminationSource;

	/** @brief Copies one mesh's vertex and index buffers for alpha baking. */
	struct CapturedMeshSlice
	{
		std::vector<uint8_t> vertices;
		std::vector<uint16_t> indices;
		uint32_t vertexCount = 0, stride = 0;
	};

	/** @brief Holds the sampled alpha texture and comparison state of a baking material. */
	struct AlphaBakeMaterial
	{
		std::string path;
		float scaleU = 1, scaleV = 1, offsetU = 0, offsetV = 0;
		float materialAlpha = 1, threshold = 0;
		uint32_t comparison = 0, clampMode = 3;
		uint32_t uvOffset = 0, colorOffset = 0;
		bool vertexAlpha = false;
	};

	/** @brief Describes one geometry request submitted to alpha baking. */
	struct AlphaBakeInput
	{
		uint64_t identity = 0;
		std::shared_ptr<const CapturedMeshSlice> mesh;
		std::array<float, 12> transform{};
		AlphaBakeMaterial material;
		bool primaryReceiver = true, shadowCaster = true;
		ReferencePlacement source;
		CasterSource casterSource;
		std::shared_ptr<const IlluminationSource> illumination;
	};

	/** @brief Reports alpha-bake work and memory counters. */
	struct AlphaBakeStats
	{
		uint64_t discovered = 0, completed = 0, reused = 0, transparent = 0, failed = 0;
		uint64_t originalTriangles = 0, generatedTriangles = 0, bytes = 0;
		bool memoryDeferred = false;
	};
}
