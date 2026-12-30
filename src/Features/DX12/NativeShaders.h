#pragma once

#include "Utils/FileSystem.h"
#include "VideoMemoryBudget.h"

#include <array>
#include <filesystem>
#include <vector>

namespace DX12Native::Shaders
{
	inline constexpr char kDirectory[] = "DX12NativeScene";

	/** @brief Resolve native programs through the same shader root used at boot. */
	inline std::filesystem::path Path(const char* name)
	{
		return Util::PathHelpers::GetShadersPath() / kDirectory / name;
	}

	struct Bytecode
	{
		const char* name;
		uint64_t limit = 4 * VideoMemoryBudget::kMiB;

		/** @brief Load a bounded DXIL program for pipeline creation. */
		[[nodiscard]] std::vector<char> Read() const
		{
			return Util::FileHelpers::ReadBoundedBinary(Path(name), limit);
		}
	};

	inline constexpr Bytecode kClusters{ "BuildLightClusters.dxil", VideoMemoryBudget::kMiB };
	inline constexpr Bytecode kSkinning{ "CharacterSkinning.dxil", 16 * VideoMemoryBudget::kMiB };
	inline constexpr Bytecode kStaticGuide{ "BuildStaticLightGuide.dxil" };
	inline constexpr Bytecode kRawShadows{ "ShadowRTRawSlices.dxil" };
	inline constexpr Bytecode kSoftShadows{ "ShadowRTSoftSlices.dxil" };
	inline constexpr std::array kRays{
		Bytecode{ "IlluminationPipeline.dxil" },
		Bytecode{ "IlluminationShadow.dxil" },
		Bytecode{ "IlluminationStaticGuide.dxil" }
	};
	inline constexpr Bytecode kShadowFilter{ "IlluminationShadowFilter.dxil" };
	inline constexpr Bytecode kDenoise{ "IlluminationDenoise.dxil" };
	inline constexpr Bytecode kRegeneration{ "IlluminationRegeneration.dxil" };
	inline constexpr std::array kDirect{
		Bytecode{ "MeasureLamps.dxil" },
		Bytecode{ "TraceDirectLighting.dxil" },
		Bytecode{ "AccumulateDirectLighting.dxil" },
		Bytecode{ "FilterDirectLighting.dxil" },
		Bytecode{ "UpdateDirectVolume.dxil" },
		Bytecode{ "AccumulateDirectRecurrent.dxil" }
	};
	inline constexpr std::array kRecurrent{
		Bytecode{ "MeasureLightChange.dxil" },
		Bytecode{ "AccumulateDiffuse.dxil" },
		Bytecode{ "BlurDiffuse.dxil" },
		Bytecode{ "AccumulateReflections.dxil" },
		Bytecode{ "BlurReflections.dxil" }
	};
}
