#pragma once
#include "AlphaBakePolicy.h"
#include "DX12Resources.h"
#include "RE/B/BSResourceNiBinaryStream.h"
#include "SystemMemoryBudget.h"
#include <DirectXPackedVector.h>
#include <DirectXTex.h>
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <unordered_map>

namespace DX12
{
	/** @brief CPU-only coverage hierarchy that bounds bilinear alpha samples for conservative tessellation. */
	struct AlphaBakeImage
	{
		/** @brief One mip level of packed minimum and maximum alpha texels. */
		struct Level
		{
			uint32_t width, height;
			std::vector<uint16_t> range;
		};
		std::vector<Level> levels;

		/** @brief Merges two packed minimum and maximum alpha texels. */
		static uint16_t Merge(uint16_t a, uint16_t b)
		{
			return uint16_t(std::min(a & 255u, b & 255u) | (std::max(a >> 8u, b >> 8u) << 8u));
		}

		/** @brief Builds the mip hierarchy from the base texel range. */
		void BuildHierarchy()
		{
			while (levels.back().width > 1 || levels.back().height > 1) {
				const auto& prev = levels.back();
				Level next{ (prev.width + 1u) / 2u, (prev.height + 1u) / 2u, {} };
				PreparationMemoryReservation reservation(uint64_t(next.width) * next.height * sizeof(uint16_t));
				if (!reservation)
					throw PreparationMemoryDeferred{};
				next.range.resize(size_t(next.width) * next.height);
				for (uint32_t y = 0; y < next.height; ++y)
					for (uint32_t x = 0; x < next.width; ++x) {
						uint16_t value = prev.range[size_t(y * 2u) * prev.width + x * 2u];
						for (uint32_t dy = 0; dy < 2; ++dy)
							for (uint32_t dx = 0; dx < 2; ++dx)
								if (x * 2u + dx < prev.width && y * 2u + dy < prev.height)
									value = Merge(value, prev.range[size_t(y * 2u + dy) * prev.width + x * 2u + dx]);
						next.range[size_t(y) * next.width + x] = value;
					}
				levels.push_back(std::move(next));
			}
		}

		/** @brief Wraps or clamps a texel coordinate to an axis extent. */
		static int Address(int x, int n, bool wrap) { return wrap ? (x % n + n) % n : std::clamp(x, 0, n - 1); }
		/** @brief Bilinearly samples the base texel's minimum alpha at a texture coordinate. */
		float Sample(float u, float v, uint32_t mode) const
		{
			const auto& l = levels.front();
			const bool wrapU = (mode & 2u) != 0, wrapV = (mode & 1u) != 0;
			const auto norm = [](double x, bool wrap) { return wrap ? x - std::floor(x) : std::clamp(x, 0.0, 1.0); };
			const double x = norm(u, wrapU) * l.width - 0.5, y = norm(v, wrapV) * l.height - 0.5;
			const int ix = int(std::floor(x)), iy = int(std::floor(y));
			const auto texel = [&](int px, int py) {
				return float(l.range[size_t(Address(py, int(l.height), wrapV)) * l.width + Address(px, int(l.width), wrapU)] & 255u) / 255.0f;
			};
			const float tx = float(x - ix), ty = float(y - iy);
			return std::lerp(std::lerp(texel(ix, iy), texel(ix + 1, iy), tx),
				std::lerp(texel(ix, iy + 1), texel(ix + 1, iy + 1), tx), ty);
		}

		/** @brief Inclusive texel range along one axis. */
		struct Interval
		{
			uint32_t lo, hi;
		};
		/** @brief Up to two wrapped texel intervals along one axis. */
		struct Axis
		{
			std::array<Interval, 2> parts{};
			unsigned count = 0;
		};
		/** @brief Splits a normalized coordinate interval into covered texel ranges. */
		static Axis Intervals(double lo, double hi, uint32_t n, bool wrap)
		{
			Axis result;
			if (wrap) {
				if (hi - lo >= 1.0) {
					result.parts[0] = { 0, n - 1 };
					result.count = 1;
					return result;
				}
				hi -= std::floor(lo);
				lo -= std::floor(lo);
			} else {
				lo = std::clamp(lo, 0.0, 1.0);
				hi = std::clamp(hi, 0.0, 1.0);
			}
			const int first = int(std::floor(lo * n - 0.5)), last = int(std::floor(hi * n - 0.5)) + 1;
			if (!wrap) {
				result.parts[0] = { uint32_t(Address(first, int(n), false)), uint32_t(Address(last, int(n), false)) };
				result.count = 1;
			} else if (last - first + 1 >= int(n)) {
				result.parts[0] = { 0, n - 1 };
				result.count = 1;
			} else {
				const auto a = uint32_t(Address(first, int(n), true)), b = uint32_t(Address(last, int(n), true));
				result.parts[0] = { a, a <= b ? b : n - 1 };
				result.count = 1;
				if (a > b) {
					result.parts[1] = { 0, b };
					result.count = 2;
				}
			}
			return result;
		}

		/** @brief Returns the minimum and maximum alpha values for a texture-space rectangle. */
		std::pair<float, float> Range(float loU, float hiU, float loV, float hiV, uint32_t mode) const
		{
			const auto xs = Intervals(loU, hiU, levels.front().width, (mode & 2u) != 0);
			const auto ys = Intervals(loV, hiV, levels.front().height, (mode & 1u) != 0);
			uint16_t value = 255u;
			for (unsigned j = 0; j < ys.count; ++j)
				for (unsigned i = 0; i < xs.count; ++i) {
					auto x = xs.parts[i], y = ys.parts[j];
					size_t level = 0;
					while (level + 1 < levels.size() && (x.hi - x.lo > 3u || y.hi - y.lo > 3u)) {
						x.lo /= 2u;
						x.hi /= 2u;
						y.lo /= 2u;
						y.hi /= 2u;
						++level;
					}
					const auto& l = levels[level];
					for (uint32_t py = y.lo; py <= y.hi; ++py)
						for (uint32_t px = x.lo; px <= x.hi; ++px)
							value = Merge(value, l.range[size_t(py) * l.width + px]);
				}
			return { float(value & 255u) / 255.0f, float(value >> 8u) / 255.0f };
		}
	};

	/** @brief Loads a texture as an alpha coverage hierarchy for baking. */
	inline std::shared_ptr<const AlphaBakeImage> LoadAlphaBakeImage(const std::string& path)
	{
		RE::BSResourceNiBinaryStream stream(path);
		if (!stream.good() || !stream.stream || !stream.stream->totalSize || stream.stream->totalSize > UINT32_MAX)
			return {};
		const uint64_t size = stream.stream->totalSize;
		PreparationMemoryReservation sourceMemory(size * 2u);
		if (!sourceMemory)
			throw PreparationMemoryDeferred{};
		std::vector<uint8_t> bytes(size_t(size), uint8_t{});
		if (!stream.read(reinterpret_cast<char*>(bytes.data()), static_cast<uint32_t>(bytes.size())))
			return {};
		DirectX::TexMetadata meta{};
		if (FAILED(DirectX::GetMetadataFromDDSMemory(bytes.data(), bytes.size(), DirectX::DDS_FLAGS_NONE, meta)) ||
			meta.dimension != DirectX::TEX_DIMENSION_TEXTURE2D || meta.arraySize != 1 || meta.IsCubemap() ||
			!meta.width || !meta.height || meta.width > 16384u || meta.height > 16384u)
			return {};
		const size_t mip = AlphaBakeMip(meta.width, meta.height, meta.mipLevels);
		PreparationMemoryReservation decodedMemory(std::max<uint64_t>(meta.width >> mip, 1u) * std::max<uint64_t>(meta.height >> mip, 1u) * 12u);
		if (!decodedMemory)
			throw PreparationMemoryDeferred{};
		DirectX::ScratchImage source, converted;
		if (FAILED(DirectX::LoadFromDDSMemory(bytes.data(), bytes.size(), DirectX::DDS_FLAGS_NONE, nullptr, source)))
			return {};
		source.OverrideFormat(DirectX::MakeLinear(meta.format));
		const auto* top = source.GetImage(mip, 0, 0);
		if (!top)
			return {};
		if (top->format != DXGI_FORMAT_R8G8B8A8_UNORM) {
			const auto hr = DirectX::IsCompressed(top->format) ?
			                    DirectX::Decompress(*top, DXGI_FORMAT_R8G8B8A8_UNORM, converted) :
			                    DirectX::Convert(*top, DXGI_FORMAT_R8G8B8A8_UNORM, DirectX::TEX_FILTER_DEFAULT, 0.5f, converted);
			if (FAILED(hr) || !(top = converted.GetImage(0, 0, 0)))
				return {};
		}
		auto image = std::make_shared<AlphaBakeImage>();
		AlphaBakeImage::Level level{ uint32_t(top->width), uint32_t(top->height), {} };
		level.range.resize(size_t(level.width) * level.height);
		for (uint32_t y = 0; y < level.height; ++y)
			for (uint32_t x = 0; x < level.width; ++x) {
				const uint16_t a = top->pixels[size_t(y) * top->rowPitch + size_t(x) * 4u + 3u];
				level.range[size_t(y) * level.width + x] = uint16_t(a | (a << 8u));
			}
		image->levels.push_back(std::move(level));
		image->BuildHierarchy();
		return image;
	}

	/** @brief Position, texture coordinate and alpha of one baking vertex. */
	struct AlphaBakeVertex
	{
		float3 p;
		float u, v, alpha;
		uint32_t tint = UINT32_MAX;
	};
	/** @brief Interpolates two baking vertices. */
	inline AlphaBakeVertex AlphaLerp(const AlphaBakeVertex& a, const AlphaBakeVertex& b, float t)
	{
		uint32_t tint = a.tint;
		if (a.tint != b.tint) {
			using namespace DirectX::PackedVector;
			const XMUBYTEN4 first(a.tint), second(b.tint);
			XMUBYTEN4 mixed;
			XMStoreUByteN4(&mixed, DirectX::XMVectorLerp(XMLoadUByteN4(&first), XMLoadUByteN4(&second), t));
			tint = mixed.v;
		}
		return { { std::lerp(a.p.x, b.p.x, t), std::lerp(a.p.y, b.p.y, t), std::lerp(a.p.z, b.p.z, t) },
			std::lerp(a.u, b.u, t), std::lerp(a.v, b.v, t), std::lerp(a.alpha, b.alpha, t), tint };
	}

	/** @brief Generated alpha-baked mesh positions, indices and content key. */
	struct AlphaBakeMesh
	{
		std::vector<float3> positions;
		std::vector<uint32_t> indices;
		Util::ContentHash::Hash128 key{};
		std::vector<uint32_t> packedUVs;
		std::vector<IlluminationVertex> vertexData;
		uint64_t uvKey = 0;
	};

	/** @brief Approximates alpha-tested triangles at a bounded resolution. */
	class AlphaTessellator
	{
		const AlphaBakeImage& image;
		const AlphaBakeMaterial& material;
		const size_t maxTriangles;
		const unsigned maxDepth;
		const bool captureUV, captureTint;
		AlphaBakeMesh mesh;
		bool overflow = false;

		float Sample(const AlphaBakeVertex& v) const { return image.Sample(v.u, v.v, material.clampMode) * v.alpha * material.materialAlpha; }

		void Emit(const AlphaBakeVertex& a, const AlphaBakeVertex& b, const AlphaBakeVertex& c)
		{
			if (overflow)
				return;
			if (mesh.indices.size() / 3u >= maxTriangles || mesh.positions.size() > UINT32_MAX - 3u) {
				overflow = true;
				return;
			}
			const double ux = double(b.p.x) - a.p.x, uy = double(b.p.y) - a.p.y, uz = double(b.p.z) - a.p.z;
			const double vx = double(c.p.x) - a.p.x, vy = double(c.p.y) - a.p.y, vz = double(c.p.z) - a.p.z;
			const double x = uy * vz - uz * vy, y = uz * vx - ux * vz, z = ux * vy - uy * vx;
			if (x * x + y * y + z * z <= 1e-20)
				return;
			if (mesh.positions.capacity() - mesh.positions.size() < 3u || mesh.indices.capacity() - mesh.indices.size() < 3u) {
				const size_t capacity = std::min(maxTriangles * 3u, std::max<size_t>(mesh.positions.size() + 3u, std::max<size_t>(192u, mesh.positions.capacity() * 2u)));
				PreparationMemoryReservation memory(uint64_t(capacity) * (sizeof(float3) + sizeof(uint32_t) + (captureUV ? sizeof(uint32_t) : 0) + (captureTint ? sizeof(IlluminationVertex) : 0)));
				if (!memory)
					throw PreparationMemoryDeferred{};
				mesh.positions.reserve(capacity);
				mesh.indices.reserve(capacity);
				if (captureUV)
					mesh.packedUVs.reserve(capacity);
				if (captureTint)
					mesh.vertexData.reserve(capacity);
			}
			const auto first = uint32_t(mesh.positions.size());
			mesh.positions.push_back(a.p);
			mesh.positions.push_back(b.p);
			mesh.positions.push_back(c.p);
			if (captureUV) {
				mesh.packedUVs.push_back(PackHitUV({ a.u, a.v }));
				mesh.packedUVs.push_back(PackHitUV({ b.u, b.v }));
				mesh.packedUVs.push_back(PackHitUV({ c.u, c.v }));
			}
			if (captureTint) {
				mesh.vertexData.push_back({ a.tint, 0 });
				mesh.vertexData.push_back({ b.tint, 0 });
				mesh.vertexData.push_back({ c.tint, 0 });
			}
			mesh.indices.push_back(first);
			mesh.indices.push_back(first + 1);
			mesh.indices.push_back(first + 2);
		}

		void Clip(const AlphaBakeVertex& a, const AlphaBakeVertex& b, const AlphaBakeVertex& c)
		{
			const std::array<AlphaBakeVertex, 3> verts{ a, b, c };
			const std::array<float, 3> values{ Sample(a), Sample(b), Sample(c) };
			std::array<AlphaBakeVertex, 6> poly{};
			size_t count = 0;
			for (size_t i = 0; i < 3; ++i) {
				const size_t j = (i + 1) % 3;
				const bool in = AlphaAccept(values[i], material.threshold, material.comparison);
				const bool next = AlphaAccept(values[j], material.threshold, material.comparison);
				if (in)
					poly[count++] = verts[i];
				if (in != next) {
					const float delta = values[j] - values[i];
					const float t = delta != 0 ? std::clamp((material.threshold - values[i]) / delta, 0.0f, 1.0f) : 0.5f;
					poly[count++] = AlphaLerp(verts[i], verts[j], t);
				}
			}
			for (size_t i = 1; i + 1 < count; ++i) Emit(poly[0], poly[i], poly[i + 1]);
		}

		void Visit(const AlphaBakeVertex& a, const AlphaBakeVertex& b, const AlphaBakeVertex& c, unsigned depth)
		{
			if (overflow)
				return;
			const float loU = std::min({ a.u, b.u, c.u }), hiU = std::max({ a.u, b.u, c.u });
			const float loV = std::min({ a.v, b.v, c.v }), hiV = std::max({ a.v, b.v, c.v });
			const auto [low, high] = image.Range(loU, hiU, loV, hiV, material.clampMode);
			const float lo = low * std::min({ a.alpha, b.alpha, c.alpha }) * material.materialAlpha;
			const float hi = high * std::max({ a.alpha, b.alpha, c.alpha }) * material.materialAlpha;
			const int classification = AlphaRangeClass(lo, hi, material.threshold, material.comparison);
			if (classification > 0) {
				Emit(a, b, c);
				return;
			}
			if (classification < 0)
				return;
			const auto& level = image.levels.front();
			const double footprint = std::max(double(hiU - loU) * level.width, double(hiV - loV) * level.height);
			const double tolerance = std::max(2.0, double(std::max(level.width, level.height)) / 128.0);
			if (depth >= maxDepth || footprint <= tolerance) {
				const auto middle = AlphaLerp(AlphaLerp(a, b, 0.5f), c, 1.0f / 3.0f);
				if (material.comparison == 2u || material.comparison == 5u) {
					if (AlphaAccept(Sample(middle), material.threshold, material.comparison))
						Emit(a, b, c);
				} else {
					Clip(a, b, middle);
					Clip(b, c, middle);
					Clip(c, a, middle);
				}
				return;
			}
			const auto ab = AlphaLerp(a, b, 0.5f), bc = AlphaLerp(b, c, 0.5f), ca = AlphaLerp(c, a, 0.5f);
			Visit(a, ab, ca, depth + 1);
			Visit(ab, b, bc, depth + 1);
			Visit(ca, bc, c, depth + 1);
			Visit(ab, bc, ca, depth + 1);
		}

		struct VertexKeyHash
		{
			size_t operator()(const std::array<uint32_t, 3>& k) const noexcept
			{
				return size_t(k[0]) * 0x9e3779b1u ^ size_t(k[1]) * 0x85ebca77u ^ size_t(k[2]) * 0xc2b2ae3du;
			}
		};

	public:
		/** @brief Creates a tessellator for one image, material and triangle budget. */
		AlphaTessellator(const AlphaBakeImage& i, const AlphaBakeMaterial& m, size_t limit, unsigned depth, bool uv = false, bool tint = false) :
			image(i), material(m), maxTriangles(limit), maxDepth(depth), captureUV(uv), captureTint(tint) {}
		/** @brief Tessellates the indexed triangle list into a baked mesh. */
		std::shared_ptr<const AlphaBakeMesh> Run(std::span<const AlphaBakeVertex> vertices, std::span<const uint16_t> indices)
		{
			for (size_t i = 0; i < indices.size() && !overflow; i += 3)
				Visit(vertices[indices[i]], vertices[indices[i + 1]], vertices[indices[i + 2]], 0);
			if (overflow)
				return {};
			PreparationMemoryReservation memory(uint64_t(mesh.positions.size()) * (sizeof(float3) + 64u + (captureUV ? sizeof(uint32_t) : 0) + (captureTint ? sizeof(IlluminationVertex) : 0)));
			if (!memory)
				throw PreparationMemoryDeferred{};
			// Keep UVs in triangle corner order so texture seams never split welded shadow vertices.
			if (captureUV)
				mesh.uvKey = IlluminationCapture::UVKey(mesh.packedUVs, mesh.vertexData);
			std::unordered_map<std::array<uint32_t, 3>, uint32_t, VertexKeyHash> weld;
			std::vector<float3> unique;
			unique.reserve(mesh.positions.size());
			for (auto& index : mesh.indices) {
				const auto& p = mesh.positions[index];
				const auto bits = [](float f) { return f == 0 ? 0u : std::bit_cast<uint32_t>(f); };
				const std::array<uint32_t, 3> key{ bits(p.x), bits(p.y), bits(p.z) };
				const auto [it, inserted] = weld.try_emplace(key, uint32_t(unique.size()));
				if (inserted)
					unique.push_back(p);
				index = it->second;
			}
			mesh.positions = std::move(unique);
			mesh.key = MeshKey(std::as_bytes(std::span(mesh.positions)), std::as_bytes(std::span(mesh.indices)));
			return std::make_shared<const AlphaBakeMesh>(std::move(mesh));
		}
	};

	/** @brief Caches decoded alpha images and baked meshes for reuse. */
	class AlphaBakeCache
	{
		std::unordered_map<std::string, std::shared_ptr<const AlphaBakeImage>> images;
		std::unordered_map<Util::ContentHash::Hash128, std::shared_ptr<const AlphaBakeMesh>, MeshKeyHash> meshes;

	public:
		/** @brief Discards cached images and meshes. */
		void Clear()
		{
			images.clear();
			meshes.clear();
		}
		/** @brief Resolves and bakes one input, reporting whether the mesh was reused. */
		std::shared_ptr<const AlphaBakeMesh> Resolve(const AlphaBakeInput& input, bool& reused)
		{
			if (!input.mesh)
				return {};
			const auto& raw = *input.mesh;
			const auto& m = input.material;
			if (!raw.vertexCount || raw.stride < 16 || raw.indices.empty() || raw.indices.size() % 3u ||
				raw.vertices.size() != uint64_t(raw.vertexCount) * raw.stride || m.uvOffset > raw.stride - 4u ||
				(m.vertexAlpha && m.colorOffset > raw.stride - 4u) ||
				!std::ranges::all_of(raw.indices, [&](uint16_t i) { return i < raw.vertexCount; }))
				return {};
			const uint32_t tint = input.illumination ? input.illumination->colorOffset : UINT32_MAX;
			const bool captureTint = tint <= raw.stride - sizeof(uint32_t);
			const std::array<uint32_t, 14> params{ std::bit_cast<uint32_t>(m.scaleU), std::bit_cast<uint32_t>(m.scaleV),
				std::bit_cast<uint32_t>(m.offsetU), std::bit_cast<uint32_t>(m.offsetV), std::bit_cast<uint32_t>(m.materialAlpha),
				std::bit_cast<uint32_t>(m.threshold), m.comparison, m.clampMode, m.uvOffset, m.colorOffset, uint32_t(m.vertexAlpha), raw.stride, uint32_t(bool(input.illumination)), tint };
			using namespace Util::ContentHash;
			const auto key = CombineHashes(CombineHashes(HashString(m.path), HashBytes(params.data(), sizeof(params))),
				CombineHashes(HashBytes(raw.vertices.data(), raw.vertices.size()), HashBytes(raw.indices.data(), raw.indices.size() * sizeof(uint16_t))));
			if (const auto it = meshes.find(key); it != meshes.end()) {
				reused = true;
				return it->second;
			}
			auto imageIt = images.find(m.path);
			if (imageIt == images.end())
				imageIt = images.emplace(m.path, LoadAlphaBakeImage(m.path)).first;
			if (!imageIt->second)
				return {};
			PreparationMemoryReservation memory(uint64_t(raw.vertexCount) * sizeof(AlphaBakeVertex));
			if (!memory)
				throw PreparationMemoryDeferred{};
			std::vector<AlphaBakeVertex> vertices(raw.vertexCount);
			for (size_t i = 0; i < vertices.size(); ++i) {
				const auto* data = raw.vertices.data() + i * raw.stride;
				auto& v = vertices[i];
				std::memcpy(&v.p, data, 3u * sizeof(float));
				std::array<uint16_t, 2> uv{};
				std::memcpy(uv.data(), data + m.uvOffset, sizeof(uv));
				v.u = DirectX::PackedVector::XMConvertHalfToFloat(uv[0]) * m.scaleU + m.offsetU;
				v.v = DirectX::PackedVector::XMConvertHalfToFloat(uv[1]) * m.scaleV + m.offsetV;
				v.alpha = m.vertexAlpha ? float(data[m.colorOffset + 3u]) / 255.0f : 1.0f;
				if (captureTint)
					std::memcpy(&v.tint, data + tint, sizeof(v.tint));
				if (!std::isfinite(v.p.x) || !std::isfinite(v.p.y) || !std::isfinite(v.p.z) || !std::isfinite(v.u) || !std::isfinite(v.v))
					return {};
			}
			const size_t limit = std::max<size_t>(1024u, raw.indices.size() / 3u * 32u);
			for (unsigned depth = 7;; --depth) {
				AlphaTessellator tess(*imageIt->second, m, limit, depth, bool(input.illumination), captureTint);
				if (auto mesh = tess.Run(vertices, raw.indices)) {
					meshes.emplace(key, mesh);
					return mesh;
				}
				if (!depth)
					break;
			}
			return {};
		}
	};

	/** @brief State of one incremental alpha-bake job for a tile. */
	struct AlphaBakeJob
	{
		std::shared_ptr<const std::vector<AlphaBakeInput>> inputs;
		std::shared_ptr<AlphaBakeCache> cache;
		SubcellKey tile;
		uint32_t size = 0;
		bool wholeCell = false;
		size_t cursor = 0, processed = 0;
		std::vector<std::shared_ptr<const Shape>> shapes;
		AlphaBakeStats stats;
		std::atomic<bool> done{ false };

		/** @brief Processes inputs until enough of them needed a new bake, then marks the job done. */
		void Run() noexcept
		{
			constexpr size_t kBakesPerBatch = 8, kPlacementsPerBatch = 256;
			size_t bakes = 0;
			try {
				const size_t end = std::min(inputs->size() - cursor, processed + kPlacementsPerBatch);
				for (; processed < end && bakes < kBakesPerBatch; ++processed) {
					const auto& input = (*inputs)[cursor + processed];
					bool reused = false;
					auto mesh = cache->Resolve(input, reused);
					bakes += !reused;
					if (!mesh) {
						++stats.failed;
						continue;
					}
					if (mesh->indices.empty()) {
						++stats.completed;
						++stats.transparent;
						stats.reused += reused;
						stats.originalTriangles += input.mesh->indices.size() / 3u;
						continue;
					}
					if (!wholeCell) {
						const auto overlap = OverlapsSubcellXY(mesh->positions, input.transform, tile.x, tile.y, size);
						if (!overlap) {
							++stats.failed;
							continue;
						}
						if (!*overlap) {
							++stats.completed;
							stats.reused += reused;
							continue;
						}
					}
					const uint64_t bytes = uint64_t(mesh->positions.size()) * sizeof(float3) + uint64_t(mesh->indices.size()) * sizeof(uint32_t) +
					                       (input.illumination ? input.illumination->DecodedBytes(mesh->packedUVs.size()) : 0);
					PreparationMemoryReservation memory(bytes + sizeof(Shape) + sizeof(std::shared_ptr<const Shape>));
					if (!memory)
						throw PreparationMemoryDeferred{};
					auto shape = std::make_shared<Shape>();
					shape->identity = input.identity;
					shape->transform = input.transform;
					shape->positions = mesh->positions;
					shape->indices = mesh->indices;
					shape->mesh = mesh->key;
					shape->alphaBaked = true;
					shape->primaryReceiver = input.primaryReceiver;
					shape->shadowCaster = input.shadowCaster;
					shape->source = input.source;
					shape->casterSource = input.casterSource;
					if (input.illumination) {
						auto capture = std::make_shared<IlluminationCapture>();
						capture->motion = input.illumination->motion;
						capture->packedUVs = mesh->packedUVs;
						capture->vertexData = mesh->vertexData;
						capture->uvKey = mesh->uvKey;
						capture->parts.emplace_back(input.illumination->material).hasUV = !mesh->packedUVs.empty();
						shape->illumination = std::move(capture);
					}
					shapes.push_back(std::move(shape));
					++stats.completed;
					stats.reused += reused;
					stats.originalTriangles += input.mesh->indices.size() / 3u;
					stats.generatedTriangles += mesh->indices.size() / 3u;
					stats.bytes += bytes;
				}
			} catch (const PreparationMemoryDeferred&) {
				stats.memoryDeferred = true;
				cache->Clear();
			} catch (const std::bad_alloc&) {
				stats.memoryDeferred = true;
				cache->Clear();
			} catch (...) {
				if (cursor + processed < inputs->size()) {
					++stats.failed;
					++processed;
				}
			}
			done.store(true, std::memory_order_release);
		}
	};
}
