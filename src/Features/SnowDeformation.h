#pragma once

#include "Buffer.h"
#include "Feature.h"
#include "Utils/BodyCapsules.h"

#include <d3dcompiler.h>
#include <map>

struct SnowDeformation : Feature
{
	virtual inline std::string GetName() override { return "Snow Deformation"; }
	virtual std::string GetDisplayName() override { return T("feature.snow_deformation.name", "Snow Deformation"); }
	virtual inline std::string GetShortName() override { return "SnowDeformation"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLandscapeAndTextures; }
	virtual inline std::string_view GetShaderDefineName() override { return "SNOW_DEFORMATION"; }
	virtual bool HasShaderDefine(RE::BSShader::Type shaderType) override { return shaderType == RE::BSShader::Type::Lighting; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.snow_deformation.description", "Presses footprints and trails into snowy landscape as real displaced geometry that slowly fills back in."),
			{ T("feature.snow_deformation.key_feature_1", "Footprints and body impressions from the player, NPCs and creatures"),
				T("feature.snow_deformation.key_feature_2", "Works on vanilla snow textures and on Snow Cover snow"),
				T("feature.snow_deformation.key_feature_3", "Prints fill back in over time, faster while it snows"),
				T("feature.snow_deformation.key_feature_4", "Optional snow blanket raises snowy ground so prints become trenches down to the ground") } };
	}

	static constexpr uint32_t kTexels = 2048;
	static constexpr uint32_t kTileTexels = 64;
	static constexpr uint32_t kSlots = kTexels / kTileTexels;
	static constexpr int32_t kWindowTiles = 15;
	static constexpr int32_t kWindowSpan = 2 * kWindowTiles + 1;
	static constexpr uint32_t kLevels = 2;
	static constexpr float kCellSize = 0.75f;
	static constexpr float kCoarseScale = 4.0f;
	static constexpr float kTileSize = kCellSize * static_cast<float>(kTileTexels);
	static constexpr float kCoarseTileSize = kTileSize * kCoarseScale;
	static constexpr uint32_t kMaxStamps = 96;
	static constexpr uint32_t kMaxCandidates = 384;
	static constexpr uint32_t kConvexSupportSamples = 26;
	static constexpr uint32_t kMaxStampsPerActor = 12;
	static constexpr uint32_t kMaxTileEntries = kSlots * kSlots;
	static constexpr int32_t kBlanketTexels = 128;
	static constexpr float kBlanketCell = 64.0f;
	static constexpr float kMaxBlanketHeight = 64.0f;

	static_assert((kBlanketTexels & (kBlanketTexels - 1)) == 0);

	static_assert((kTexels & (kTexels - 1)) == 0);
	static_assert(kWindowSpan < static_cast<int32_t>(kSlots));

	/** @brief Plain 16-byte vector for constant-buffer and key members; brace assignment is ambiguous on SimpleMath::Vector4 with the current DirectXTK. */
	struct PackedFloat4
	{
		float x = 0.0f;
		float y = 0.0f;
		float z = 0.0f;
		float w = 0.0f;
	};

	struct Settings
	{
		bool Enabled = true;
		bool IncludeNPCs = true;
		bool IncludeObjects = true;
		bool IncludeHands = true;
		bool WeightResponse = true;
		bool SnowDrag = true;
		bool DensityFloor = true;
		float SnowDragStrength = 3.0f;
		bool SnowSlowsMovers = false;
		float SnowSlowStrength = 0.4f;
		bool UseSnowCover = true;
		bool SoftGround = true;
		// IDs: snow, mud, sand, ash, dirt, grass, gravel, stone (rigid).
		std::array<bool, 8> SurfaceEnabled{ true, true, true, true, true, false, false, false };
		std::array<float, 8> SurfaceDepth{ 1.0f, 1.1f, 0.9f, 1.0f, 0.75f, 0.45f, 0.35f, 0.0f };
		std::array<float, 8> SurfaceRadius{ 1.0f, 1.05f, 1.15f, 1.1f, 1.0f, 1.0f, 1.0f, 1.0f };
		std::array<float, 8> SurfaceRim{ 1.0f, 0.7f, 1.1f, 1.0f, 0.5f, 0.25f, 0.3f, 0.0f };
		std::array<float, 8> SurfaceLifetime{ 1.0f, 3.0f, 0.35f, 1.0f, 1.0f, 0.6f, 0.5f, 1.0f };
		// Exact lowercase texture paths and eight-digit uppercase runtime FormIDs.
		std::unordered_map<std::string, uint32_t> SurfaceTextureOverrides;
		std::unordered_map<std::string, uint32_t> SurfaceFormOverrides;
		bool DisplaceShadows = true;
		bool SinkActors = true;
		float BlanketHeight = 20.0f;
		float Depth = 6.0f;
		float Lifetime = 240.0f;
		float TrianglePixels = 24.0f;
	};

	Settings settings;

	virtual void SetupResources() override;
	virtual void ClearShaderCache() override;
	virtual void PostPostLoad() override;
	virtual bool SupportsVR() override { return true; }
	virtual void DataLoaded() override;
	virtual void EarlyPrepass() override;
	virtual void Prepass() override;
	virtual void GameLoaded() override;
	virtual void Reset() override;
	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;
	virtual void RegisterUxActions() override;
	virtual json GetDiagnostics() override;

	/** @brief Binds the hull and domain stages and patch topology for a routed landscape draw, after the engine has flushed its state. */
	void ApplyDrawState();

	/** @brief Binds the hull and domain stages for a displaced landscape draw through the shared draw hook. */
	bool WantsDrawHook() const override { return true; }
	void OnDraw() override { ApplyDrawState(); }

	/** @brief Updates the footprint field once per frame; called before the shadow maps so every pass of the frame sees the same field. */
	void UpdateFieldOnce();
	bool WantsPreShadowMapsHook() const override { return true; }
	void PreShadowMaps() override { UpdateFieldOnce(); }

	struct ImpactEvent
	{
		uint8_t kind = 0;
		uint8_t element = 0;
		bool voice = false;
		RE::NiPoint3 position;
		RE::NiPoint3 direction;
		RE::FormID source = 0;
		RE::FormID space = 0;
		float radius = 0.0f;
		std::chrono::steady_clock::time_point time{};
	};

	/** @brief Queues a spell, shout or explosion impact for the next footprint gather; safe from any thread. */
	void QueueImpact(ImpactEvent a_event);

	/** @brief Remembers a geometry decal attached to landscape so its draws follow the displaced surface. */
	void RegisterDecal(RE::BSTempEffectGeometryDecal* a_decal);

	struct WadeEmitter
	{
		float x = 0.0f;
		float y = 0.0f;
		float landZ = 0.0f;
		float clearance = 0.0f;
		float radius = 0.0f;
		float halfWidth = 0.0f;
		float forwardX = 0.0f;
		float forwardY = 0.0f;
		float motionX = 0.0f;
		float motionY = 0.0f;
		RE::FormID owner = 0;
		bool trail = false;
	};

	struct SurfaceView
	{
		ID3D11ShaderResourceView* blanket = nullptr;
		ID3D11ShaderResourceView* field = nullptr;
		int32_t blanketMinX = 0;
		int32_t blanketMinY = 0;
		int32_t fieldTileX = 0;
		int32_t fieldTileY = 0;
	};

	const std::vector<WadeEmitter>& GetWadeEmitters() const { return wadeEmitters; }
	uint32_t GetWadeFrame() const { return wadeFrame; }
	SurfaceView GetSurfaceView() const;

	struct SpellCastSink : RE::BSTEventSink<RE::TESSpellCastEvent>
	{
		RE::BSEventNotifyControl ProcessEvent(const RE::TESSpellCastEvent* a_event, RE::BSTEventSource<RE::TESSpellCastEvent>*) override;
	};

	struct EquipSink : RE::BSTEventSink<RE::TESEquipEvent>
	{
		RE::BSEventNotifyControl ProcessEvent(const RE::TESEquipEvent* a_event, RE::BSTEventSource<RE::TESEquipEvent>*) override;
	};

	struct Hooks
	{
		template <class T>
		struct Projectile_AddImpact
		{
			static RE::Projectile::ImpactData* thunk(RE::Projectile* a_projectile, RE::TESObjectREFR* a_ref, const RE::NiPoint3& a_position, const RE::NiPoint3& a_velocity, RE::hkpCollidable* a_collidable, int32_t a_arg6, uint32_t a_arg7);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Explosion_Initialize
		{
			static void thunk(RE::Explosion* a_explosion);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSTempEffectGeometryDecal_Initialize
		{
			static void thunk(RE::BSTempEffectGeometryDecal* a_decal);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSLightingShader_SetupGeometry
		{
			static void thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSLightingShader_RestoreGeometry
		{
			static void thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSUtilityShader_SetupGeometry
		{
			static void thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSUtilityShader_RestoreGeometry
		{
			static void thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Main_RenderDepth
		{
			static void thunk(bool a1, bool a2);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Main_Update
		{
			static void thunk();
			static inline REL::Relocation<decltype(thunk)> func;
		};

		template <class T>
		struct Actor_GetActorValue
		{
			static float thunk(RE::ActorValueOwner* a_owner, RE::ActorValue a_value);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		static void Install();
	};

private:
	enum class DrawKind
	{
		Lighting,
		Depth,
		Shadow,
		Decal
	};

	struct DecalShaders
	{
		winrt::com_ptr<ID3D11HullShader> hs;
		winrt::com_ptr<ID3D11DomainShader> ds;
		winrt::com_ptr<ID3DBlob> domainBytecode;
		bool failed = false;
	};

	enum class Layout : uint8_t
	{
		Unknown,
		Valid,
		Invalid
	};

	// Structured-buffer elements need a matching byte stride, not 16-byte CPU alignment.
	struct StaticConvexData
	{
		PackedFloat4 origin{}, rotation{}, previousOrigin{}, previousRotation{};
		std::array<PackedFloat4,kConvexSupportSamples> points{};
	};
	static_assert(sizeof(StaticConvexData) == 16 * (4 + kConvexSupportSamples));
	struct Stamp
	{
		double x = 0.0;
		double y = 0.0;
		float radius = 0.0f;
		float depth = 0.0f;
		float forwardX = 0.0f;
		float forwardY = 0.0f;
		float halfWidth = 0.0f;
		float rim = 0.0f;
		float motionX = 0.0f;
		float motionY = 0.0f;
		float vanillaSnow = 0.0f;
		float landZ = 0.0f;
		float normalZ = 1.0f;
		float clearance = 0.0f;
		RE::FormID owner = 0;
		uint8_t kind = 0;
		uint8_t ground = 0;
		bool trail = false;
		float supportZ = 0.0f;
		bool staticContact = false;
		bool staticOnly = false;
		bool landscapeCandidate = false;
		uint32_t candidateIndex = 0;
		PackedFloat4 capsuleA{}, capsuleB{}, staticMotion{}, previousCapsuleA{}, previousCapsuleB{};
		StaticConvexData convex{};
	};

	struct ActorSink
	{
		RE::ObjectRefHandle handle;
		RE::NiPoint3 written;
		RE::NiPoint3 offset;
		float sink = 0.0f;
		float target = 0.0f;
		float sinceMeasure = 0.0f;
		uint64_t frame = 0;
		bool applied = false;
	};

	struct ActorSlow
	{
		float cut = 0.0f;
		float target = 0.0f;
		uint64_t frame = 0;
	};

	struct ProbeFrame
	{
		std::vector<RE::FormID> owners;
		std::vector<std::pair<size_t, WadeEmitter>> wades;
		bool pending = false;
	};

	struct Contact
	{
		const void* key = nullptr;
		RE::NiPoint3 centre;
		float radius = 0.0f;
		RE::bhkNiCollisionObject* object = nullptr;
		float weight = 0.0f;
		float area = 0.0f;
	};

	struct HandBlob
	{
		float3 sum;
		float3 move;
		float2 lowXY;
		float2 highXY;
		float lowest = 0.0f;
		uint32_t count = 0;

		void Add(const Util::BodyCapsules::Capsule& a_capsule);
		void Resolve(float a_minRadius, float3& a_centre, float& a_radius) const;
	};

	struct ObjectSample
	{
		std::string name;
		float weight = 0.0f;
		float radius = 0.0f;
		float area = 0.0f;
		float pressure = 0.0f;
		float scale = 1.0f;
		float clearance = 0.0f;
		uint8_t physics = 0;
		float depression = 0.0f;
		float impact = 1.0f;
	};

	struct CachedShape
	{
		RE::NiPointer<RE::bhkNiCollisionObject> object;
		RE::NiPointer<RE::NiAVObject> owner;
	};

	struct ActorShapes
	{
		RE::NiPointer<RE::NiAVObject> root;
		std::vector<CachedShape> shapes;
		uint64_t audit = 0;
		uint64_t seen = 0;
		bool ragdoll = false;
	};

	struct BlanketRequest
	{
		int32_t x = 0;
		int32_t y = 0;
		float landZ = 0.0f;
		bool wantLand = false;
		bool wantCap = false;
	};

	struct BlanketResult
	{
		int32_t x = 0;
		int32_t y = 0;
		float landZ = 0.0f;
		float snow = -1.0f;
		float cap = 1.0f;
		bool hasLand = false;
		bool hasCap = false;
	};

	static constexpr uint32_t kProbeLatency = 3;
	static constexpr uint64_t kBlanketSampleFrames = 4 * kProbeLatency;
	static constexpr uint64_t kBlanketSampleForgetFrames = 8 * kBlanketSampleFrames;

	struct BlanketSample
	{
		float raise = 0.0f;
		uint64_t frame = 0;
	};

	struct Slot
	{
		int32_t tileX = 0;
		int32_t tileY = 0;
		float bound = 0.0f;
		bool active = false;
		uint8_t surfaceMask = 1;
	};

	struct Level
	{
		Texture2D* texture = nullptr;
		Texture2D* activityTexture = nullptr;
		std::array<Slot, kSlots * kSlots> slots{};
		std::array<float, kSlots * kSlots> activity{};
		std::array<uint16_t, (kWindowSpan + 1) * (kWindowSpan + 1)> activitySum{};
		float cellSize = 1.0f;
		float tileSize = 1.0f;
		float fadeStart = 0.0f;
		float fadeEnd = 1.0f;
		int32_t windowTileX = 0;
		int32_t windowTileY = 0;
		int32_t prevTileX = 0;
		int32_t prevTileY = 0;
		float maxBound = 0.0f;
		bool windowValid = false;
		bool prevValid = false;
		bool anyActive = false;
		bool activityDirty = true;
	};

	struct TrackedShape
	{
		float x = 0.0f;
		float y = 0.0f;
		uint64_t frame = 0;
		bool contact = false;
		float width = 0.0f;
	};

	struct CameraKey
	{
		std::array<float, 16> viewProj{};
		PackedFloat4 posAdjust{};
		std::array<float, 16> viewProjRight{};
		PackedFloat4 posAdjustRight{};
		uint64_t serial = 0;
		bool clamped = false;
		bool shadow = false;
		bool valid = false;
	};

	struct DebugInfo
	{
		uint32_t stamps = 0;
		uint32_t activeTiles = 0;
		uint32_t dispatchedTiles = 0;
		uint32_t depthDraws = 0;
		uint32_t lightingDraws = 0;
		uint32_t shadowDraws = 0;
		uint32_t decalDraws = 0;
		uint32_t skippedDraws = 0;
		uint32_t layoutRejects = 0;
		uint32_t staticEligibleDraws = 0, staticDepthDraws = 0, staticLightingDraws = 0;
		uint32_t staticNoPlan = 0, staticVariantRejects = 0, staticDescriptorRejects = 0;
		bool snowCover = false;
		float snowfall = 0.0f;
	};

	bool EnsureShaders();
	bool IsActiveContext() const;
	bool IsSnowCoverActive() const;
	float SnowCoverUpperBound(const Stamp& a_stamp, float a_reach) const;
	void UpdateBlanket(const RE::NiPoint3& a_position, RE::FormID a_worldspace);
	bool InBlanketRange(const RE::NiBound& a_bound) const;
	void ClearLevel(Level& a_level);
	void ClearField();
	void UpdateField();
	void GatherStamps();
	void MeasureBlanket();
	void AppendActorStamps(RE::Actor* a_actor, const RE::NiPoint3& a_anchor, std::vector<Stamp>& a_stamps);
	const std::vector<CachedShape>& ActorCollisions(RE::Actor* a_actor, RE::NiAVObject* a_root);
	void AppendObjectStamps(std::vector<Stamp>& a_stamps);
	/** @return 0 no rigid body, 1 not dynamic, 2 nothing to change, 3 velocity written. */
	uint8_t ApplySnowPhysics(const Contact& a_contact, float a_bottom, float a_landZ, float a_blanket, float a_depression, RE::FormID a_ref);
	[[nodiscard]] float FloatRestHeight(const Contact& a_contact, float a_blanket, float a_depression) const;
	void AppendHandStamps(std::vector<Stamp>& a_stamps);
	[[nodiscard]] Stamp MakePressStamp(RE::TES* a_tes, const RE::NiPoint3& a_position, float a_radius, float a_landZ, float a_motionX, float a_motionY) const;
	[[nodiscard]] uint8_t GroundKind(RE::TES* a_tes, const RE::NiPoint3& a_position) const;
	void AppendHeatStamps(std::vector<Stamp>& a_stamps);
	void AppendImpactStamps(std::vector<Stamp>& a_stamps);
	void BuildImpact(const ImpactEvent& a_event, std::vector<Stamp>& a_stamps);
	void TrackShapeMotion(const void* a_key, const RE::NiPoint3& a_position, bool a_contact, float& a_motionX, float& a_motionY);
	void UpdateActorSinks(const std::vector<RE::ActorPtr>& a_actors);
	void ApplySink(RE::TESObjectREFR* a_ref, ActorSink& a_state, float a_sink);
	void RestoreActorSinks();
	void UpdateMoverSlow(const std::vector<RE::ActorPtr>& a_actors);
	void ClearMoverSlow();
	bool IsSinkBlocked(RE::Actor* a_actor) const;
	void DispatchProbes(uint32_t a_stampCount);
	void ReadProbes();
	void PublishMeasurements(const std::vector<std::pair<RE::FormID, float>>& a_measurements, const std::vector<std::pair<RE::FormID, float>>& a_blankets = {});
	void UpdateLevel(uint32_t a_index, const RE::NiPoint3& a_position, float a_decay, float a_deltaTime, float a_snowfall, bool a_sinking, bool a_gateSnowCover, bool a_skylightingReady);
	void RebuildActivity(Level& a_level);
	bool OverlapsLevel(const Level& a_level, const RE::NiBound& a_bound) const;
	bool OverlapsActivity(const RE::NiBound& a_bound) const;
	bool IsLandscapePass(RE::BSRenderPass* a_pass) const;
	Layout ValidateBoundVertexShader(DrawKind a_kind);
	bool PrepareCamera(DrawKind a_kind, bool a_clamped);
	void BeginLandscapeDraw(RE::BSRenderPass* a_pass, DrawKind a_kind);
	bool BeginStaticDraw(RE::BSRenderPass* a_pass, DrawKind a_kind);
	bool StaticEligible(RE::BSGeometry* a_geometry) const;
	void CaptureStaticSurface();
	void UpdateStaticField(const RE::NiPoint3& a_position, float a_decay, bool a_cover, bool a_skylighting);
	void ResetStaticField();
	struct StaticCapture
	{
		std::array<std::unique_ptr<Texture2D>, 3> depth;
		std::unique_ptr<Texture2D> classification;
		bool classified = false;
		REX::W32::XMFLOAT4X4 projection{};
		RE::NiPoint3 eye{};
		RE::NiPoint3 centre{};
		RE::FormID worldspace = 0;
		bool ready = false;
	};
	struct StaticCapturePass
	{
		static RE::BSShaderProperty::RenderPassArray* thunk(RE::BSLightingShaderProperty*, RE::BSGeometry*, uint32_t, RE::BSGraphics::BSShaderAccumulator*);
		static inline REL::Relocation<decltype(thunk)> func;
	};
	std::array<StaticCapture, 2> staticCaptures;
	uint32_t staticCaptureIndex = 0;
	std::atomic<uint32_t> staticCaptureMode{ 0 };
	bool staticClassifiedDisabled = false;
	bool staticClassifiedFailed = false;
	uint32_t staticClassifiedDraws = 0;
	const RE::BSRenderPass* staticCaptureDrawPass = nullptr;
	struct ClassifiedShaders { winrt::com_ptr<ID3D11VertexShader> vs; winrt::com_ptr<ID3D11PixelShader> ps; };
	std::array<ClassifiedShaders, 4> staticClassifiedShaders;
	std::unique_ptr<ConstantBuffer> staticClassifiedConstants;
	struct ClassifiedDrawState
	{
		std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> targets{};
		winrt::com_ptr<ID3D11DepthStencilView> depth;
		winrt::com_ptr<ID3D11VertexShader> vs;
		winrt::com_ptr<ID3D11PixelShader> ps;
		winrt::com_ptr<ID3D11BlendState> blend;
		winrt::com_ptr<ID3D11Buffer> constants;
		FLOAT blendFactor[4]{};
		UINT sampleMask = 0;
		bool bound = false;
	} staticClassifiedState;
	std::unique_ptr<Texture2D> staticCaptureValidation;
	winrt::com_ptr<ID3D11Texture2D> staticCaptureReadback;
	bool staticValidationPending = false;
	void ApplyClassifiedCaptureDraw();
	void RestoreClassifiedCaptureDraw();
	std::atomic<bool> staticCaptureDirty{ true };
	struct StaticCellSink : RE::BSTEventSink<RE::TESCellFullyLoadedEvent>
	{
		RE::BSEventNotifyControl ProcessEvent(const RE::TESCellFullyLoadedEvent*, RE::BSTEventSource<RE::TESCellFullyLoadedEvent>*) override;
	} staticCellSink;
	uint64_t staticCaptureFrame = 0;
	bool staticCapturePending = false;
	const char* staticFieldStatus = "Not updated";
	uint32_t staticCaptureCallbacks = 0, staticCaptureAttempts = 0, staticCaptureCompleted = 0;
	std::atomic<uint32_t> staticCaptureVisited{0}, staticCaptureSubmitted{0}, staticCaptureEligible{0}, staticPlansCollected{0};
	std::atomic<uint32_t> actorProjectedContacts{0}, actorWadeContacts{0}, actorStaticCandidates{0}, actorUnsupportedShapes{0}, actorNoShapes{0}, actorNoRootLand{0};
	bool staticReady = false;
	bool staticFailed = false;
	bool staticDraw = false;
	std::atomic<bool> staticGatherReady = false;
	std::unique_ptr<Texture2D> staticSelection, staticRawRaise, staticClass, staticPlane, staticPlaneScratch, staticHistoryDepth, staticHistoryClass, staticHistoryPlane, staticRaise, staticPreviousRaise, staticContacts;
	std::array<std::unique_ptr<Texture2D>, 2> staticField, staticTileActivity;
	std::unique_ptr<StructuredBuffer> staticTileList, staticConvexBuffer;
	winrt::com_ptr<ID3D11Buffer> staticDispatchArgs;
	winrt::com_ptr<ID3D11UnorderedAccessView> staticDispatchArgsUAV;
	uint32_t staticFieldIndex = 0;
	std::array<int32_t, 2> staticFieldOrigin{};
	bool staticFieldValid = false;
	bool staticHistoryValid = false;
	bool staticHistoryChangedCapture = false;
	bool staticHistorySameRaise = false;
	bool staticRaiseValid = false;
	uint64_t staticRaiseFrame = 0;
	RE::NiPoint3 staticRaisePlayer{}, staticRaiseCamera{};
	float staticRaiseHeight = 0;
	bool staticRaiseProbes = false;
	uint64_t staticRaiseSettingsKey = 0;
	std::unique_ptr<Texture2D> staticLinks, staticSummary, staticPreviousRaw;
	winrt::com_ptr<ID3D11ComputeShader> staticLinksCS, staticSummaryCS, staticRawSummaryCS;
	REX::W32::XMFLOAT4X4 staticHistoryProjection{};
	RE::NiPoint3 staticHistoryEye{};
	bool staticSelectionValid = false;
	uint64_t staticSnapshotFrame = 0;
	std::array<int32_t, 2> staticPreviousOrigin{};
	std::unique_ptr<ConstantBuffer> staticConstants, staticStampConstants, staticDrawConstants;
	winrt::com_ptr<ID3D11ComputeShader> staticClassCS, staticClassifiedCS, staticPlaneCS, staticEdgeCS, staticContactCS, staticSelectionCS, staticCoverageEdgeCS, staticRaiseCS, staticFieldCS, staticTileCS;
	std::unordered_map<uint64_t, DecalShaders> staticShaders;
	struct StaticPixelLayout { winrt::com_ptr<ID3D11PixelShader> shader; bool valid; };
	std::map<std::pair<ID3D11DomainShader*, ID3D11PixelShader*>, StaticPixelLayout> staticPixelLayouts;
	std::unordered_set<const RE::BSGeometry*> staticPrepassRouted;
	struct StaticLayoutSeen
	{
		const RE::BSShaderProperty* property;
		const RE::BSShaderMaterial* material;
		uint64_t flags;
		uint64_t frame;
	};
	std::unordered_map<const RE::BSGeometry*, StaticLayoutSeen> staticLightingSeen;
	// Render-list collection may be threaded. Collect descriptors only; compile
	// and inspect shader bytecode on the render thread before deformation.
	struct StaticPassPlan {
		uint64_t frame = 0;
		const RE::BSShaderProperty* property = nullptr;
		const RE::BSShaderMaterial* material = nullptr;
		uint64_t flags = 0;
		std::vector<std::pair<RE::BSShader*, uint32_t>> descriptors;
	};
	std::mutex staticPassLock;
	std::unordered_map<const RE::BSGeometry*, StaticPassPlan> staticPassPlans;
	struct StaticFrameRoute {
		uint64_t frame = 0;
		const RE::BSShaderProperty* property = nullptr;
		const RE::BSShaderMaterial* material = nullptr;
		uint64_t flags = 0;
		bool valid = false;
		std::vector<std::pair<uint32_t,uint32_t>> descriptors;
	};
	std::unordered_map<const RE::BSGeometry*, StaticFrameRoute> staticFrameRoutes;
	std::map<std::pair<RE::BSShader*,uint32_t>,std::array<std::pair<uint32_t,uint32_t>,2>> staticFrameVariants;
	struct StaticLightingPasses {
		static RE::BSShaderProperty::RenderPassArray* thunk(RE::BSLightingShaderProperty*, RE::BSGeometry*, uint32_t, RE::BSGraphics::BSShaderAccumulator*);
		static inline REL::Relocation<decltype(thunk)> func;
	};
	bool ValidateStaticPreflight(RE::BSRenderPass*, bool);
	bool CachedStaticPixelCompatible(const DecalShaders&, ID3D11PixelShader*);
	void BindStaticDrawResources();
	void UpdateStaticDrawConstants();
	bool BeginDecalDraw(RE::BSRenderPass* a_pass);
	const DecalShaders* DecalShadersFor(ID3D11VertexShader* a_bound, bool a_static = false, bool a_lighting = false);
	const DecalShaders* DecalShadersForSource(const RE::BSGraphics::VertexShader* a_source, bool a_static, bool a_lighting);
	bool IsDrawVertexShaderValid() const;
	bool IsLightingBlocked(const RE::BSGeometry* a_geometry) const;
	void BlockLighting(const RE::BSGeometry* a_geometry);
	void EndLandscapeDraw();

	std::array<Level, kLevels> levels{};
	Texture2D* beforeTexture = nullptr;
	eastl::unique_ptr<ConstantBuffer> updateConstants;
	eastl::unique_ptr<ConstantBuffer> drawConstants;
	eastl::unique_ptr<StructuredBuffer> tileList;
	winrt::com_ptr<ID3D11SamplerState> fieldSampler;
	winrt::com_ptr<ID3D11SamplerState> linearSampler;
	winrt::com_ptr<ID3D11ComputeShader> updateCS;
	winrt::com_ptr<ID3D11ComputeShader> copyCS;
	winrt::com_ptr<ID3D11ComputeShader> probeCS;
	winrt::com_ptr<ID3D11ComputeShader> blanketCS;
	Texture2D* blanketLandTexture = nullptr;
	Texture2D* blanketTexture = nullptr;
	std::vector<std::array<float, 4>> blanketLand;
	std::vector<std::array<int32_t, 2>> blanketOwner;
	std::vector<uint64_t> blanketRetry;
	std::vector<uint64_t> blanketCapFrame;
	std::vector<BlanketRequest> blanketRequests;
	std::vector<BlanketRequest> blanketScratch;
	std::vector<BlanketResult> blanketResults;
	uint32_t blanketCapCursor = 0;
	RE::FormID blanketWorldspace = 0;
	int32_t blanketMinX = 0;
	int32_t blanketMinY = 0;
	RE::NiPoint3 blanketCentre;
	float blanketHeight = 0.0f;
	bool blanketActive = false;
	uint32_t blanketReady = 0;
	eastl::unique_ptr<Buffer> probeBuffer;
	std::array<winrt::com_ptr<ID3D11Buffer>, kProbeLatency> probeStaging;
	std::array<ProbeFrame, kProbeLatency> probeFrames;
	std::vector<RE::FormID> probeOwners;
	uint32_t probeWrite = 0;
	winrt::com_ptr<ID3D11HullShader> lightingHS;
	winrt::com_ptr<ID3D11DomainShader> lightingDS;
	winrt::com_ptr<ID3D11HullShader> depthHS;
	winrt::com_ptr<ID3D11DomainShader> depthDS;
	winrt::com_ptr<ID3D11HullShader> depthHSStock;
	winrt::com_ptr<ID3D11DomainShader> depthDSStock;
	winrt::com_ptr<ID3D11Buffer> sharedSnapshot;
	winrt::com_ptr<ID3D11Buffer> featureSnapshot;
	bool shaderCompileFailed = false;
	bool updateSkylighting = false;
	bool snapshotValid = false;
	RE::NiPoint3 snapshotEye;

	// Render-thread state: bit 0 = Snow Cover enabled, bit 1 = deformation integration active.
	// 0xFF means no active context has been observed yet.
	uint8_t lastSnowCoverState = 0xFF;
	bool windowValid = false;
	RE::FormID windowWorldspace = 0;
	uint64_t fieldSerial = 0;
	uint32_t frameStampCount = 0;
	std::array<PackedFloat4, 8> surfaceResponse{};
	mutable std::unordered_map<std::string, uint8_t> groundPathCache;
	std::vector<float> stampSnow;
	std::vector<float> stampReach;
	std::vector<WadeEmitter> wadeEmitters;
	uint32_t wadeFrame = UINT32_MAX;
	RE::NiPoint3 mainPosAdjust;
	float mainPixelScale = 0.0f;

	std::mutex stampLock;
	std::vector<Stamp> pendingStamps;
	std::vector<ObjectSample> gatherObjectSamples;
	std::vector<ObjectSample> objectSamples;
	std::vector<Stamp> gatherStamps;
	std::vector<Stamp> frameStamps;
	std::unordered_map<const void*, TrackedShape> shapeMotion;
	struct StaticShapeHistory { PackedFloat4 a, b; RE::FormID owner; uint64_t frame; const RE::hkpShape* shape; };
	std::unordered_map<const void*, StaticShapeHistory> staticShapeHistory;
	struct StaticConvexHistory { StaticConvexData data; RE::FormID owner; uint64_t frame; const RE::hkpShape* shape; };
	std::unordered_map<const void*, StaticConvexHistory> staticConvexHistory;
	std::unordered_map<RE::FormID, bool> bootedRaces;
	struct RaceTraits
	{
		bool ghost = false;
		bool coldAdapted = false;
	};
	std::unordered_map<RE::FormID, RaceTraits> raceTraits;
	const RaceTraits& TraitsOf(const RE::TESRace* a_race);
	bool IsGhost(RE::Actor* a_actor);
	bool IsColdAdapted(RE::Actor* a_actor);
	std::unordered_map<RE::FormID, bool> coldBases;
	std::unordered_map<RE::FormID, float> measuredSinks;
	std::unordered_map<RE::FormID, float> measuredDepth;
	std::unordered_map<RE::FormID, BlanketSample> measuredBlanket;
	std::unordered_set<RE::FormID> floatedObjects;
	bool probeStampsPresent = false;
	std::unordered_map<RE::FormID, float> gatherMeasured;
	std::unordered_map<RE::FormID, ActorSink> actorSinks;
	std::unordered_map<RE::FormID, ActorSlow> actorSlows;
	uint64_t slowFrame = 0;
	std::vector<Contact> contactScratch;
	std::vector<RE::ObjectRefHandle> objectRefs;
	uint64_t objectScanFrame = 0;
	std::array<ImpactEvent, 64> impactQueue{};
	size_t impactHead = 0;
	size_t impactCount = 0;
	std::mutex impactLock;
	SpellCastSink spellCastSink;
	EquipSink equipSink;
	std::unordered_map<RE::FormID, ActorShapes> actorShapes;
	std::unordered_set<RE::FormID> dirtyActors;
	std::unordered_set<RE::FormID> dirtyScratch;
	std::mutex dirtyLock;
	uint64_t sinkFrame = 0;
	uint32_t sunkActors = 0;
	float deepestSink = 0.0f;
	std::atomic<uint64_t> gatherFrame = 0;
	std::atomic<bool> gatherEnabled = false;
	std::atomic<uint32_t> handStamps = 0;
	std::atomic<uint32_t> handCapsules = 0;
	std::atomic<uint32_t> handNodes = 0;
	std::atomic<uint32_t> handNoLand = 0;
	std::atomic<uint32_t> handOutOfReach = 0;
	std::atomic<uint32_t> handResting = 0;
	std::atomic<float> handProbeZ = 0.0f;
	std::atomic<float> handProbeLandZ = 0.0f;
	std::atomic<float> handProbeRadius = 0.0f;
	std::atomic<bool> commandClearField = false;
	std::atomic<bool> loadClearField = false;
	std::atomic<bool> loadClearMotion = false;
	bool gatherOnUpdate = false;
	std::atomic<uint32_t> physicsBodies = 0;
	std::atomic<uint32_t> slowedMovers = 0;
	mutable std::mutex slowMutex;
	std::ptrdiff_t actorValueOwnerOffset = 0;
	std::atomic<float> playerSlowCut = 0.0f;
	std::atomic<float> playerBuried = 0.0f;

	bool inZPrepass = false;
	CameraKey mainCamera;
	CameraKey boundCamera;
	std::unordered_set<const RE::BSGeometry*> prepassRouted;
	std::unordered_set<const RE::BSGeometry*> prepassRejected;
	std::unordered_map<const RE::BSGeometry*, uint64_t> lightingRejected;
	std::unordered_map<uint64_t, Layout> lightingLayouts;
	std::unordered_map<uint64_t, Layout> depthLayouts;
	std::unordered_map<uint64_t, DecalShaders> decalShaders;
	std::unordered_map<const RE::BSGeometry*, RE::NiPointer<RE::BSGeometry>> decalGeometries;
	std::mutex decalLock;
	bool lightingLayoutSeen = false;
	bool fieldUpdated = false;
	uint64_t frameIndex = 0;
	std::array<ID3D11VertexShader*, 3> allowedShaders{};
	uint32_t allowedShaderCount = 0;

	bool drawActive = false;
	bool stagesBound = false;
	DrawKind activeKind = DrawKind::Lighting;
	const RE::BSGeometry* activeGeometry = nullptr;
	ID3D11HullShader* activeHS = nullptr;
	ID3D11DomainShader* activeDS = nullptr;

	DebugInfo debug;
	DebugInfo debugShown;
};
