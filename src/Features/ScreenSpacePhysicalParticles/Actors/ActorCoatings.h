#pragma once
#include "../../../../features/Screen Space Physical Particles/Shaders/ScreenSpacePhysicalParticles/Actors/ActorCoatingLimits.hlsli"
#include "../../../../features/Screen Space Physical Particles/Shaders/ScreenSpacePhysicalParticles/Core/Collision/ActorCollisionLimits.hlsli"
#include "Buffer.h"
#include "CoatingChannel.h"
#include "CoatingUnwrap.h"
#include "Features/ScreenSpacePhysicalParticles/Core/ParticleRuntime.h"
#include "SkinSnowMelt.h"
#include "State.h"
#include "Utils/AsyncShaderSet.h"
#include <array>
#include <atomic>
#include <future>
#include <unordered_map>
#include <vector>

namespace ScreenSpacePhysicalParticles
{
	struct ActorReferencePose;
	class ActorCoatings final : public Core::IGPUEventConsumer
	{
	public:
		static constexpr std::uint32_t kSurfaces = SSPP_COATING_SURFACES, kResolution = 128, kBrushes = 128;
		// Matches the 4x4 dispatch groups per surface in ActorCoatings.hlsl.
		static constexpr std::uint32_t kActivityTilesPerSurface = 16;
		static constexpr std::uint32_t kSurfacesPerActor = 16;
		static constexpr std::uint32_t kLookups = SSPP_ACTOR_COLLISION_ACTORS * SSPP_ACTOR_CAPSULES;
		enum : std::size_t
		{
			kBloodClock,
			kSnowClock,
			kSkinSnowClock,
			kDecayClockCount
		};
		using DecayClocks = std::array<double, kDecayClockCount>;
		struct Pose
		{
			RE::NiPointer<RE::BSGeometry> geometry;
			RE::NiPointer<RE::NiSkinInstance> skin;
			RE::NiPointer<RE::NiSkinPartition> skinPartition;
			RE::NiPointer<RE::NiAVObject> root;
			std::shared_ptr<const std::string> skeleton;
			std::shared_ptr<const ActorReferencePose> reference;
			winrt::com_ptr<ID3D11ShaderResourceView> diffuse;
			float4 textureTransform{ 1, 1, 0, 0 };
			std::uint32_t slot{ Core::kInvalidRoute };
			std::uint32_t actor{}, actorIndex{}, alphaFunction{};
			float waterHeight{ -1e30F };
			float alphaThreshold{}, alpha{ 1 };
			bool bareSkin{};
		};
		static ActorCoatings& GetSingleton();
		/// Installs the Lighting SetupGeometry/RestoreGeometry hooks that bind coating materials.
		static void InstallHooks();
		/// Installs the indexed-draw hooks that capture actor meshes; needs the D3D context.
		static void InstallDrawHooks();
		static double EstimatedVRAMMiB(std::uint32_t actors, std::uint32_t colliding = SSPP_ACTOR_COLLISION_ACTORS) noexcept;
		double SharedUVEstimateMiB(std::uint32_t actors) const noexcept;
		double AllocatedVRAMMiB() const noexcept;
		struct Resident
		{
			std::uint32_t actor{};
			RE::NiPointer<RE::NiAVObject> root;
			std::uint32_t collisionIndex{ Core::kInvalidRoute };
			RE::FormID formID{};
		};
		static void Gather(RE::Actor* actor, std::vector<Pose>& output);
		void Submit(std::vector<Pose>&& poses, std::vector<Resident>&& residents);
		void Capture();
		void FinishCapture();
		void PrepareDraw(ID3D11DeviceContext* context, UINT indexCount, UINT startIndex, INT baseVertex);
		/** @brief Sets or clears the coating constants for a lighting draw. @return True if the geometry holds a coating surface, so PrepareDraw must see its draws. */
		bool BeginDraw(RE::BSGeometry* geometry);
		void BeginFrame(float deltaTime, bool required);
		void Resolve(bool force = false);
		/// Sets the feature that owns a channel; call during setup with a provider that outlives the singleton.
		void SetChannelProvider(CoatingChannel channel, ICoatingChannelProvider* provider) noexcept;
		Core::EventRouteHandle Register();
		bool IsReady() const noexcept override;
		ID3D11ShaderResourceView* LookupSRV() const noexcept { return lookupSRV.get(); }
		ID3D11ShaderResourceView* LookupBindingsSRV() const noexcept { return lookupBindings ? lookupBindings->srv.get() : nullptr; }
		ID3D11ShaderResourceView* MeshBindingsSRV() const noexcept { return meshBindings ? meshBindings->srv.get() : nullptr; }
		void Consume(const Core::GPUEventConsumerContext& input) override;
		bool Needed() const noexcept { return required.load() || requested.load() || dumpRequested.load(); }
		/** @brief True when a frame without particles still has coating work that needs an isolated context. */
		bool Active() const noexcept { return meshWorkPending || captureRequired.load() || PaintChanging(); }
		nlohmann::json Inspect() const;
		void Reset();
		void ClearShaderCache();
		/** @brief Set from any thread; the next BeginFrame wipes the paint and deposits of every resident surface. */
		std::atomic_bool requested{}, dumpRequested{}, clearRequested{};

	private:
		struct Constants
		{
			float4 originRange{}, forward{}, cameraOffset{}, brushSettings{}, textureTransform{};
			std::array<std::uint32_t, 4> surface{};
			std::uint32_t alphaFunction{};
			float alphaThreshold{}, alpha{}, pad{};
		};
		static_assert(sizeof(Constants) == 112);
		struct SurfaceGPU
		{
			std::array<std::uint32_t, 4> identity{};
			float4 water{};
			float4 worldUVSize{};
		};
		static_assert(sizeof(SurfaceGPU) == 48);
		struct DrawRange
		{
			winrt::com_ptr<ID3D11Buffer> indices;
			UINT offset{}, count{}, start{}, stride{};
			INT base{};
			UINT vertexOffset{}, positionBytes{}, uvOffset{};
			std::vector<std::array<float, 3>> dynamicPositions;
			DXGI_FORMAT indexFormat{};
			winrt::com_ptr<ID3D11Buffer> vertexReadback, indexReadback;
			CoatingUnwrap::Mesh source;
			winrt::com_ptr<ID3D11ShaderResourceView> coordinates;
			winrt::com_ptr<ID3D11ShaderResourceView> bindPositions;
			std::vector<float4> preparationVertices;
			UINT firstVertex{}, bindVertexCount{};
			bool failed{};
		};
		struct Mesh
		{
			RE::NiPointer<RE::NiSkinData> skinData;
			RE::NiPointer<RE::NiSkinPartition> partition;
			RE::NiPointer<RE::BSGeometry> uniqueGeometry;
			winrt::com_ptr<ID3D11ShaderResourceView> diffuse;
			float4 textureTransform{};
			std::uint32_t references{}, alphaFunction{};
			float alphaThreshold{}, alpha{};
			float2 unitsPerUV{ 128, 128 };
			std::vector<DrawRange> draws;
			std::shared_future<std::pair<CoatingUnwrap::Result, std::array<float, 2>>> unwrap;
			std::size_t unwrapDrawCount{};
		};
		struct LookupKey
		{
			std::shared_ptr<const std::string> skeleton;
			std::uint32_t capsule{};
			std::vector<std::uint32_t> meshes;
			std::vector<std::pair<std::uint32_t, std::shared_ptr<const std::string>>> references;
			bool operator==(const LookupKey& other) const
			{
				return capsule == other.capsule && meshes == other.meshes && skeleton && other.skeleton && *skeleton == *other.skeleton &&
				       std::ranges::equal(references, other.references, [](const auto& a, const auto& b) { return a.first == b.first && *a.second == *b.second; });
			}
		};
		struct Lookup
		{
			LookupKey key;
			bool used{}, ready{};
		};
		struct Surface
		{
			RE::NiPointer<RE::BSGeometry> geometry;
			RE::NiPointer<RE::NiAVObject> root;
			RE::NiPointer<RE::NiSkinInstance> skin;
			RE::NiPointer<RE::NiSkinPartition> skinPartition;
			std::uint32_t actor{}, actorIndex{}, generation{};
			bool seen{}, bareSkin{};
			std::uint32_t mesh{ Core::kInvalidRoute }, capsules{};
			std::shared_ptr<const ActorReferencePose> reference;
			DecayClocks decayOrigin{};
		};
		struct CoatingParameters
		{
			float delta{}, bloodLifetime{}, snowLifetime{}, padding{};
			std::uint32_t blood{}, snow{}, route{};
			float time{};
			float4 waterField{};
		};
		struct MaterialParameters
		{
			std::uint32_t slot{ Core::kInvalidRoute }, blood{}, snow{}, enabled{};
			float roughness{ .55F }, bloodScale{ 1 }, snowScale{ 1 };
			float snowBrightness{ .75F };
			float4 grainScale{};
		};
		static_assert(sizeof(MaterialParameters) == 48);
		static constexpr std::size_t kDrawDataSlot = 2;
		static constexpr std::size_t kMaterialDrawDataCount = sizeof(MaterialParameters) / sizeof(float4);
		static_assert(kDrawDataSlot + kMaterialDrawDataCount + 1 <= State::kPerDrawFeatureDataCount);
		// Registers declared in ActorCoatingMaterial.hlsli (PS), ActorGeneratedUV.hlsli (PS UV, VS bind positions).
		static constexpr UINT kMaterialViewSlot = 120, kMaterialViewCount = 3;
		static constexpr UINT kCoordinatesSlot = 123, kBindPositionsSlot = 125;
		// Layout of ActorCoatingDrawData.hlsli.
		static void WriteDrawData(const MaterialParameters& material, const std::array<UINT, 4>& coordinates);
		void BindMaterial(std::uint32_t slot);
		CoatingChannelState ChannelState(CoatingChannel channel) const noexcept;
		std::array<ICoatingChannelProvider*, std::to_underlying(CoatingChannel::kCount)> channelProviders{};
		void Setup();
		void FinishUnwraps();
		void PrepareVertices(DrawRange& draw);
		void CaptureReferenceDraw(const Pose& pose, DrawRange& range, UINT capsule, UINT lookupSlot);
		bool queuedUnwrapReadback{};
		bool meshWorkPending{};
		void SetupCoatings();
		void ResizeSurfaces(std::uint32_t capacity);
		std::uint32_t RequiredSurfaces(std::uint32_t demand) const;
		void GrowSurfaces();
		void ClearSurface(std::uint32_t slot);
		std::atomic_uint32_t surfaceCapacity{}, residentActorCount{}, paintedActorCount{};
		std::array<std::atomic_uint64_t, SSPP_RESIDENT_ACTORS> residentDiagnostics{};
		void EnsureLookup();
		std::atomic_uint32_t lookupCapacity{}, sharedMeshes{}, sharedLookups{};
		std::atomic_uint64_t generatedUVBytes{};
		std::array<Mesh, SSPP_COATING_MESHES> meshes{};
		std::array<Lookup, kLookups> lookups{};
		std::array<LookupKey, kLookups> lookupKeys{};
		std::array<std::uint32_t, kLookups> lookupSlots{};
		std::unique_ptr<Buffer> lookupBindings, meshBindings;
		std::uint32_t AcquireMesh(const Pose& pose);
		void ReconcileLookups(std::uint32_t changedActors);
		void ClearLookup(std::uint32_t slot);
		void Reconcile();
		/// False while aging would leave every texel as it is: no new deposit, washing water, rebase or switched channel.
		bool PaintChanging() const noexcept { return occupied != 0 && (depositsPending || agingDue || coatingParameters.padding != 0); }
		void AgeCoatings(float deltaTime);
		void UpdateSurfaces();
		/// Sends the records of the last UpdateSurfaces unless the GPU already has them; call before a pass reads them.
		void UploadSurfaces();
		void InvalidateLookup();
		std::vector<Pose> poses;
		std::vector<Resident> residents;
		std::unique_ptr<ConstantBuffer> constants;
		Util::AsyncShaderSet shaders;
		winrt::com_ptr<ID3D11VertexShader> referenceVS;
		std::unique_ptr<Buffer> referenceCapsules;
		winrt::com_ptr<ID3D11GeometryShader> lookupGS;
		winrt::com_ptr<ID3D11PixelShader> lookupPS;
		winrt::com_ptr<ID3D11RasterizerState> raster;
		winrt::com_ptr<ID3D11SamplerState> sampler;
		RE::BSGeometry* drawGeometry{};
		bool captureOpen{};
		std::uint32_t drawCount{};
		std::atomic_bool required{};
		std::array<Surface, kSurfaces> surfaces{};
		std::unordered_map<RE::BSGeometry*, std::uint32_t> surfaceSlots;
		std::unique_ptr<Buffer> surfaceBuffer, activity;
		std::array<SurfaceGPU, kSurfaces> surfaceRecords{};
		bool recordsPending{};
		std::unique_ptr<ConstantBuffer> coatingCB;
		std::unique_ptr<ConstantBuffer> coordinateCB;
		Constants frameConstants{};
		std::uint32_t frame{};
		std::atomic<std::uint32_t> lookupBuilds{}, lookupReconciles{}, drawRangeDiscoveries{};
		CoatingParameters coatingParameters{};
		DecayClocks decayTime{};
		SkinSnowMelt skinSnowMelt{};
		float resolveDelta{};
		std::array<float2, kSurfaces> decayScales{};
		std::array<bool, kSurfaces> rebase{};
		bool agingDue{};
		bool depositsPending{};
		winrt::com_ptr<ID3D11Texture2D> coatings, attachments;
		winrt::com_ptr<ID3D11ShaderResourceView> attachmentSRV;
		winrt::com_ptr<ID3D11UnorderedAccessView> attachmentUAV;
		winrt::com_ptr<ID3D11ShaderResourceView> coatingSRV;
		winrt::com_ptr<ID3D11UnorderedAccessView> coatingUAV;
		winrt::com_ptr<ID3D11RenderTargetView> coatingRTV;
		std::array<winrt::com_ptr<ID3D11RenderTargetView>, kSurfaces> sliceRTVs;
		winrt::com_ptr<ID3D11ComputeShader> ageCS, mapCS;
		winrt::com_ptr<ID3D11Texture2D> snowGrain;
		winrt::com_ptr<ID3D11ShaderResourceView> snowGrainSRV;
		std::unique_ptr<Buffer> counts, deposits, lastProduced;
		std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, kSurfaces> depositSlices;
		winrt::com_ptr<ID3D11Texture2D> lookup, lookupDepth;
		winrt::com_ptr<ID3D11ShaderResourceView> lookupSRV;
		winrt::com_ptr<ID3D11RenderTargetView> lookupRTV;
		winrt::com_ptr<ID3D11DepthStencilView> lookupDSV;
		std::array<winrt::com_ptr<ID3D11RenderTargetView>, kLookups> lookupRTVs;
		winrt::com_ptr<ID3D11DepthStencilState> lookupDepthState;
		Core::EventRouteHandle eventRoute;
		std::uint32_t occupied{}, rejected{}, surfaceSpan{};
		MaterialParameters drawMaterial{};
		bool drawDataEnabled{};
		std::atomic_bool captureRequired{};
		bool setupFailed{};
		bool growthFailed{};
		std::array<std::atomic<std::uint32_t>, 5> published{};
	};
}
