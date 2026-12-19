#pragma once

#include "Buffer.h"
#include "Feature.h"
#include "Features/GPUParticles/EmitterIni.h"
#include "Features/GPUParticles/FramePlan.h"
#include "Features/GPUParticles/RuntimeKernel.h"
#include "Utils/LazyShader.h"

struct GPUParticles : Feature
{
	virtual inline std::string GetName() override { return "GPU Particles"; }
	virtual std::string GetDisplayName() override { return T("feature.gpu_particles.name", "GPU Particles"); }
	virtual inline std::string GetShortName() override { return "GPUParticles"; }
	virtual inline std::string_view GetCategory() const override { return FeatureCategories::kLighting; }
	virtual inline bool SupportsVR() override { return true; }
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override;

	virtual void DrawSettings() override;
	virtual void SetupResources() override;
	virtual void ClearShaderCache() override;
	virtual void EarlyPrepass() override;
	/** @brief Keeps the world camera for the draw: the first-person view rewrites the engine's frame buffer before the world pass ends. */
	virtual void Prepass() override;
	virtual void OnSceneTransitionReset(bool a_opening) override;
	virtual void OnWorldRenderEnd(RE::RENDER_TARGET a_renderTarget) override;
	virtual void RegisterUxActions() override;

	/** @brief Replaces the emitter presets; every running effect stops and the pool is wiped. Render thread only. */
	void SetPresets(std::vector<GPUParticlesRuntime::ArchetypeSummary> a_summaries, std::vector<GPUParticlesRuntime::EmitterParams> a_params);

	static constexpr uint32_t kSuperblocks = 32;
	static constexpr uint32_t kPoolSlots = kSuperblocks * GPUParticlesRuntime::SlabAllocator::kSuperblockSlots;
	static constexpr uint32_t kMaxInstances = 1024;
	static constexpr uint32_t kSpawnBudget = 32768;

private:
	struct DispatchCB
	{
		uint32_t a;
		uint32_t b;
		uint32_t c;
		uint32_t d;
	};
	STATIC_ASSERT_ALIGNAS_16(DispatchCB);

	/** @brief One instance row's look over life; mirrors InstanceLook in Shaders/GPUParticles/BillboardDraw.hlsl. */
	struct InstanceLook
	{
		float size[4];
		float color[4][4];
		float softness;
		uint32_t additive;
		float pad[2];
	};
	static_assert(sizeof(InstanceLook) == 96);

	bool CompileShaders();
	void LoadEmitters();
	void Upload(Buffer& a_buffer, const void* a_data, size_t a_bytes);
	void Dispatch(ID3D11ComputeShader* a_shader, ID3D11ShaderResourceView* const (&a_srvs)[2], const DispatchCB& a_cb, uint32_t a_groups);

	GPUParticlesRuntime::RuntimeKernel kernel{ kMaxInstances };
	std::vector<GPUParticlesRuntime::EmitterParams> params;
	std::vector<GPUParticlesRuntime::EmitterLook> looks;
	GPUParticlesRuntime::FramePlan plan;
	std::vector<GPUParticlesRuntime::PendingSlabClear> clears;
	std::vector<uint32_t> clearRanges;
	std::vector<uint32_t> clearChunks;
	std::vector<InstanceLook> rowLooks;
	uint32_t drawChunks = 0;
	std::array<bool, 2> drawsBlend{};
	bool worldCameraCopied = false;
	bool failed = false;
	static constexpr uint32_t kMaxUpdateFailures = 3;
	uint32_t updateFailures = 0;
	uint32_t frameIndex = 0;

	/** @brief Logs @p a_error, drops every GPU resource and keeps the feature off until the game restarts. */
	void Fail(const char* a_where, const std::exception& a_error);
	void CreateResources();
	void RunUpdate(float a_dt, bool a_wipe);

	eastl::unique_ptr<Buffer> particles;
	eastl::unique_ptr<Buffer> deadList;
	eastl::unique_ptr<Buffer> deadCounts;
	eastl::unique_ptr<Buffer> instances;
	eastl::unique_ptr<Buffer> prefix;
	eastl::unique_ptr<Buffer> chunks;
	eastl::unique_ptr<Buffer> ranges;
	eastl::unique_ptr<Buffer> rangeChunks;
	eastl::unique_ptr<Buffer> looksBuffer;
	std::array<winrt::com_ptr<ID3D11Buffer>, 4> drawCBs;
	winrt::com_ptr<ID3D11Buffer> worldCamera;
	winrt::com_ptr<ID3D11BlendState> additiveBlend;
	winrt::com_ptr<ID3D11BlendState> alphaBlend;
	winrt::com_ptr<ID3D11RasterizerState> noCull;
	winrt::com_ptr<ID3D11DepthStencilState> noDepth;
	eastl::unique_ptr<ConstantBuffer> dispatchCB;

	Util::LazyShader<ID3D11ComputeShader> clearCS;
	Util::LazyShader<ID3D11ComputeShader> wipeCS;
	Util::LazyShader<ID3D11ComputeShader> emitCS;
	Util::LazyShader<ID3D11ComputeShader> simulateCS;
	Util::LazyShader<ID3D11VertexShader> drawVS;
	Util::LazyShader<ID3D11PixelShader> drawPS;
};
