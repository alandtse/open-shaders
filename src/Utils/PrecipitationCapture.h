#pragma once

#include "Utils/D3D.h"

// Shared engine-backed capture mechanics. The caller owns pass selection, scheduling,
// SRV unbinding and the lifetime of the target. No feature settings live here.
namespace Util::PrecipitationCapture
{
	enum class Purpose
	{
		None,
		Skylighting,
		SnowSurface
	};

	inline std::atomic<Purpose> currentPurpose{ Purpose::None };

	using CaptureCallback = void (*)();
	inline CaptureCallback occlusionCallback = nullptr;
	inline CaptureCallback surfaceCallback = nullptr;
	struct RenderHook
	{
		static inline REL::Relocation<void()> func;
		static void thunk()
		{
			if (occlusionCallback)
				occlusionCallback();
			else
				func();
			if (surfaceCallback)
				surfaceCallback();
		}
	};

	inline void Install()
	{
		static bool installed = false;
		if (!installed) {
			stl::write_thunk_call<RenderHook>(REL::RelocationID(35560, 36559).address() + REL::Relocate<std::uintptr_t>(0x3A1, REL::Module::IsAtLeast(REL::Version(1, 7, 99, 0)) ? 0x3BF : 0x3A1, 0x2FA));
			installed = true;
		}
	}

	class Scope final
	{
	public:
		Scope(RE::Precipitation& a_precipitation, RE::BSGraphics::DepthStencilData& a_target,
			float& a_cubeSize, RE::NiPoint3& a_direction, Purpose a_purpose) :
			precipitation(a_precipitation), target(a_target), cubeSize(a_cubeSize), direction(a_direction),
			originalTarget(a_target), originalCubeSize(a_cubeSize), originalLastCubeSize(a_precipitation.lastCubeSize),
			originalDirection(a_direction), originalPurpose(currentPurpose.load(std::memory_order_acquire))
		{
			currentPurpose.store(a_purpose, std::memory_order_release);
		}

		Scope(const Scope&) = delete;
		Scope& operator=(const Scope&) = delete;

		~Scope() noexcept
		{
			cubeSize = originalCubeSize;
			precipitation.lastCubeSize = originalLastCubeSize;
			direction = originalDirection;
			target = originalTarget;
			currentPurpose.store(originalPurpose, std::memory_order_release);
			if (projectionChanged)
				precipitation.UpdateProjection(precipitation.occlusionData.camera);
		}

		template <class Texture>
		void Bind(Texture& a_texture, float a_extent)
		{
			target.depthSRV = Util::AsW32(a_texture.srv.get());
			target.texture = Util::AsW32(a_texture.resource.get());
			target.views[0] = Util::AsW32(a_texture.dsv.get());
			cubeSize = a_extent;
			precipitation.lastCubeSize = a_extent;
		}

		void SetDirection(const RE::NiPoint3& a_direction)
		{
			direction = a_direction;
		}

		void SetupProjection()
		{
			precipitation.UpdateProjection(precipitation.occlusionData.camera);
			projectionChanged = true;
			precipitation.SetupMask();
		}

		auto RenderMask()
		{
			// Preserve the existing Skylighting synthetic emitter ABI. This is an
			// engine-specific buffer, not a constructed particle emitter object.
			struct SyntheticRainEmitter
			{
				void* vtable;
				char padding[4056];
			} synthetic{};
			auto* emitter = reinterpret_cast<RE::BSParticleShaderRainEmitter*>(&synthetic);
			precipitation.RenderMask(emitter);
			return emitter->occlusionProjection;
		}

	private:
		RE::Precipitation& precipitation;
		RE::BSGraphics::DepthStencilData& target;
		float& cubeSize;
		RE::NiPoint3& direction;
		const RE::BSGraphics::DepthStencilData originalTarget;
		const float originalCubeSize;
		const float originalLastCubeSize;
		const RE::NiPoint3 originalDirection;
		const Purpose originalPurpose;
		bool projectionChanged = false;
	};
}
