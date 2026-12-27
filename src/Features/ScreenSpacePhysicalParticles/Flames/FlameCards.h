#pragma once

#include "Buffer.h"
#include "Features/ScreenSpacePhysicalParticles/Flames/FlameMaterial.h"
#include "Features/ScreenSpacePhysicalParticles/Flames/FlameSelection.h"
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
	 * @brief Draws flames as cards that stand still in the world instead of sprites that turn with the viewer.
	 *
	 * The game's own flame particles place the flames, and their material colors them. Each one becomes two upright crossed
	 * cards and a level one, all with the particle's picture.
	 */
	class FlameCards final
	{
	public:
		static FlameCards& GetSingleton() noexcept;
		~FlameCards();

		/** @brief True while flames are drawn as cards. */
		[[nodiscard]] bool Enabled() const noexcept { return enabled.load(std::memory_order_relaxed); }
		/** @brief Turns the cards on or off; the game's sprites return as soon as they are off. */
		void SetEnabled(bool a_enabled) noexcept { enabled.store(a_enabled, std::memory_order_relaxed); }
		/** @brief Copies a system's live flames after the game has updated them; false when the system is left alone. Any thread. */
		[[nodiscard]] bool Observe(RE::NiParticleSystem& a_system);
		/** @brief True while systems are tracked, so Draw must run every frame. Any thread. */
		[[nodiscard]] bool HasWork();
		/** @brief True when cards stand in for the sprites the game is about to draw. Render thread. */
		[[nodiscard]] bool Replaces(const RE::BSGeometry* a_geometry) noexcept;
		/** @brief Draws the cards of the replaced systems for every eye. */
		void Draw(ID3D11Buffer* a_camera, ID3D11Buffer* a_stereo, bool a_sceneGammaTarget);
		/** @brief Forgets every tracked system. Any thread. */
		void Reset();
		/** @brief Rebuilds the shaders on the next draw. Any thread. */
		void ClearShaderCache() noexcept { recompileRequested.store(true, std::memory_order_relaxed); }
		/** @brief Draws the settings row. */
		void DrawSettings();
		/** @brief Tracked systems and what was drawn. */
		[[nodiscard]] json Inspect();
		/** @brief Applies the control values present in @p a_values, clamped to their valid ranges. */
		void Tune(const json& a_values);

	private:
		static constexpr std::uint32_t kFlameBudget = 2048;
		// Holds more than the budget, because a picked system may grow until the next frame draws it.
		static constexpr std::uint32_t kBufferFlames = 2 * kFlameBudget;
		static constexpr std::uint32_t kMaximumSystems = 256;
		static constexpr float kMaximumDistance = 3000.0F;

		struct Flame
		{
			float3 center{};
			float radius{};
			float4 color{};
			float4 frame{ 0, 1, 0, 1 };  // left edge, width, top edge and height of its picture in the texture
			float2 turn{ 1, 0 };         // cosine and sine of the game's clockwise rotation
			float2 facing{ 1, 0 };       // level direction of the first card
			float3 velocity{};
			float padding{};
		};
		static_assert(sizeof(Flame) == 80);

		struct System
		{
			const RE::BSGeometry* geometry{};  // identity only, never dereferenced after Observe
			FlameMaterial material;
			Flames::DistanceFade fade;
			std::vector<Flame> flames;  // world space
			std::uint32_t missedFrames{};
		};

		/** @brief The flames of one system in the shared buffer. */
		struct Batch
		{
			FlameMaterial material;
			std::uint32_t firstFlame{};
			std::uint32_t flameCount{};
			float distance{};
		};

		struct alignas(16) Constants
		{
			std::uint32_t firstFlame{};
			std::uint32_t paletteFlags{};
			float colorScale{};
			float softDepth{};
			float nearFadeDistance{};
			std::uint32_t sceneGammaTarget{};
			std::uint32_t additive{};
			std::uint32_t stretchFlags{};
			float4 stretch{};  // aspect, aspect at full speed, and the speeds between which it changes
			float4 fogParameters{}, fogNear{}, fogFar{};
			float3 emittance{};
			float lightingInfluence{};
		};
		STATIC_ASSERT_ALIGNAS_16(Constants);

		using Systems = std::vector<const RE::BSGeometry*>;

		FlameCards();
		[[nodiscard]] bool ShadersReady() const noexcept;
		void QueueShaders(Util::AsyncShaderSet& a_set);
		/** @brief Creates what drawing needs, compiling the shaders in the background; false until they are ready. */
		[[nodiscard]] bool EnsureResources();
		/**
		 * @brief Fills `flames` and `batches` with what to draw now and picks the systems to replace from the next frame.
		 * @param a_hidden Systems whose sprites the world pass skipped this frame; only these are drawn.
		 */
		[[nodiscard]] Systems Collect(const Systems& a_hidden);
		void AddBatch(const System& a_system, const float3& a_eye, float a_distance);
		void DrawBatches(ID3D11Buffer* a_camera, ID3D11Buffer* a_stereo, bool a_sceneGammaTarget);

		std::atomic_bool enabled{ false };
		float nearFadeDistance{ 32.0F };
		std::mutex systemMutex;
		std::vector<System> systems;
		ReplacedSprites::HiddenSystems<RE::BSGeometry> hiddenSystems;
		std::vector<Flame> flames;
		std::vector<Batch> batches;  // holds the pictures only while drawing
		std::size_t drawnSystems{};
		std::atomic_bool recompileRequested{ false };
		Util::AsyncShaderSet shaders;
		winrt::com_ptr<ID3D11VertexShader> vertexShader;
		winrt::com_ptr<ID3D11PixelShader> pixelShader;
		winrt::com_ptr<ID3D11SamplerState> pictureSampler;
		std::unique_ptr<StructuredBuffer> flameBuffer;
		std::unique_ptr<ConstantBuffer> constantBuffer;
		SceneOverlay overlay{ "SSPP::FlameCards", D3D11_CULL_NONE, true };
	};
}
