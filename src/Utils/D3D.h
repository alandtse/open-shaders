#pragma once

#include "REX/W32/Bridge.h"
#include "ShaderInclude.h"
#include <array>
#include <d3d11.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <type_traits>
#include <winrt/base.h>

namespace DirectX
{
	class ScratchImage;
}

class Texture2D;

namespace Util
{
	class HeightMap;
	/** @brief Formats the active DirectX or C++ exception; call only from a catch handler. */
	std::string DescribeCurrentD3DException();

	/** @brief Creates a single-mip square texture with an SRV and optional UAV. The caller owns the result. */
	Texture2D* CreateSquareTexture(uint32_t dim, DXGI_FORMAT format, bool unorderedAccess, const char* name);

	// The REX::W32 <-> SDK pairings live in CommonLib so every consumer shares one
	// table; re-exported here to keep this codebase's Util:: call sites.
	using REX::W32::AsReal;
	using REX::W32::AsW32;
	using REX::W32::CastTo;

	/**
	 * @brief Look up the matching SRV for a given render target view.
	 * @param a_rtv The render target view to look up.
	 * @return The corresponding shader resource view, or nullptr if not found.
	 */
	ID3D11ShaderResourceView* GetSRVFromRTV(ID3D11RenderTargetView* a_rtv);

	/**
	 * @brief Look up the matching RTV for a given shader resource view.
	 * @param a_srv The shader resource view to look up.
	 * @return The corresponding render target view, or nullptr if not found.
	 */
	ID3D11RenderTargetView* GetRTVFromSRV(ID3D11ShaderResourceView* a_srv);

	/**
	 * @brief Get the Skyrim render target name associated with an SRV.
	 * @param a_srv The shader resource view to identify.
	 * @return The render target enum name, or "NONE" if not found.
	 */
	std::string GetNameFromSRV(ID3D11ShaderResourceView* a_srv);

	/**
	 * @brief Get the Skyrim render target name associated with an RTV.
	 * @param a_rtv The render target view to identify.
	 * @return The render target enum name, or "NONE" if not found.
	 */
	std::string GetNameFromRTV(ID3D11RenderTargetView* a_rtv);

	/**
	 * @brief Set a debug name on a D3D11 resource for RenderDoc debuggability.
	 * @param Resource The D3D11 device child to name.
	 * @param Format A printf-style format string for the name.
	 */
	void SetResourceName(ID3D11DeviceChild* Resource, const char* Format, ...);

	/**
	 * @brief Holds the engine's renderer lock, which guards the immediate context, for its scope.
	 * Never take it in a hook an engine job thread can reach (Present, movie draw): the render thread holds it
	 * while waiting on those jobs, so blocking there deadlocks.
	 */
	class RendererLock
	{
	public:
		explicit RendererLock(RE::BSGraphics::Renderer& renderer) :
			renderer(renderer) { renderer.Lock(); }
		~RendererLock() { renderer.Unlock(); }
		RendererLock(const RendererLock&) = delete;
		RendererLock& operator=(const RendererLock&) = delete;

	private:
		RE::BSGraphics::Renderer& renderer;
	};

	/**
	 * @brief Reads the Texture2D description backing an SRV/UAV/RTV/DSV.
	 * @param View Any D3D11 view (ID3D11View is the common base for all four).
	 * @param OutDesc Filled with the underlying texture's description on success.
	 * @return true if the view's resource is a Texture2D and OutDesc was filled.
	 */
	bool GetTexture2DDesc(ID3D11View* View, D3D11_TEXTURE2D_DESC& OutDesc);

	/**
	 * @brief Compile an HLSL shader from file and return the compiled bytecode blob.
	 * @param FilePath Path to the HLSL source file.
	 * @param Defines Preprocessor macro name/value pairs to pass to the compiler.
	 * @param ProgramType Shader model target (e.g. "ps_5_0", "vs_5_0", "cs_5_0").
	 * @param Program Entry point function name (defaults to "main").
	 * @return The compiled shader bytecode blob, or nullptr on failure. A failed compile is not retried until ClearShaderCompileFailures().
	 */
	winrt::com_ptr<ID3DBlob> CompileShaderBlob(const wchar_t* FilePath, const std::vector<std::pair<const char*, const char*>>& Defines, const char* ProgramType, const char* Program = "main");

	/**
	 * @brief Create the shader object for compiled bytecode.
	 * @param Profile Shader model target the bytecode was compiled for; its stage prefix selects the object type.
	 * @param Shader Receives an owned reference, or null on failure.
	 * @return The device's result, or E_INVALIDARG for an unknown stage.
	 */
	HRESULT CreateShader(ID3D11Device* Device, ID3DBlob* Bytecode, std::string_view Profile, ID3D11DeviceChild** Shader);

	/**
	 * @brief Compile an HLSL shader from file and create the appropriate D3D11 shader object.
	 * Blocks the calling thread, which freezes the game before its first frame when used during start-up: queue
	 * shaders with Util::AsyncShaderSet instead.
	 * @param FilePath Path to the HLSL source file.
	 * @param Defines Preprocessor macro name/value pairs to pass to the compiler.
	 * @param ProgramType Shader model target (e.g. "ps_5_0", "vs_5_0", "cs_5_0").
	 * @param Program Entry point function name (defaults to "main").
	 * @param bytecode If non-null, receives the compiled blob.
	 * @return The compiled shader object, or nullptr on failure. A failed compile is not retried until ClearShaderCompileFailures().
	 */
	ID3D11DeviceChild* CompileShader(const wchar_t* FilePath, const std::vector<std::pair<const char*, const char*>>& Defines, const char* ProgramType, const char* Program = "main", ID3DBlob** bytecode = nullptr);

	/**
	 * @brief Log a D3DCompile error/warning blob verbatim, if present.
	 *
	 * Every call site that invokes D3DCompile/D3DCompileFromFile directly (i.e. cannot
	 * go through CompileShader) should route its errorBlob here instead of hand-rolling
	 * its own filter, so shader-validation log capture sees the full, unfiltered text.
	 * @param ErrorBlob The blob returned by D3DCompile in its error-output parameter.
	 * @param Context A short identifier (e.g. file name) prefixed to the log line.
	 */
	void LogShaderCompileWarnings(ID3DBlob* ErrorBlob, const std::string& Context);

	/**
	 * @brief Allow previously failed CompileShader requests to compile again.
	 */
	void ClearShaderCompileFailures();

	/** @brief Counts ClearShaderCompileFailures calls; a change means failed compiles may now succeed. */
	std::uint64_t GetShaderCompileFailureGeneration();

	/** @brief True for supported float-sampled material formats with continuous alpha, including sRGB aliases; excludes BC1, integer and typeless formats. */
	bool SupportsMaterialAlpha(DXGI_FORMAT format);

	/**
	 * @brief Apply an alpha-blended highlight tint to a texture via CPU staging copy.
	 * @param texture The texture to tint.
	 * @param isHighlighted When false the function is a no-op.
	 * @param highlightColor RGBA colour to blend, each component in [0, 1].
	 */
	void ApplyHighlightTintToTexture(ID3D11Texture2D* texture, bool isHighlighted, const std::array<float, 4>& highlightColor = { 1.0f, 0.5f, 0.0f, 0.3f });

	/**
	 * @brief Create an RGBA overlay texture and its render target view.
	 * @param device The D3D11 device to use.
	 * @param width Texture width in pixels.
	 * @param height Texture height in pixels.
	 * @param outTex Receives the created texture.
	 * @param outRTV Receives the created render target view.
	 * @return S_OK on success, or an error HRESULT.
	 */
	HRESULT CreateOverlayTextureAndRTV(ID3D11Device* device, int width, int height, ID3D11Texture2D** outTex, ID3D11RenderTargetView** outRTV);

	/**
	 * @brief Release and null each listed shader com_ptr in one call.
	 *
	 * Prefer this over hand-rolling `for (auto ptr : ptrs) ...`: a loop over raw
	 * pointers-to-com_ptr silently no-ops if a call site forgets to dereference
	 * (it nulls the loop variable, not the shader). Passing references here
	 * makes that mistake a compile error instead.
	 * @param shaders Shader com_ptr members to clear, e.g. `Util::ClearShaders<ID3D11ComputeShader>({ myCS, otherCS })`.
	 */
	template <typename T>
	void ClearShaders(std::initializer_list<std::reference_wrapper<winrt::com_ptr<T>>> shaders)
	{
		for (auto& shader : shaders)
			shader.get() = nullptr;
	}

	/** @brief Release a raw D3D11 COM pointer if non-null, then null it. */
	template <typename T>
	inline void SafeRelease(T*& ptr)
	{
		if (ptr) {
			ptr->Release();
			ptr = nullptr;
		}
	}

	/** @brief SafeRelease every element of a fixed-size array of raw D3D11 COM pointers. */
	template <typename T, size_t N>
	inline void SafeReleaseArray(T* (&arr)[N])
	{
		for (size_t i = 0; i < N; ++i)
			SafeRelease(arr[i]);
	}

	// VR-aware counts for render targets
	inline int GetRenderTargetCount()
	{
		return globals::game::isVR ? RE::RENDER_TARGETS::kVRTOTAL : RE::RENDER_TARGETS::kTOTAL;
	}

	inline int GetDepthStencilCount()
	{
		return globals::game::isVR ? RE::RENDER_TARGETS_DEPTHSTENCIL::kVRTOTAL : RE::RENDER_TARGETS_DEPTHSTENCIL::kTOTAL;
	}

	/**
	 * @brief Save a GPU texture to a DDS file on disk.
	 * @param device The D3D11 device.
	 * @param context The immediate device context used for staging.
	 * @param path Destination file path (parent directories are created if needed).
	 * @param tex The texture to save.
	 * @return S_OK on success, or an error HRESULT.
	 */
	HRESULT SaveTextureToFile(ID3D11Device* device, ID3D11DeviceContext* context, const std::filesystem::path& path, ID3D11Texture2D* tex);

	/**
	 * @brief Reads a GPU buffer back through a staging copy, waiting for the GPU.
	 * @param name Debug name for the staging resource.
	 * @return The buffer's bytes, or none when a step failed.
	 */
	[[nodiscard]] std::vector<uint8_t> ReadBuffer(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Buffer* buffer, const char* name);

	/**
	 * @brief Read a GPU buffer back through a staging copy and write its bytes to a file.
	 * @param device The D3D11 device.
	 * @param context The immediate device context used for staging.
	 * @param path Destination file path.
	 * @param buffer The buffer to dump.
	 * @param name Debug name for the staging resource.
	 * @return True when the copy and write both succeeded.
	 */
	bool SaveBufferToFile(ID3D11Device* device, ID3D11DeviceContext* context, const std::filesystem::path& path, ID3D11Buffer* buffer, const char* name);

	/**
	 * @brief Load a DDS texture from disk and create a texture with its SRV.
	 * @param device The D3D11 device.
	 * @param path Path to the DDS file.
	 * @param outTex Receives the loaded texture.
	 * @param outSRV Receives the shader resource view for the texture.
	 * @return S_OK on success, or an error HRESULT.
	 */
	HRESULT LoadTextureFromFile(ID3D11Device* device, const std::filesystem::path& path, ID3D11Texture2D** outTex, ID3D11ShaderResourceView** outSRV);
	/** @brief Decodes a Data-relative DDS through the engine's loose-file and archive resource system. */
	HRESULT LoadDDSImageFromResource(const char* filename, DirectX::ScratchImage& image);
	/** @brief Loads an R8 or BC4 DDS into a CPU height map, clearing the destination on failure. */
	bool LoadR8HeightMapFromDDS(const std::filesystem::path& path, HeightMap& map);
	/** @brief Creates a named immutable 1x1 R32_FLOAT texture and shader resource view. */
	winrt::com_ptr<ID3D11ShaderResourceView> CreateConstantFloatTexture(ID3D11Device* device, float value, const char* name);

	/**
	 * @brief Get the current scene depth SRV, preferring terrain-blended depth when active.
	 *
	 * The caller does NOT own the returned pointer.
	 *
	 * Returns prepass depth until Deferred::DeferredPasses copies the finished opaque
	 * depth, and that final depth for the rest of the frame.
	 * @param prefer16bit When true, returns the Terrain Blending R16_UNORM texture during
	 *        the prepass phase; ignored once the final depth is available.
	 * @return The depth SRV, or nullptr if unavailable.
	 */
	ID3D11ShaderResourceView* GetCurrentSceneDepthSRV(bool prefer16bit = false);

	/** @brief SRV format that reads a typeless depth resource as a colour, or empty when the format needs no remap. */
	constexpr std::optional<DXGI_FORMAT> GetDepthViewFormat(DXGI_FORMAT a_format)
	{
		switch (a_format) {
		case DXGI_FORMAT_R24G8_TYPELESS:
			return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
		case DXGI_FORMAT_R32G8X24_TYPELESS:
			return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
		case DXGI_FORMAT_R32_TYPELESS:
			return DXGI_FORMAT_R32_FLOAT;
		case DXGI_FORMAT_R16_TYPELESS:
			return DXGI_FORMAT_R16_UNORM;
		default:
			return std::nullopt;
		}
	}

	/**
	 * @brief RAII guard that snapshots the D3D11 pipeline state a fullscreen
	 * draw pass clobbers and restores+Releases it on scope exit.
	 *
	 * Covers OM (RTV/DSV, blend, depth-stencil), RS (state, viewports),
	 * the VS/PS/GS/HS/DS shaders, IA (input layout, vertex/index buffers,
	 * topology), PS samplers, PS SRVs t0..t15, and all PS and VS constant buffers b0..b13
	 * (with their firstConstant/numConstants windows when ID3D11DeviceContext1 is available).
	 * The destructor nulls the saved PS SRV range before restoring to break any SRV-vs-RTV
	 * hazard left by the wrapped pass. Construct it, set up + issue the pass,
	 * then let it go out of scope.
	 */
	struct FullscreenPassScope
	{
		explicit FullscreenPassScope(ID3D11DeviceContext* a_context);
		~FullscreenPassScope();
		FullscreenPassScope(const FullscreenPassScope&) = delete;
		FullscreenPassScope& operator=(const FullscreenPassScope&) = delete;

	private:
		ID3D11DeviceContext* ctx = nullptr;
		ID3D11RenderTargetView* savedRTV[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
		ID3D11DepthStencilView* savedDSV = nullptr;
		UINT numVP = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
		D3D11_VIEWPORT savedVP[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
		ID3D11BlendState* savedBlend = nullptr;
		FLOAT savedBlendFactor[4] = {};
		UINT savedSampleMask = 0;
		ID3D11DepthStencilState* savedDSState = nullptr;
		UINT savedStencilRef = 0;
		ID3D11VertexShader* savedVS = nullptr;
		ID3D11PixelShader* savedPS = nullptr;
		ID3D11GeometryShader* savedGS = nullptr;
		ID3D11HullShader* savedHS = nullptr;
		ID3D11DomainShader* savedDS = nullptr;
		ID3D11RasterizerState* savedRS = nullptr;
		static constexpr UINT kPSSRVCount = 16;
		static constexpr UINT kCBCount = D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT;
		ID3D11SamplerState* savedPSSamplers[D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT] = {};
		ID3D11ShaderResourceView* savedPSSRVs[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT] = {};
		ID3D11Buffer* savedPSCBs[kCBCount] = {};
		ID3D11Buffer* savedVSCBs[kCBCount] = {};
		UINT psFirstConstant[kCBCount] = {};
		UINT psNumConstants[kCBCount] = {};
		UINT vsFirstConstant[kCBCount] = {};
		UINT vsNumConstants[kCBCount] = {};
		ID3D11DeviceContext1* ctx1 = nullptr;
		ID3D11InputLayout* savedIL = nullptr;
		ID3D11Buffer* savedVB[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT] = {};
		UINT savedVBStride[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT] = {};
		UINT savedVBOffset[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT] = {};
		ID3D11Buffer* savedIB = nullptr;
		DXGI_FORMAT savedIBFormat = DXGI_FORMAT_UNKNOWN;
		UINT savedIBOffset = 0;
		D3D11_PRIMITIVE_TOPOLOGY savedTopology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
	};
}  // namespace Util
