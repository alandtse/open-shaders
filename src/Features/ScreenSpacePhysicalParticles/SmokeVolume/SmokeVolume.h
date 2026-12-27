#pragma once

#include "Buffer.h"
#include "Features/ScreenSpacePhysicalParticles/SmokeVolume/SmokeRoof.h"
#include "Features/ScreenSpacePhysicalParticles/Utils/ReplacedSprites.h"
#include "Features/ScreenSpacePhysicalParticles/Utils/SceneOverlay.h"
#include "Utils/AsyncShaderSet.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>
#include <winrt/base.h>

namespace ScreenSpacePhysicalParticles
{
	/**
	 * @brief Draws campfire smoke as small lit world-space volumes instead of flat sprites.
	 *
	 * The game's own smoke particles place the smoke. Density and lighting are computed once per frame in a 3D texture;
	 * each eye only marches through that texture.
	 */
	class SmokeVolumes final
	{
	public:
		/** @brief Look and cost controls; changed only on the render thread. */
		struct Tuning
		{
			float extinctionScale{ 1.0F };
			float noiseFrequency{ 0.09F };
			float erosion{ 0.85F };
			float churn{ 0.35F };
			float albedo{ 0.6F };
			float sunScatter{ 0.35F };
			float pointLightScatter{ 0.04F };
			// Share of a step the first sample is moved by noise, which differs between the eyes on near smoke.
			float jitter{ 1.0F };
			float nearFadeDistance{ 96.0F };
			std::uint32_t stepLimit{ 32 };
			bool roofSpread{ true };
		};

		static SmokeVolumes& GetSingleton() noexcept;
		~SmokeVolumes();

		/** @brief True while campfire smoke is drawn as a volume. */
		[[nodiscard]] bool Enabled() const noexcept { return enabled.load(std::memory_order_relaxed); }
		/** @brief Turns the volumes on or off; the game's sprites return as soon as they are off. */
		void SetEnabled(bool a_enabled) noexcept { enabled.store(a_enabled, std::memory_order_relaxed); }
		/** @brief Copies a fire's live smoke particles after the game has updated them; false when the system is left alone. Any thread. */
		[[nodiscard]] bool Observe(RE::NiParticleSystem& a_system);
		/** @brief True for campfire smoke, which the wind carries sideways while volumes are on. Any thread. */
		[[nodiscard]] bool FollowsWind(const RE::NiParticleSystem& a_system) const { return Enabled() && FindFire(a_system) != nullptr; }
		/** @brief True while fires are tracked, so Draw must run every frame. Any thread. */
		[[nodiscard]] bool HasWork();
		/** @brief True when a volume stands in for the sprites the game is about to draw. Render thread. */
		[[nodiscard]] bool Replaces(const RE::BSGeometry* a_geometry) noexcept;
		/** @brief Builds the volumes for the nearest fires once, then draws them for every eye. */
		void Draw(ID3D11Buffer* a_camera, ID3D11Buffer* a_stereo, bool a_sceneGammaTarget);
		/** @brief Forgets every tracked fire. Any thread. */
		void Reset();
		/** @brief Rebuilds the shaders on the next draw. Any thread. */
		void ClearShaderCache() noexcept { recompileRequested.store(true, std::memory_order_relaxed); }
		/** @brief Draws the settings row. */
		void DrawSettings();
		/** @brief Tracked fires, drawn volumes and tuning. */
		[[nodiscard]] json Inspect();
		/** @brief Applies the tuning values present in @p a_values, clamped to their valid ranges. */
		void Tune(const json& a_values);

	private:
		static constexpr std::uint32_t kMaximumPuffs = 96;
		static constexpr std::uint32_t kMaximumFires = 64;
		static constexpr std::uint32_t kMaximumVolumes = 4;
		static constexpr std::array<std::uint32_t, 3> kGridSize{ 40, 40, 64 };
		static constexpr std::uint32_t kThreadGroupSize = 8;
		// Edge of a voxel around a calm plume, and the largest edge a plume stretched by the wind may get.
		static constexpr float kFinestVoxel = 4.0F;
		static constexpr float kCoarsestVoxel = 16.0F;
		static constexpr float kMaximumDistance = 3000.0F;
		static constexpr float kFrustumPadding = 64.0F;
		// Empty voxels kept around the smoke for blending.
		static constexpr std::uint32_t kMarginVoxels = 2;
		// Drawn frames after which the roof over a fire that is no longer drawn is forgotten.
		static constexpr std::uint32_t kRoofMemoryFrames = 600;
		// Frames between two rechecks of a fire's surroundings; each recheck covers one column of its map.
		static constexpr std::uint32_t kRoofRefreshFrames = 8;

		struct Puff
		{
			float3 center{};
			float radius{};
			float opacity{};
			float seed{};
			float age{};
			float ceiling{ Smoke::kNoRoof };
		};
		static_assert(sizeof(Puff) == 32);

		struct Fire
		{
			const RE::BSGeometry* system{};  // identity only, never dereferenced after Observe
			std::vector<Puff> puffs;         // world space
			float3 base{};                   // world position of the fire
			float3 minimum{}, maximum{};     // world bounds of the puffs
			float3 voxelSize{ kFinestVoxel, kFinestVoxel, kFinestVoxel };
			std::uint32_t missedFrames{};
		};

		/** @brief The surroundings of one drawn fire and where its puffs went below them. */
		struct Roof
		{
			const RE::BSGeometry* system{};  // identity only, never dereferenced
			float3 base{};
			float3 voxelSize{ kFinestVoxel, kFinestVoxel, kFinestVoxel };
			float3 minimum{ base }, maximum{ base };  // world bounds of the smoke as drawn
			Smoke::RoofMap map;
			std::vector<Smoke::RoofTrack> tracks;
			std::uint32_t lastFrame{};
		};

		struct alignas(16) Constants
		{
			float3 volumeOrigin{};
			float nearFadeDistance{};
			float3 voxelSize{};
			float jitter{};
			float3 boxMin{};
			std::uint32_t puffCount{};
			float3 boxMax{};
			float extinctionScale{};
			std::array<std::uint32_t, 3> gridSize{};
			std::uint32_t stepLimit{};
			float noiseFrequency{};
			float erosion{};
			float churn{};
			float albedo{};
			float sunScatter{};
			float pointLightScatter{};
			std::uint32_t sceneGammaTarget{};
			std::uint32_t applyLightFootprint{};
			float4 fogParameters{}, fogNear{}, fogFar{};
		};
		STATIC_ASSERT_ALIGNAS_16(Constants);

		struct Volume
		{
			std::unique_ptr<Texture3D> density;
			std::unique_ptr<Texture3D> lighting;
			std::unique_ptr<StructuredBuffer> puffs;
			std::unique_ptr<ConstantBuffer> constants;
			std::uint32_t layerGroups{};  // thread groups up to the top of the smoke
		};

		using Systems = std::vector<const RE::BSGeometry*>;

		SmokeVolumes();
		/** @brief Root node of the campfire a smoke system belongs to; null for any other system. */
		[[nodiscard]] static const RE::NiNode* FindFire(const RE::NiParticleSystem& a_system);
		[[nodiscard]] bool ShadersReady() const noexcept;
		void QueueShaders(Util::AsyncShaderSet& a_set);
		/** @brief Compiles the shaders in the background; false until all are ready. */
		[[nodiscard]] bool EnsureShaders();
		void EnsureVolume(Volume& a_volume);
		/**
		 * @brief Copies the fires to draw now, farthest first, and picks the ones to replace from the next frame.
		 * @param a_hidden Fires whose sprites the world pass skipped this frame; only these are drawn.
		 */
		[[nodiscard]] Systems SelectFires(const Systems& a_hidden, std::vector<Fire>& a_drawn);
		/** @brief Holds a drawn fire's puffs below the roof over it, where they spread out. Render thread. */
		void ApplyRoof(Fire& a_fire);
		/** @brief Fits bounds and voxel size to the puffs. */
		static void FitGrid(Fire& a_fire);
		/** @brief Places the grid around a fire's particles and uploads both; false when nothing would show. */
		[[nodiscard]] bool Upload(Volume& a_volume, Fire& a_fire, bool a_lightFootprint, bool a_sceneGammaTarget);
		void DispatchVolumes(std::uint32_t a_count, ID3D11Buffer* a_camera, ID3D11Buffer* a_stereo);
		void DrawVolumes(std::uint32_t a_count, ID3D11Buffer* a_camera, ID3D11Buffer* a_stereo);

		std::atomic_bool enabled{ false };
		Tuning tuning{};
		std::mutex fireMutex;
		std::vector<Fire> fires;
		std::array<Volume, kMaximumVolumes> volumes;
		ReplacedSprites::HiddenSystems<RE::BSGeometry> hiddenSystems;
		std::vector<Roof> roofs;
		std::uint32_t drawnVolumes{};
		std::uint32_t spreadPuffs{};
		std::atomic_bool recompileRequested{ false };
		Util::AsyncShaderSet shaders;
		winrt::com_ptr<ID3D11ComputeShader> densityCS, lightingCS;
		winrt::com_ptr<ID3D11VertexShader> vertexShader;
		winrt::com_ptr<ID3D11PixelShader> pixelShader;
		// Only the far faces are drawn, so the smoke stays visible with the camera inside it.
		SceneOverlay overlay{ "SSPP::SmokeVolume", D3D11_CULL_FRONT, false };
	};
}
