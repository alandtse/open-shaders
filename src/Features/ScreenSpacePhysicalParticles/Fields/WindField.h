#pragma once

#include "VoxelClipmap.h"

#include "Utils/AsyncShaderSet.h"
#include "Utils/Game.h"

#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <winrt/base.h>

class ConstantBuffer;
class StructuredBuffer;
class Buffer;

namespace ScreenSpacePhysicalParticles
{
	class WindField final
	{
	public:
		static constexpr std::uint32_t kCascadeCount = VoxelClipmap::kCascadeCount;
		static constexpr std::uint32_t kMaximumEmitters = 32;
		static constexpr std::uint32_t kMaximumSources = kMaximumEmitters;
		static_assert(kMaximumSources == 32, "Keep WindFieldUpdateCS.hlsl source capacity in sync");
		/** @brief Default air kinematic viscosity in m^2/s. */
		static constexpr float kDefaultKinematicViscosity = 1.5e-5F;
		/** @brief Default air density in kg/m^3 at sea level. */
		static constexpr float kDefaultAirDensity = 1.225F;
		static constexpr std::uint64_t kBytesPerCell = 36;
		/** @brief Compute slot where core Wind's SharedData is bound for the solver; SSPP's other passes use it for frame constants. */
		static constexpr UINT kSharedDataSlot = 5;

		struct Settings
		{
			bool enabled{ true };
			std::uint32_t refreshFrames{ 2 };
			std::uint32_t solverFrequency{ 30 };
			float velocityHalfLife{ 0.7F };                          ///< Half-life of relaxation toward ambient; zero stops the grid tracking it.
			float kinematicViscosity{ kDefaultKinematicViscosity };  // m^2/s.
			float airDensity{ kDefaultAirDensity };                  // kg/m^3; homogeneous, constant temperature.
			std::uint32_t pressureIterations{ 20 };
			float maximumSpeed{ 3500.0F };
		};

		/** @brief Bounds shared by the wind settings sliders and the loader that clamps persisted values. */
		struct Limits
		{
			static constexpr std::uint32_t kRefreshFramesMin = 1, kRefreshFramesMax = 30;
			static constexpr std::uint32_t kSolverFrequencyMin = 15, kSolverFrequencyMax = 60;
			static constexpr float kVelocityHalfLifeMax = 30.0F;
			static constexpr float kKinematicViscosityMax = 1.0F;
			static constexpr float kAirDensityMin = 0.1F, kAirDensityMax = 5.0F;
			static constexpr std::uint32_t kPressureIterationsMin = 20, kPressureIterationsMax = 100;
			static constexpr float kMaximumSpeedMin = 50.0F, kMaximumSpeedMax = 14000.0F;
		};

		struct Emitter
		{
			float3 position{};
			float radius{ 175.0F };
			float3 acceleration{};
		};

		struct EmitterHandle
		{
			std::uint32_t index{ kMaximumEmitters };
			std::uint32_t generation{};
			/** @brief True when the handle names an emitter slot rather than the invalid default. */
			[[nodiscard]] bool Valid() const noexcept { return index < kMaximumEmitters; }
		};

		/** @brief Process-wide solver instance. */
		static WindField& GetSingleton() noexcept;
		/** @brief Creates the solver's constant buffers, source buffer and sampler. */
		void SetupResources();
		/** @brief Advances the solver toward the boundary clipmap in substeps. */
		void Update(float a_deltaTime, std::uint32_t a_frame, const VoxelClipmap& a_voxels);
		/** @brief Clears the volumes, sources and accumulators. */
		void Reset();
		/** @brief Drops the cached solver shaders so they recompile on the next update. */
		void ClearShaderCache();
		/** @brief Includes core Wind's ambient and gust speeds in the solve; gameplay gusts are always sampled. */
		void SetAmbientWindEnabled(bool a_enabled) noexcept;
		/** @brief True when core Wind is loaded to supply the solver's wind. */
		[[nodiscard]] static bool UsesCoreWind() noexcept;
		/** @brief Adds a continuous force emitter; the handle is invalid when no slot is free. */
		[[nodiscard]] EmitterHandle AddForceEmitter(const Emitter& a_emitter);
		/** @brief Replaces a live emitter's parameters; false for a stale handle. */
		bool UpdateForceEmitter(EmitterHandle a_handle, const Emitter& a_emitter);
		/** @brief Releases an emitter slot; false for a stale handle. */
		bool RemoveForceEmitter(EmitterHandle a_handle);
		/** @brief Binds the solved velocity cascades and their mapping to a compute shader's wind slots. */
		void BindSimulation(ID3D11DeviceContext* a_context) const;

		/** @brief True once a solve has completed and the solver is enabled. */
		[[nodiscard]] bool Ready() const noexcept { return ready && settings.enabled; }
		/** @brief Borrowed view of one cascade's solved velocity. */
		[[nodiscard]] ID3D11ShaderResourceView* SRV(std::uint32_t a_cascade) const noexcept
		{
			return volumes[a_cascade][current].srv.get();
		}
		/** @brief The cascade mapping the current solve sampled from. */
		[[nodiscard]] const VoxelClipmap::CascadeInfo& Cascade(std::uint32_t a_cascade) const noexcept
		{
			return cascades[a_cascade];
		}
		/** @brief Increments once per completed solve. */
		[[nodiscard]] std::uint64_t Revision() const noexcept { return revision; }
		/** @brief Accumulated simulation time that has not been solved yet, in seconds. */
		[[nodiscard]] float PendingSeconds() const noexcept { return elapsed; }
		/** @brief Bytes one cascade's velocity and pressure volumes occupy. */
		[[nodiscard]] std::uint64_t AllocatedBytesPerCascade(std::uint32_t a_index) const noexcept
		{
			const auto n = allocatedDimensions[a_index];
			const auto h = allocatedHeights[a_index];
			return kBytesPerCell * n * n * h;
		}
		Settings settings{};

	private:
		struct Volume
		{
			winrt::com_ptr<ID3D11Texture3D> texture;
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
			winrt::com_ptr<ID3D11UnorderedAccessView> uav;
		};
		struct alignas(16) Source
		{
			float3 position{};
			float radius{};
			float3 force{};
			float padding{};
		};
		struct SourceSlot
		{
			Emitter emitter{};
			std::uint32_t generation{ 1 };
			bool active{};
		};
		struct alignas(16) SamplingConstants
		{
			std::array<float4, kCascadeCount> originsCellSizes{};
			std::uint32_t enabled{};
			float airDensity{ kDefaultAirDensity };
			float unitsPerMeter{ Util::Units::METERS_TO_GAME_UNIT };
			float padding{};
		};
		struct alignas(16) SolverConstants
		{
			std::array<float4, kCascadeCount> previousOrigins{};
			std::array<float4, kCascadeCount> currentOrigins{};
			std::uint32_t cascade{};
			std::uint32_t sourceCount{};
			float deltaTime{};
			float damping{};
			float diffusion{};
			float maximumSpeed{};
			std::uint32_t previousValid{};
			std::uint32_t ambientWindEnabled{};
		};
		static_assert(sizeof(Source) == 32);
		static_assert(sizeof(SamplingConstants) == 80);
		static_assert(sizeof(SolverConstants) == 160);
		WindField() = default;
		~WindField();
		void PublishMapping();
		void ProjectVelocity(std::uint32_t a_input, const VoxelClipmap& a_voxels, SolverConstants& a_constants);
		void DispatchCascade(std::uint32_t a_index) const;
		[[nodiscard]] float SolverStepSeconds(const VoxelClipmap& a_voxels) const noexcept;
		void AllocateVolumes(const VoxelClipmap& a_voxels);
		[[nodiscard]] bool EnsureShaders();
		[[nodiscard]] bool GatherSources(std::array<Source, kMaximumSources>& a_sources,
			std::uint32_t& a_sourceCount);
		[[nodiscard]] SolverConstants BuildSolverConstants(float a_delta, std::uint32_t a_sourceCount,
			const VoxelClipmap& a_voxels) const noexcept;
		void SolveSubsteps(std::uint32_t a_steps, float a_delta, std::array<Source, kMaximumSources>& a_sources,
			std::uint32_t a_sourceCount, const VoxelClipmap& a_voxels, SolverConstants& a_constants);

		std::array<std::array<Volume, 2>, kCascadeCount> volumes;
		std::array<Volume, kCascadeCount> pressures;
		std::array<std::uint32_t, kCascadeCount> allocatedDimensions{};
		std::array<std::uint32_t, kCascadeCount> allocatedHeights{};
		std::array<VoxelClipmap::CascadeInfo, kCascadeCount> cascades{};
		std::unique_ptr<ConstantBuffer> samplingCB;
		std::unique_ptr<ConstantBuffer> disabledCB;
		std::unique_ptr<ConstantBuffer> solverCB;
		std::unique_ptr<ConstantBuffer> pressureFilterCB;
		std::unique_ptr<StructuredBuffer> sourceBuffer;
		winrt::com_ptr<ID3D11SamplerState> sampler;
		Util::AsyncShaderSet shaders;
		winrt::com_ptr<ID3D11ComputeShader> solver;
		winrt::com_ptr<ID3D11ComputeShader> localProjectionShader;
		std::mutex sourceMutex;
		std::array<SourceSlot, kMaximumEmitters> emitters{};
		std::uint32_t current{};
		std::uint32_t pressureFilterIterations{};
		std::uint32_t lastUpdateFrame{};
		std::uint64_t revision{};
		float elapsed{};
		float publishedAirDensity{};
		bool ambientWindEnabled{};
		bool ready{};
		bool enabledLastFrame{ true };
	};
}
