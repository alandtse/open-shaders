#include "Flowmap.h"

#include "FlowmapCacheSelection.h"
#include "FlowmapLayout.h"
#include "LoadWatchdog.h"
#include "Utils/D3D.h"
#include "Utils/FileSystem.h"
#include "Utils/Format.h"
#include "WaterCache.h"
#include <DDSTextureLoader.h>
#include <DirectXTex.h>

bool Flowmap::TryGetFlowmap(RE::NiPointer<RE::NiSourceTexture>& outFlowmapTex) const
{
	if (!flowmapTex || !flowmapTex->rendererTexture || !flowmapTex->rendererTexture->texture || !flowmapTex->rendererTexture->resourceView)
		return false;

	outFlowmapTex = this->flowmapTex;
	return true;
}

namespace
{
	constexpr auto kMaxCellRadius = WaterCache::kMaxWorldspaceCells / 2;

	std::filesystem::path FlowmapDirectory()
	{
		return Util::PathHelpers::GetDataPath() / "textures" / "water" / "flowmaps";
	}

	std::vector<std::filesystem::path> CachedFlowmaps()
	{
		std::vector<std::filesystem::path> files;
		std::error_code ec;
		for (std::filesystem::directory_iterator it(FlowmapDirectory(), ec), end; !ec && it != end; it.increment(ec)) {
			if (it->is_regular_file(ec) && WaterFlowmapLayout::ParseFilename(Util::PathHelpers::ToUtf8(it->path().filename()), kMaxCellRadius))
				files.push_back(it->path());
		}
		if (ec) {
			logger::warn("[Unified Water] [Flowmap] Cannot enumerate cached flowmaps: {}", ec.message());
			files.clear();
		}
		return files;
	}

	bool SaveSelection(uint64_t cacheIdentity, const std::filesystem::path& file)
	{
		return Util::FileHelpers::WriteJsonAtomically(Util::PathHelpers::GetCommunityShaderPath() / "UWFlowmap.json",
			WaterFlowmapCacheSelection::Create(cacheIdentity, file.filename().string()), 2, "Unified Water flowmap selection");
	}
}

bool Flowmap::LoadOrGenerateFlowmap(uint64_t cacheIdentity, bool useMips)
{
	const auto path = Util::PathHelpers::GetCommunityShaderPath() / "UWFlowmap.json";
	std::error_code ec;
	if (std::filesystem::exists(path, ec)) {
		if (const auto document = Util::FileHelpers::ReadJsonFile(path, "Unified Water flowmap selection", WaterFlowmapCacheSelection::MaxFileBytes)) {
			const auto selected = WaterFlowmapCacheSelection::Read(*document, cacheIdentity);
			if (selected && LoadFlowmap(FlowmapDirectory() / *selected))
				return true;
		}
	} else if (!ec) {
		const auto files = CachedFlowmaps();
		if (files.size() == 1 && LoadFlowmap(files.front())) {
			SaveSelection(cacheIdentity, files.front());
			return true;
		}
	}
	logger::info("[Unified Water] [Flowmap] No usable cache for this load order, regenerating");
	return RegenerateAndLoadFlowmap(cacheIdentity, useMips);
}

bool Flowmap::RegenerateAndLoadFlowmap(uint64_t cacheIdentity, bool useMips)
{
	std::filesystem::path generated;
	if (!GenerateFlowmap(useMips, generated) || !LoadFlowmap(generated)) {
		logger::error("[Unified Water] [Flowmap] Failed to replace flowmap");
		return false;
	}

	if (SaveSelection(cacheIdentity, generated)) {
		LoadWatchdog::SetStep("clearing old flowmaps", "file access to Data\\textures\\water\\flowmaps is blocked (mod manager virtual file system or antivirus)");
		// A virtual file system may list the generated file with different letter case.
		const auto generatedName = Util::ToLower(Util::PathHelpers::ToUtf8(generated.filename()));
		for (const auto& file : CachedFlowmaps()) {
			if (Util::ToLower(Util::PathHelpers::ToUtf8(file.filename())) == generatedName)
				continue;
			std::error_code ec;
			std::filesystem::remove(file, ec);
			if (ec)
				logger::warn("[Unified Water] [Flowmap] Failed to remove '{}': {}", Util::PathHelpers::ToUtf8(file), ec.message());
		}
	}
	return true;
}

bool Flowmap::LoadFlowmap(const std::filesystem::path& file)
{
	using namespace WaterFlowmapLayout;
	const auto layout = ParseFilename(Util::PathHelpers::ToUtf8(file.filename()), kMaxCellRadius);
	if (!layout) {
		logger::error("[Unified Water] [Flowmap] Invalid file name '{}'", Util::PathHelpers::ToUtf8(file));
		return false;
	}

	DirectX::TexMetadata meta{};
	if (FAILED(DirectX::GetMetadataFromDDSFile(file.c_str(), DirectX::DDS_FLAGS_NONE, meta)) ||
		meta.dimension != DirectX::TEX_DIMENSION_TEXTURE2D || meta.arraySize != 1 || meta.IsCubemap() ||
		meta.width != layout->width * TexelsPerCell || meta.height != layout->height * TexelsPerCell ||
		meta.format != DXGI_FORMAT_B8G8R8A8_UNORM || meta.mipLevels == 0 || meta.mipLevels > MipCount) {
		logger::error("[Unified Water] [Flowmap] DDS header does not match a {}x{} cell flowmap: {}", layout->width, layout->height, Util::PathHelpers::ToUtf8(file));
		return false;
	}

	auto path = std::format(R"(textures\water\flowmaps\{})", file.filename().string());
	LoadWatchdog::SetStep("loading the flowmap texture", "the game's texture loader is blocked or the flowmap file is unreadable");
	RE::NiPointer<RE::NiTexture> tex;
	RE::BSShaderManager::GetTexture(path.c_str(), true, tex, false);
	if (!tex || tex->GetRTTI() != globals::rtti::NiSourceTextureRTTI.get()) {
		logger::error("[Unified Water] [Flowmap] Failed to load flowmap from {}", path);
		return false;
	}

	auto* sourceTex = static_cast<RE::NiSourceTexture*>(tex.get());
	const auto* resource = sourceTex->rendererTexture;
	if (!resource || !resource->texture || !resource->resourceView) {
		logger::error("[Unified Water] [Flowmap] Flowmap texture or view invalid: {}", path);
		return false;
	}

	auto* texture = Util::AsReal(resource->texture);
	D3D11_RESOURCE_DIMENSION type{};
	texture->GetType(&type);
	if (type != D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
		logger::error("[Unified Water] [Flowmap] Resource is not a 2D texture: {}", path);
		return false;
	}

	D3D11_TEXTURE2D_DESC desc{};
	static_cast<ID3D11Texture2D*>(texture)->GetDesc(&desc);
	D3D11_SHADER_RESOURCE_VIEW_DESC view{};
	Util::AsReal(resource->resourceView)->GetDesc(&view);
	if (!MatchesTexture(desc.Width, desc.Height, layout->width, layout->height) ||
		desc.ArraySize != 1 || desc.SampleDesc.Count != 1 || view.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D ||
		view.Format != DXGI_FORMAT_B8G8R8A8_UNORM || view.Texture2D.MostDetailedMip >= desc.MipLevels) {
		logger::error("[Unified Water] [Flowmap] Loaded texture or view does not match the {}x{} cell flowmap: {} ({}x{}, format {})", layout->width, layout->height, path, desc.Width, desc.Height, static_cast<uint32_t>(view.Format));
		return false;
	}

	flowmapTex = RE::NiPointer(sourceTex);
	width = layout->width;
	height = layout->height;
	offsetX = layout->offsetX;
	offsetY = layout->offsetY;
	invWidth = 1.0f / static_cast<float>(width);
	invHeight = 1.0f / static_cast<float>(height);
	logger::debug("[Unified Water] [Flowmap] Flowmap loaded from {}", Util::PathHelpers::ToUtf8(file));
	return true;
}

bool Flowmap::GenerateFlowmap(bool useMips, std::filesystem::path& generatedPath)
{
	using namespace WaterFlowmapLayout;
	static_assert(MaxCells * TexelsPerCell == D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION);
	const auto t0 = std::chrono::steady_clock::now();

	auto dvc = globals::d3d::device;
	auto ctx = globals::d3d::context;
	const auto renderer = globals::game::renderer;
	if (!dvc || !ctx || !renderer) {
		logger::error("[Unified Water] [Flowmap] D3D device/context not available");
		return false;
	}

	winrt::com_ptr<ID3D11DeviceContext> deferredCtx;
	if (FAILED(dvc->CreateDeferredContext(0, deferredCtx.put()))) {
		logger::error("[Unified Water] [Flowmap] Failed to create deferred context");
		return false;
	}

	const auto tamriel = RE::TESForm::LookupByEditorID<RE::TESWorldSpace>("Tamriel");
	if (!tamriel) {
		logger::error("[Unified Water] [Flowmap] Failed to load Tamriel WorldSpace");
		return false;
	}

	int32_t worldMinX, worldMinY, worldMaxX, worldMaxY;
	Util::WorldToCell(tamriel->minimumCoords, worldMinX, worldMinY);
	Util::WorldToCell(tamriel->maximumCoords, worldMaxX, worldMaxY);
	worldMaxX -= 1;
	worldMaxY -= 1;

	// Every cell in the bounds is probed for a flow file, so absurd bounds would never finish
	if (worldMinX < -kMaxCellRadius || worldMinY < -kMaxCellRadius || worldMaxX > kMaxCellRadius || worldMaxY > kMaxCellRadius) {
		logger::warn("[Unified Water] [Flowmap] Tamriel bounds ({},{} to {},{} cells) are implausible, a plugin edits them; clamping to +-{}",
			worldMinX, worldMinY, worldMaxX, worldMaxY, kMaxCellRadius);
		worldMinX = std::max(worldMinX, -kMaxCellRadius);
		worldMinY = std::max(worldMinY, -kMaxCellRadius);
		worldMaxX = std::min(worldMaxX, kMaxCellRadius);
		worldMaxY = std::min(worldMaxY, kMaxCellRadius);
	}

	struct FlowCell
	{
		int32_t x;
		int32_t y;
		winrt::com_ptr<ID3D11Texture2D> tex;
	};

	int32_t mapMinX = INT_MAX;
	int32_t mapMinY = INT_MAX;
	int32_t mapMaxX = INT_MIN;
	int32_t mapMaxY = INT_MIN;

	auto cells = std::vector<FlowCell>();
	cells.reserve(1024);

	LoadWatchdog::SetStep("reading flow textures", "a plugin widens Tamriel's bounds (see the clamping warning), or a Textures\\Water\\skyrim.esm flow texture can't be read");

	{
		for (auto y = worldMinY; y < worldMaxY; ++y) {
			for (auto x = worldMinX; x < worldMaxX; ++x) {
				auto path = std::format(R"(Textures\Water\skyrim.esm\flow.{}.{}.dds)", x, y);
				auto stream = RE::BSResourceNiBinaryStream(path);

				if (!stream.good())
					continue;

				const auto size = stream.stream->totalSize;
				if (!size || size > MaxSourceFileBytes) {
					logger::warn("[Unified Water] [Flowmap] Invalid DDS size at {},{}", x, y);
					continue;
				}
				std::vector<uint8_t> buffer(size);
				DirectX::TexMetadata meta{};
				if (!stream.read(buffer.data(), size) ||
					FAILED(DirectX::GetMetadataFromDDSMemory(buffer.data(), size, DirectX::DDS_FLAGS_NONE, meta)) ||
					meta.dimension != DirectX::TEX_DIMENSION_TEXTURE2D || meta.IsCubemap() ||
					!ValidSourceLayout(meta.width, meta.height, meta.depth, meta.arraySize, meta.mipLevels, useMips)) {
					logger::warn("[Unified Water] [Flowmap] Invalid single-cell DDS at {},{}", x, y);
					continue;
				}
				DirectX::ScratchImage src;
				auto hr = DirectX::LoadFromDDSMemory(buffer.data(), size, DirectX::DDS_FLAGS_NONE, nullptr, src);
				if (FAILED(hr)) {
					logger::warn("[Unified Water] [Flowmap] Flow texture at {},{} failed to load", x, y);
					continue;
				}

				DirectX::ScratchImage conv;
				if (DirectX::IsCompressed(meta.format)) {
					hr = DirectX::Decompress(src.GetImages(), src.GetImageCount(), src.GetMetadata(), DXGI_FORMAT_B8G8R8A8_UNORM, conv);
					if (FAILED(hr)) {
						logger::warn("[Unified Water] [Flowmap] Flow texture at {},{} failed to decompress", x, y);
						continue;
					}
				} else if (meta.format != DXGI_FORMAT_B8G8R8A8_UNORM) {
					hr = DirectX::Convert(src.GetImages(), src.GetImageCount(), src.GetMetadata(), DXGI_FORMAT_B8G8R8A8_UNORM, DirectX::TEX_FILTER_DEFAULT, 0.0f, conv);
					if (FAILED(hr)) {
						logger::warn("[Unified Water] [Flowmap] Flow texture at {},{} failed to convert to the correct format", x, y);
						continue;
					}
				} else {
					conv = std::move(src);
				}

				winrt::com_ptr<ID3D11Resource> res;
				hr = DirectX::CreateTexture(dvc, conv.GetImages(), conv.GetImageCount(), conv.GetMetadata(), res.put());
				if (FAILED(hr) || !res) {
					logger::warn("[Unified Water] [Flowmap] Flow texture at {},{} creation failed", x, y);
					continue;
				}

				winrt::com_ptr<ID3D11Texture2D> tex;
				hr = res->QueryInterface(IID_PPV_ARGS(tex.put()));
				if (FAILED(hr)) {
					logger::warn("[Unified Water] [Flowmap] Flow texture at {},{} is not a Texture2D", x, y);
					continue;
				}

				D3D11_TEXTURE2D_DESC d{};
				tex->GetDesc(&d);
				if (!ValidSourceLayout(d.Width, d.Height, 1, d.ArraySize, d.MipLevels, useMips) || d.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
					logger::warn("[Unified Water] [Flowmap] Flow texture at {},{} is invalid", x, y);
					continue;
				}

				Util::SetResourceName(tex.get(), "UnifiedWater::FlowCell");
				mapMinX = std::min(mapMinX, x);
				mapMinY = std::min(mapMinY, y);
				mapMaxX = std::max(mapMaxX, x);
				mapMaxY = std::max(mapMaxY, y);

				cells.emplace_back(FlowCell{ x, y, tex });
			}
		}
	}

	if (cells.empty()) {
		logger::error("[Unified Water] [Flowmap] No source flow textures found");
		return false;
	}

	const auto width = mapMaxX - mapMinX + 1;
	const auto height = mapMaxY - mapMinY + 1;
	if (!ValidCells(width, height)) {
		logger::error("[Unified Water] [Flowmap] Atlas exceeds D3D11 limits ({}x{} cells)", width, height);
		return false;
	}
	const auto offsetX = -mapMinX;
	const auto offsetY = -mapMinY;

	logger::debug("[Unified Water] [Flowmap] Loaded {} flow textures, creating a {}x{} flow map...", cells.size(), width, height);

	D3D11_TEXTURE2D_DESC desc{};
	desc.Width = width * TexelsPerCell;
	desc.Height = height * TexelsPerCell;
	desc.MipLevels = useMips ? MipCount : 1u;
	desc.ArraySize = 1;
	desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
	desc.SampleDesc = { 1, 0 };
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	desc.MiscFlags = 0;

	winrt::com_ptr<ID3D11Texture2D> flowmap;
	if (FAILED(dvc->CreateTexture2D(&desc, nullptr, flowmap.put()))) {
		logger::error("[Unified Water] [Flowmap] Failed to create texture");
		return false;
	}
	Util::SetResourceName(flowmap.get(), "UnifiedWater::Flowmap");

	for (const auto& [x, y, flowTex] : cells) {
		D3D11_TEXTURE2D_DESC srcDesc{};
		flowTex->GetDesc(&srcDesc);

		const UINT sx = static_cast<UINT>(x + offsetX);
		const UINT sy = static_cast<UINT>(y + offsetY);
		const UINT dstX0 = sx * TexelsPerCell;

		for (UINT mipLevel = 0; mipLevel < desc.MipLevels; ++mipLevel) {
			const UINT srcSub = D3D11CalcSubresource(mipLevel, 0, srcDesc.MipLevels);
			const UINT dstSub = D3D11CalcSubresource(mipLevel, 0, desc.MipLevels);
			const UINT tileSize = std::max(1u, TexelsPerCell >> mipLevel);
			const UINT flowmapHeight = std::max(1u, desc.Height >> mipLevel);
			const UINT dstX = dstX0 >> mipLevel;
			const UINT dstY = flowmapHeight - (sy + 1) * tileSize;

			deferredCtx->CopySubresourceRegion(flowmap.get(), dstSub, dstX, dstY, 0, flowTex.get(), srcSub, nullptr);
		}
	}

	winrt::com_ptr<ID3D11CommandList> commandList;
	if (deferredCtx && FAILED(deferredCtx->FinishCommandList(FALSE, commandList.put()))) {
		logger::error("[Unified Water] [Flowmap] FinishCommandList failed");
		return false;
	}

	{
		LoadWatchdog::SetStep("submitting the flowmap", "another plugin holds the engine's renderer lock (frame generation, overlays or capture tools)");
		{
			const Util::RendererLock lock(*renderer);
			ctx->ExecuteCommandList(commandList.get(), TRUE);
		}

		LoadWatchdog::SetStep("saving the flowmap", "GPU readback is not completing (driver or frame generation), or the file write is blocked");

		// A new path prevents the engine from returning the previous texture from its cache.
		const auto generation = static_cast<uint64_t>(t0.time_since_epoch().count());
		const auto path = FlowmapDirectory() / std::format(L"Tamriel-Flowmap.{}.{}.{}.{}.{:016X}.dds", width, height, offsetX, offsetY, generation);
		const auto hr = Util::SaveTextureToFile(dvc, ctx, path, flowmap.get());

		if (FAILED(hr)) {
			logger::error("[Unified Water] [Flowmap] Failed to save flowmap to {}: hr={:08X}", Util::PathHelpers::ToUtf8(path), static_cast<uint32_t>(hr));
			return false;
		}
		generatedPath = path;
	}

	const auto t1 = std::chrono::steady_clock::now();
	const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
	logger::info("[Unified Water] [Flowmap] Generated in {} ms", ms);

	return true;
}
