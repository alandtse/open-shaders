#pragma once

#include <cstdint>

namespace Util::ShaderCompileFlags
{
	/**
	 * @brief D3DCOMPILE_FLAGS bits this policy assembles.
	 *
	 * Mirrors REX::W32::D3DCOMPILE_FLAGS so the policy stays a constexpr header the C++ tests
	 * can include without the engine headers; ShaderCache.cpp static_asserts the values match.
	 */
	namespace Flags
	{
		constexpr std::uint32_t kDebug = 1u << 0;
		constexpr std::uint32_t kSkipValidation = 1u << 1;
		constexpr std::uint32_t kSkipOptimization = 1u << 2;
		constexpr std::uint32_t kPartialPrecision = 1u << 5;
		constexpr std::uint32_t kAvoidFlowControl = 1u << 9;
		constexpr std::uint32_t kEnableStrictness = 1u << 11;
		constexpr std::uint32_t kOptimizationLevel3 = 1u << 15;
	}

	/**
	 * @brief Whether a shader compiles without FXC optimization.
	 *
	 * FXC /O3 hurts Lighting pixel shaders on both axes (PR #3196): about 3-4x the fxc compile time,
	 * and 6-13% more Lighting GPU time, likely because it flattens branches the driver would keep.
	 * Effect pixel shaders with Physical Sky show the same 3.1-3.7x FXC /O3 compile-time blowup.
	 * Partial precision and avoid-flow-control builds keep their own flag policy; a debug build
	 * still skips optimization, it just keeps debug info alongside it.
	 */
	[[nodiscard]] constexpr bool SkipsOptimization(bool a_lightingPixel, bool a_effectPixel, bool a_partialPrecision, bool a_avoidFlowControl)
	{
		return (a_lightingPixel || a_effectPixel) && !a_partialPrecision && !a_avoidFlowControl;
	}

	/**
	 * @brief The complete D3DCOMPILE flags for one shader compile.
	 *
	 * Single source of truth for the runtime compile paths, the precompiled-cache builder and
	 * the shader tests, so a shader never compiles with different flags depending on who asked.
	 *
	 * @param a_lightingPixel Shader is a Lighting pixel shader.
	 * @param a_effectPixel Shader is an Effect pixel shader.
	 * @param a_debugCompile Developer Mode or RenderDoc: emit debug info and the skip-optimization define.
	 * @param a_partialPrecision State::enablePartialPrecision.
	 * @param a_avoidFlowControl State::enableAvoidFlowControl.
	 * @param a_useDiskCache A reusable blob may be loaded from disk, so validation can be skipped.
	 */
	[[nodiscard]] constexpr std::uint32_t Resolve(bool a_lightingPixel, bool a_effectPixel, bool a_debugCompile,
		bool a_partialPrecision, bool a_avoidFlowControl, bool a_useDiskCache)
	{
		std::uint32_t flags = a_debugCompile ? Flags::kDebug : (Flags::kEnableStrictness | Flags::kOptimizationLevel3);
		if (a_partialPrecision)
			flags |= Flags::kPartialPrecision;
		if (a_avoidFlowControl)
			flags |= Flags::kAvoidFlowControl;
		if (SkipsOptimization(a_lightingPixel, a_effectPixel, a_partialPrecision, a_avoidFlowControl))
			flags = (flags & ~Flags::kOptimizationLevel3) | Flags::kSkipOptimization;
		if (a_useDiskCache)
			flags |= Flags::kSkipValidation;
		return flags;
	}

	/**
	 * @brief Stable digest tag for the optimization policy a shader compiles under.
	 *
	 * Folded into the shader content digest so switching a shader onto the unoptimized path
	 * recompiles exactly those shaders instead of silently reusing their FXC /O3 blobs.
	 * The optimized case contributes nothing: the shipped cache was built fully optimized with no
	 * tag, so a non-empty tag would invalidate every unaffected perm on the next boot.
	 */
	[[nodiscard]] constexpr const char* DigestTag(bool a_skipsOptimization)
	{
		return a_skipsOptimization ? "opt=skip;" : "";
	}
}
