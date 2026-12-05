#pragma once

#include "DX12TaskScheduler.h"
#include "NativeAlphaCoverageData.h"
#include "SystemMemoryBudget.h"
#include "RE/B/BSLightingShaderMaterialBase.h"
#include "RE/B/BSResourceNiBinaryStream.h"
#include "RE/B/BSTextureSet.h"
#include "RE/N/NiAlphaProperty.h"
#include "RE/N/NiSourceTexture.h"
#include "RE/V/VertexDesc.h"
#include <DirectXTex.h>
#include <directx/d3d12.h>
#include <DirectXPackedVector.h>
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace DX12Native
{
	inline std::optional<AlphaMaterial> CaptureAlphaMaterial(const RE::NiAlphaProperty& alpha,
		const RE::BSLightingShaderMaterialBase& material)
	{
		if (!alpha.GetAlphaTesting() || material.diffuseRenderTargetSourceIndex >= 0)
			return std::nullopt;
		AlphaMaterial result;
		if (material.diffuseTexture)
			result.path = material.diffuseTexture->name.c_str();
		if (result.path.empty()) {
			const auto textures = material.GetTextureSet();
			if (textures) {
				if (const auto* path = textures->GetTexturePath(static_cast<RE::BSTextureSet::Texture>(0)))
					result.path = path;
			}
		}
		std::ranges::replace(result.path, '/', '\\');
		std::ranges::transform(result.path, result.path.begin(), [](unsigned char ch) { return char(std::tolower(ch)); });
		if (result.path.starts_with("data\\"))
			result.path.erase(0, 5);
		if (result.path.empty() || result.path.find("..") != std::string::npos ||
			result.path.find(':') != std::string::npos || result.path.front() == '\\')
			return std::nullopt;
		if (!result.path.starts_with("textures\\"))
			result.path.insert(0, "textures\\");
		result.scaleU = material.texCoordScale[0].x;
		result.scaleV = material.texCoordScale[0].y;
		result.offsetU = material.texCoordOffset[0].x;
		result.offsetV = material.texCoordOffset[0].y;
		result.materialAlpha = material.materialAlpha;
		result.threshold = float(alpha.alphaThreshold) / 255.0f;
		result.comparison = (uint32_t(alpha.alphaFlags) >> 10u) & 7u;
		result.clampMode = uint32_t(material.textureClampMode) & 3u;
		if (!std::isfinite(result.scaleU) || !std::isfinite(result.scaleV) || !std::isfinite(result.offsetU) ||
			!std::isfinite(result.offsetV) || !std::isfinite(result.materialAlpha))
			return std::nullopt;
		return result;
	}

	inline AlphaVertexLayout CaptureAlphaLayout(RE::BSGraphics::VertexDesc desc)
	{
		using Vertex = RE::BSGraphics::Vertex;
		return { desc.GetSize(), desc.GetAttributeOffset(Vertex::VA_TEXCOORD0), desc.GetAttributeOffset(Vertex::VA_COLOR),
			desc.HasFlag(Vertex::VF_UV), desc.HasFlag(Vertex::VF_COLORS) };
	}

	inline bool DecodeAlphaVertices(const uint8_t* raw, uint32_t count, AlphaVertexLayout layout,
		const AlphaMaterial& material, std::vector<AlphaVertex>& out)
	{
		const auto [stride, uv, color, hasUV, hasColor] = layout;
		if (!raw || !count || !hasUV || stride < 4u || stride > 256u ||
			uv > stride - 4u || (hasColor && color > stride - 4u))
			return false;
		out.resize(count);
		for (uint32_t i = 0; i < count; ++i) {
			const auto* data = raw + size_t(i) * stride;
			std::array<uint16_t, 2> packed{};
			std::memcpy(packed.data(), data + uv, sizeof(packed));
			auto& v = out[i];
			v = { DirectX::PackedVector::XMConvertHalfToFloat(packed[0]) * material.scaleU + material.offsetU,
				DirectX::PackedVector::XMConvertHalfToFloat(packed[1]) * material.scaleV + material.offsetV,
				hasColor ? float(data[color + 3u]) / 255.0f : 1.0f };
			if (!std::isfinite(v.u) || !std::isfinite(v.v))
				return false;
		}
		return true;
	}

	inline bool DecodeAlphaVertices(const uint8_t* raw, uint32_t count, RE::BSGraphics::VertexDesc desc,
		const AlphaMaterial& material, std::vector<AlphaVertex>& out)
	{
		return DecodeAlphaVertices(raw, count, CaptureAlphaLayout(desc), material, out);
	}

	// Only the native pool performs asset IO and DDS expansion; no engine material survives capture.
	class AlphaTextureCache
	{
		using Clock = std::chrono::steady_clock;
		struct Entry
		{
			std::shared_ptr<const AlphaImage> image;
			Clock::time_point lastUse = Clock::now();
			bool pending = false;
		};
		struct State
		{
			std::mutex mutex;
			std::unordered_map<std::string, std::shared_ptr<Entry>> entries;
			uint64_t bytes = 0;
			uint32_t pending = 0;
		};
		std::shared_ptr<State> state = std::make_shared<State>();

		static std::shared_ptr<const AlphaImage> Load(const std::string& path)
		{
			RE::BSResourceNiBinaryStream stream(path);
			if (!stream.good() || !stream.stream || !stream.stream->totalSize ||
				stream.stream->totalSize > kAlphaMaxAssetBytes || !DX12::HasAvailableSystemMemory(8u * kAlphaMaxAssetBytes))
				return {};
			std::vector<uint8_t> bytes(stream.stream->totalSize);
			if (!stream.read(reinterpret_cast<char*>(bytes.data()), static_cast<uint32_t>(bytes.size())))
				return {};
			DirectX::TexMetadata meta{};
			if (FAILED(DirectX::GetMetadataFromDDSMemory(bytes.data(), bytes.size(), DirectX::DDS_FLAGS_NONE, meta)) ||
				meta.dimension != DirectX::TEX_DIMENSION_TEXTURE2D || meta.arraySize != 1 || meta.IsCubemap() ||
				!meta.width || !meta.height || meta.width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
				meta.height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || meta.width * meta.height > kAlphaMaxAssetBytes)
				return {};
			DirectX::ScratchImage source, converted;
			if (FAILED(DirectX::LoadFromDDSMemory(bytes.data(), bytes.size(), DirectX::DDS_FLAGS_NONE, nullptr, source)))
				return {};
			source.OverrideFormat(DirectX::MakeLinear(meta.format));
			const auto* top = source.GetImage(0, 0, 0);
			if (!top)
				return {};
			if (top->format != DXGI_FORMAT_R8G8B8A8_UNORM) {
				const HRESULT hr = DirectX::IsCompressed(top->format) ?
					DirectX::Decompress(*top, DXGI_FORMAT_R8G8B8A8_UNORM, converted) :
					DirectX::Convert(*top, DXGI_FORMAT_R8G8B8A8_UNORM, DirectX::TEX_FILTER_DEFAULT, 0.5f, converted);
				if (FAILED(hr))
					return {};
				top = converted.GetImage(0, 0, 0);
				if (!top)
					return {};
			}
			auto image = std::make_shared<AlphaImage>();
			image->width = uint32_t(top->width);
			image->height = uint32_t(top->height);
			const size_t count = size_t(image->width) * image->height;
			image->words.resize((count + 3u) / 4u);
			for (uint32_t y = 0; y < image->height; ++y) {
				const auto* row = top->pixels + size_t(y) * top->rowPitch;
				for (uint32_t x = 0; x < image->width; ++x) {
					const size_t i = size_t(y) * image->width + x;
					image->words[i / 4u] |= uint32_t(row[size_t(x) * 4u + 3u]) << ((i & 3u) * 8u);
				}
			}
			const std::array<uint32_t, 2> dimensions{ image->width, image->height };
			image->fingerprint = Util::ContentHash::CombineHashes(Util::ContentHash::HashBytes(dimensions.data(), sizeof(dimensions)),
				Util::ContentHash::HashBytes(image->words.data(), image->words.size() * sizeof(uint32_t)));
			return image;
		}

		static bool EvictOne(State& cache, const Entry* protectedEntry = nullptr)
		{
			auto victim = cache.entries.end();
			for (auto it = cache.entries.begin(); it != cache.entries.end(); ++it) {
				const auto& e = it->second;
				if (e.get() == protectedEntry || e->pending || (e->image && e->image.use_count() > 1))
					continue;
				if (victim == cache.entries.end() || e->lastUse < victim->second->lastUse)
					victim = it;
			}
			if (victim == cache.entries.end())
				return false;
			if (victim->second->image)
				cache.bytes -= victim->second->image->words.size() * sizeof(uint32_t);
			cache.entries.erase(victim);
			return true;
		}

		static std::shared_ptr<const AlphaImage> Complete(const std::shared_ptr<State>& cache,
			const std::shared_ptr<Entry>& entry, std::shared_ptr<const AlphaImage> image)
		{
			std::scoped_lock lock(cache->mutex);
			--cache->pending;
			entry->pending = false;
			entry->lastUse = Clock::now();
			if (!image)
				return {};
			const auto bytes = image->words.size() * sizeof(uint32_t);
			while (cache->bytes + bytes > kAlphaCacheBytes && EvictOne(*cache, entry.get())) {}
			if (cache->bytes + bytes > kAlphaCacheBytes)
				return {};
			cache->bytes += bytes;
			entry->image = std::move(image);
			return entry->image;
		}

		std::shared_ptr<Entry> Begin(const std::string& path, std::shared_ptr<const AlphaImage>& ready)
		{
			std::scoped_lock lock(state->mutex);
			const auto now = Clock::now();
			std::shared_ptr<Entry> entry;
			if (const auto found = state->entries.find(path); found != state->entries.end()) {
				entry = found->second;
				if (entry->image) {
					entry->lastUse = now;
					ready = entry->image;
					return {};
				}
				if (entry->pending || now - entry->lastUse < std::chrono::seconds(5))
					return {};
			}
			if (state->pending >= 2u)
				return {};
			if (!entry) {
				if (state->entries.size() >= 512u && !EvictOne(*state))
					return {};
				entry = std::make_shared<Entry>();
				state->entries.emplace(path, entry);
			}
			entry->lastUse = now;
			entry->pending = true;
			++state->pending;
			return entry;
		}

	public:
		static AlphaTextureCache& Shared()
		{
			static AlphaTextureCache cache;
			return cache;
		}

		std::shared_ptr<const AlphaImage> Request(const std::string& path)
		{
			std::shared_ptr<const AlphaImage> ready;
			const auto entry = Begin(path, ready);
			if (!entry)
				return ready;
			const auto cache = state;
			try {
				const auto scheduler = DX12::GetTaskScheduler();
				if (scheduler && scheduler->TrySubmit(DX12::TaskLane::SceneDecode, [cache, entry, path] {
					std::shared_ptr<const AlphaImage> image;
					try { image = Load(path); } catch (...) {}
					Complete(cache, entry, std::move(image));
				}))
					return {};
			} catch (...) {}
			std::scoped_lock lock(cache->mutex);
			--cache->pending;
			entry->pending = false;
			cache->entries.erase(path);
			return {};
		}

		// Static conversion already runs on the pool; never wait for a queued child job.
		std::shared_ptr<const AlphaImage> ResolveOnWorker(const std::string& path)
		{
			std::shared_ptr<const AlphaImage> ready;
			const auto entry = Begin(path, ready);
			if (!entry)
				return ready;
			try { ready = Load(path); } catch (...) {}
			return Complete(state, entry, std::move(ready));
		}
	};

	inline std::shared_ptr<const AlphaGeometry> BuildAlphaGeometry(const uint8_t* raw, uint32_t count,
		AlphaVertexLayout layout, const AlphaMaterial& material, std::shared_ptr<const AlphaImage> image)
	{
		if (!image)
			return {};
		auto result = std::make_shared<AlphaGeometry>();
		result->material = material;
		result->image = std::move(image);
		if (!DecodeAlphaVertices(raw, count, layout, material, result->vertices))
			return {};
		result->key = AlphaGeometryKey(*result);
		return result;
	}
}
