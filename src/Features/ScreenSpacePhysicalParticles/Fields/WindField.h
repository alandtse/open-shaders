#pragma once

#include "AmbientGusts.h"
#include "VoxelClipmap.h"

#include <array>
#include <atomic>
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
		static constexpr std::uint32_t kMaximumImpulses = 64;
		static constexpr std::uint32_t kMaximumEmitters = 32;
		static constexpr std::uint32_t kMaximumSources = kMaximumImpulses + kMaximumEmitters + AmbientGusts::kCapacity;
		static_assert(kMaximumSources == 100, "Keep WindFieldUpdateCS.hlsl source capacity in sync");
		static constexpr float kUnitsPerMeter = 70.0F;
		/** @brief Default air kinematic viscosity in m^2/s. */
		static constexpr float kDefaultKinematicViscosity = 1.5e-5F;
		static constexpr std::uint64_t kBytesPerCell = 36;
		/** @brief Game units per second per core Wind field speed; mirrors Common/WindUnits.hlsli. */
		static constexpr float kUnitsPerSecondPerFieldSpeed = 400.0F;
		/** @brief Compute slot where core Wind's SharedData is bound for the solver; SSPP's other passes use it for frame constants. */
		static constexpr UINT kSharedDataSlot = 5;

		struct Settings
		{
			bool enabled{ true };
			std::uint32_t refreshFrames{ 2 };
			std::uint32_t solverFrequency{ 30 };
			float velocityHalfLife{ 0.7F };                          ///< Half-life of relaxation toward ambient; zero stops the grid tracking it.
			float kinematicViscosity{ kDefaultKinematicViscosity };  // m^2/s.
			float airDensity{ 1.225F };                              // kg/m^3; homogeneous, constant temperature.
			std::uint32_t pressureIterations{ 20 };
			float maximumSpeed{ 3500.0F };
			float ambientGustStrength{ 0.55F };
			float ambientGustScale{ 2800.0F };  // World units; 40 meters.
			AmbientGusts::Settings travelingGusts;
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
		/** @brief Advances the solver toward the boundary clipmap; substeps, then injects queued impulses. */
		void Update(float a_deltaTime, std::uint32_t a_frame, const VoxelClipmap& a_voxels);
		/** @brief Clears the volumes, sources and accumulators. */
		void Reset();
		/** @brief Drops the cached solver shaders so they recompile on the next update. */
		void ClearShaderCache();
		/** @brief Sets the wind velocity the solver relaxes toward, in game units per second. */
		void SetAmbientWind(float3 a_velocity) noexcept;
		/** @brief Scales core Wind's ambient and transient speeds sampled by the solver. */
		void SetCoreWindScales(float a_ambientScale, float a_transientScale) noexcept;
		/** @brief True when the solver samples core Wind instead of its own ambient model. */
		[[nodiscard]] static bool UsesCoreWind() noexcept;
		/** @brief Queues a directional impulse at the next update; false when rejected or merged away. */
		[[nodiscard]] bool AddForce(float3 a_position, float3 a_velocityImpulse, float a_radius);
		/** @brief Queues a radial impulse at the next update; false when rejected or merged away. */
		[[nodiscard]] bool AddRadialForce(float3 a_position, float a_speed, float a_radius);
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
		/** @brief Source count used by the last substep. */
		[[nodiscard]] std::uint32_t LastSourceCount() const noexcept { return lastSourceCount; }
		/** @brief Substeps run by the last update. */
		[[nodiscard]] std::uint32_t LastSubsteps() const noexcept { return lastSubsteps; }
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
		/** @brief Impulses dropped because the pending queue was full or contended. */
		[[nodiscard]] std::uint32_t RejectedImpulses() const noexcept { return rejectedImpulses.load(std::memory_order_relaxed); }
		/** @brief Impulses merged into an existing pending source. */
		[[nodiscard]] std::uint32_t MergedImpulses() const noexcept { return mergedImpulses.load(std::memory_order_relaxed); }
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
			float impulse{};  // 0: continuous direction, 1: directional impulse, 2: radial impulse.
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
			float airDensity{ 1.225F };
			float unitsPerMeter{ kUnitsPerMeter };
			float padding{};
		};
		struct alignas(16) SolverConstants
		{
			std::array<float4, kCascadeCount> previousOrigins{};
			std::array<float4, kCascadeCount> currentOrigins{};
			std::uint32_t cascade{};
			std::uint32_t sourceCount{};
			float deltaTime{};
			float impulseScale{};
			float damping{};
			float diffusion{};
			float maximumSpeed{};
			std::uint32_t previousValid{};
			float4 ambientVelocity{};
			float4 ambientGusts{};
		};
		static_assert(sizeof(Source) == 32);
		static_assert(sizeof(SamplingConstants) == 80);
		static_assert(sizeof(SolverConstants) == 192);
		WindField() = default;
		~WindField();
		void PublishMapping();
		void ProjectVelocity(std::uint32_t a_input, const VoxelClipmap& a_voxels, SolverConstants& a_constants);
		void DispatchCascade(std::uint32_t a_index) const;
		bool QueueImpulse(const Source& a_source);
		[[nodiscard]] float SolverStepSeconds(const VoxelClipmap& a_voxels) const noexcept;
		void AllocateVolumes(const VoxelClipmap& a_voxels);
		[[nodiscard]] bool EnsureShaders();
		[[nodiscard]] bool GatherSources(std::array<Source, kMaximumSources>& a_sources,
			std::uint32_t& a_sourceCount, std::uint32_t& a_impulseCount);
		[[nodiscard]] SolverConstants BuildSolverConstants(float a_delta, std::uint32_t a_sourceCount,
			const VoxelClipmap& a_voxels) const noexcept;
		void SolveSubsteps(std::uint32_t a_steps, float a_delta, std::array<Source, kMaximumSources>& a_sources,
			std::uint32_t a_sourceCount, bool a_coreWind, const VoxelClipmap& a_voxels, SolverConstants& a_constants);
		void InjectImpulses(std::uint32_t a_impulseCount, SolverConstants& a_constants, const VoxelClipmap& a_voxels);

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
		winrt::com_ptr<ID3D11ComputeShader> solver;
		winrt::com_ptr<ID3D11ComputeShader> injectionShader;
		winrt::com_ptr<ID3D11ComputeShader> localProjectionShader;
		std::mutex sourceMutex;
		std::array<Source, kMaximumImpulses> pendingImpulses{};
		std::array<SourceSlot, kMaximumEmitters> emitters{};
		std::uint32_t pendingCount{};
		std::atomic_uint32_t rejectedImpulses{};
		std::atomic_uint32_t mergedImpulses{};
		std::uint32_t current{};
		std::uint32_t pressureFilterIterations{};
		std::uint32_t lastUpdateFrame{};
		std::uint64_t revision{};
		std::uint32_t lastSourceCount{};
		std::uint32_t lastSubsteps{};
		float elapsed{};
		double windTime{};
		float publishedAirDensity{};
		float3 ambientVelocity{};
		float coreAmbientScale{}, coreTransientScale{};
		AmbientGusts travelingGusts;
		bool ready{};
		bool enabledLastFrame{ true };
	};
}
