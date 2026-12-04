#pragma once

#include "NativeShadowMaterial.h"
#include "Globals.h"
#include "RE/B/BSGeometry.h"
#include "RE/B/BSLightingShaderMaterialBase.h"
#include "RE/B/BSLightingShaderProperty.h"
#include "RE/B/BSResourceNiBinaryStream.h"
#include "RE/B/BSTextureSet.h"
#include "RE/N/NiAlphaProperty.h"
#include "Utils/ClusteredLightGeometry.h"
#include <DirectXTex.h>
#include <DirectXPackedVector.h>
#include <cctype>
#include <cstring>
#include <mutex>
#include <optional>
#include <unordered_map>

namespace DX12Native::ReceiverGeometry
{
	inline std::optional<MaterialSource> CaptureMaterial(RE::BSGeometry& geometry, RE::BSGraphics::VertexDesc desc)
	{
		const auto& runtime = geometry.GetGeometryRuntimeData();
		const auto* property = runtime.shaderProperty.get();
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		if (!property || property->GetRTTI() != globals::rtti::BSLightingShaderPropertyRTTI.get() ||
			property->flags.any(Flag::kRefraction, Flag::kTempRefraction, Flag::kScreendoorAlphaFade,
				Flag::kDecal, Flag::kDynamicDecal, Flag::kTreeAnim))
			return std::nullopt;
		MaterialSource result;
		result.roomIdentity = reinterpret_cast<uintptr_t>(ClusteredLighting::GetParentRoomNode(&geometry));
		result.caster = true;
		result.material.kind = MaterialKind::Opaque;
		const auto* alpha = runtime.alphaProperty.get();
		if (!alpha)
			return result;
		if (alpha->GetAlphaBlending())
			return std::nullopt;
		if (!alpha->GetAlphaTesting())
			return result;
		if (property->flags.any(Flag::kGrayscaleToPaletteAlpha, Flag::kProjectedUV) || !property->material)
			return std::nullopt;
		const auto* material = static_cast<const RE::BSLightingShaderMaterialBase*>(property->material);
		if (!material->textureSet || !desc.HasFlag(RE::BSGraphics::Vertex::VF_UV))
			return std::nullopt;
		const char* path = material->textureSet->GetTexturePath(RE::BSTextureSet::Texture::kDiffuse);
		if (!path || !*path)
			return std::nullopt;
		result.opacityPath = path;
		std::ranges::transform(result.opacityPath, result.opacityPath.begin(), [](unsigned char c) {
			return c == '/' ? '\\' : char(std::tolower(c));
		});
		if (result.opacityPath.starts_with("data\\"))
			result.opacityPath.erase(0, 5);
		if (!result.opacityPath.starts_with("textures\\"))
			result.opacityPath.insert(0, "textures\\");
		if (!result.opacityPath.ends_with(".dds") || result.opacityPath.find("..") != std::string::npos ||
			result.opacityPath.find(':') != std::string::npos || result.opacityPath.size() > 260)
			return std::nullopt;
		result.material.kind = MaterialKind::AlphaTest;
		result.material.alpha = material->materialAlpha;
		result.material.threshold = float(alpha->alphaThreshold) / 255.0f;
		result.material.compare = (alpha->alphaFlags >> 10u) & 7u;
		result.material.vertexAlpha = property->flags.any(Flag::kVertexAlpha);
		// NIF clamp modes: clamp/clamp, clamp/wrap, wrap/clamp, wrap/wrap.
		const auto clamp = uint32_t(material->textureClampMode);
		if (clamp > 3u)
			return std::nullopt;
		result.material.clampU = (clamp & 2u) == 0u;
		result.material.clampV = (clamp & 1u) == 0u;
		result.material.uvTransform = { material->texCoordScale[0].x, material->texCoordScale[0].y,
			material->texCoordOffset[0].x, material->texCoordOffset[0].y };
		result.uvOffset = desc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_TEXCOORD0);
		if (result.material.vertexAlpha) {
			if (!desc.HasFlag(RE::BSGraphics::Vertex::VF_COLORS))
				return std::nullopt;
			result.colorOffset = desc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_COLOR);
		}
		if (!std::isfinite(result.material.alpha) || result.material.alpha < 0.0f || result.material.alpha > 1.0f ||
			!std::ranges::all_of(result.material.uvTransform, [](float v) { return std::isfinite(v); }))
			return std::nullopt;
		return result;
	}

	inline bool DecodeAttributes(const MaterialSource& material, const uint8_t* raw, uint32_t count,
		uint32_t stride, std::vector<std::array<float, 3>>& attributes)
	{
		attributes.clear();
		if (material.material.kind == MaterialKind::Opaque)
			return true;
		if (!raw || stride < 4 || material.uvOffset > stride - 4 ||
			(material.material.vertexAlpha && material.colorOffset > stride - 4))
			return false;
		attributes.reserve(count);
		for (uint32_t i = 0; i < count; ++i) {
			const auto* vertex = raw + size_t(i) * stride;
			uint16_t uv[2]{};
			std::memcpy(uv, vertex + material.uvOffset, sizeof(uv));
			const float u = DirectX::PackedVector::XMConvertHalfToFloat(uv[0]);
			const float v = DirectX::PackedVector::XMConvertHalfToFloat(uv[1]);
			if (!std::isfinite(u) || !std::isfinite(v))
				return false;
			const float a = material.material.vertexAlpha ? float(vertex[material.colorOffset + 3u]) / 255.0f : 1.0f;
			attributes.push_back({ u, v, a });
		}
		return true;
	}

	// Only native preparation workers may call this function. The game resource
	// manager resolves loose files and archives using the installed load order.
	inline std::shared_ptr<const OpacityTexture> LoadOpacity(const std::string& path)
	{
		struct Cache
		{
			std::mutex mutex;
			std::unordered_map<std::string, std::weak_ptr<const OpacityTexture>> entries;
		};
		static auto* cache = new Cache;
		{
			std::scoped_lock lock(cache->mutex);
			if (auto it = cache->entries.find(path); it != cache->entries.end())
				if (auto found = it->second.lock())
					return found;
		}
		RE::BSResourceNiBinaryStream stream(path);
		if (!stream.good() || !stream.stream)
			return {};
		const uint64_t bytes = stream.stream->totalSize;
		constexpr uint64_t maxSourceBytes = 128ull * 1024 * 1024;
		if (bytes < 128 || bytes > maxSourceBytes)
			return {};
		std::vector<uint8_t> source(size_t(bytes), 0);
		uint64_t read = 0;
		(void)stream.stream->DoRead(source.data(), bytes, read);
		if (read != bytes)
			return {};
		DirectX::ScratchImage image, decoded;
		DirectX::TexMetadata metadata{};
		if (FAILED(DirectX::LoadFromDDSMemory(source.data(), source.size(), DirectX::DDS_FLAGS_NONE, &metadata, image)) ||
			metadata.dimension != DirectX::TEX_DIMENSION_TEXTURE2D || metadata.arraySize != 1 ||
			!metadata.width || !metadata.height || metadata.width > 16384 || metadata.height > 16384)
			return {};
		const auto* mip = image.GetImage(0, 0, 0);
		if (!mip)
			return {};
		if (DirectX::IsCompressed(mip->format)) {
			if (FAILED(DirectX::Decompress(*mip, DXGI_FORMAT_R8G8B8A8_UNORM, decoded)))
				return {};
			mip = decoded.GetImage(0, 0, 0);
		} else if (mip->format != DXGI_FORMAT_R8G8B8A8_UNORM && mip->format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) {
			if (FAILED(DirectX::Convert(*mip, DXGI_FORMAT_R8G8B8A8_UNORM, DirectX::TEX_FILTER_DEFAULT, 0.5f, decoded)))
				return {};
			mip = decoded.GetImage(0, 0, 0);
		}
		if (!mip || !mip->pixels || mip->rowPitch < metadata.width * 4)
			return {};
		auto result = std::make_shared<OpacityTexture>();
		result->width = uint32_t(metadata.width);
		result->height = uint32_t(metadata.height);
		result->texels.resize(metadata.width * metadata.height);
		for (size_t y = 0; y < metadata.height; ++y)
			for (size_t x = 0; x < metadata.width; ++x)
				result->texels[y * metadata.width + x] = mip->pixels[y * mip->rowPitch + x * 4 + 3];
		{
			std::scoped_lock lock(cache->mutex);
			if (auto old = cache->entries[path].lock())
				return old;
			if (cache->entries.size() > 4096)
				std::erase_if(cache->entries, [](const auto& entry) { return entry.second.expired(); });
			cache->entries[path] = result;
		}
		return result;
	}

	inline std::shared_ptr<const Surface> ResolveSurface(const MaterialSource& material,
		const uint8_t* raw, uint32_t count, uint32_t stride)
	{
		auto result = std::make_shared<Surface>();
		result->material = material.material;
		result->roomIdentity = material.roomIdentity;
		result->caster = material.caster;
		if (!DecodeAttributes(material, raw, count, stride, result->attributes))
			return {};
		if (material.material.kind == MaterialKind::AlphaTest) {
			result->opacity = LoadOpacity(material.opacityPath);
			if (!result->opacity)
				return {};
		}
		return result;
	}
}
