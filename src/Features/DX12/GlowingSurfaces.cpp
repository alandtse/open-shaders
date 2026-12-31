#include "GlowingSurfaces.h"

#include "DX12NativeSceneInputs.h"
#include "DX12TaskScheduler.h"
#include "IlluminationCapture.h"
#include "IlluminationCrop.h"
#include "IlluminationTextures.h"
#include "Utils/TracyZones.h"

namespace DX12Native
{
	namespace
	{
		constexpr uint32_t kRetryFrames = 15;
		constexpr size_t kMaxEmitters = 1024;

		/** @brief Colour lookup into a small texture tile, or a constant while there is none. */
		struct TileColor
		{
			std::shared_ptr<const DX12::IlluminationTexture> tile;
			float3 constant{ 1, 1, 1 };

			float3 At(float2 uv, bool mapped, uint32_t flags) const
			{
				if (!tile)
					return constant;
				if (!mapped)
					return tile->average;
				constexpr uint32_t side = DX12::IlluminationTexture::kSide;
				const auto texel = [&](float value, uint32_t clamp) {
					constexpr float edge = 0.5f / side;
					const float coord = flags & clamp ? std::clamp(value, edge, 1.f - edge) : value - std::floor(value);
					return coord * side - 0.5f;
				};
				const float u = texel(uv.x, kPhysicalClampU), v = texel(uv.y, kPhysicalClampV);
				const auto x = int32_t(std::floor(u)), y = int32_t(std::floor(v));
				const auto sample = [&](int32_t i, int32_t j) {
					const auto index = (uint32_t(j) % side) * side + uint32_t(i) % side;
					const DirectX::PackedVector::XMUBYTEN4 packed(tile->pixels[index]);
					float3 color;
					DirectX::XMStoreFloat3(&color, DirectX::XMColorSRGBToRGB(DirectX::PackedVector::XMLoadUByteN4(&packed)));
					return color;
				};
				const auto top = float3::Lerp(sample(x, y), sample(x + 1, y), u - float(x));
				const auto bottom = float3::Lerp(sample(x, y + 1), sample(x + 1, y + 1), u - float(x));
				return float3::Lerp(top, bottom, v - float(y));
			}
		};

		float2 UnpackUV(uint32_t packed)
		{
			using DirectX::PackedVector::XMConvertHalfToFloat;
			return { XMConvertHalfToFloat(uint16_t(packed)), XMConvertHalfToFloat(uint16_t(packed >> 16)) };
		}

		std::vector<float2> SpreadPoints(uint32_t divisions)
		{
			std::vector<float2> points;
			const float cell = 1.0f / divisions;
			for (uint32_t i = 0; i < divisions; ++i) {
				for (uint32_t j = 0; i + j < divisions; ++j) {
					points.push_back({ (i + 1.0f / 3.0f) * cell, (j + 1.0f / 3.0f) * cell });
					if (i + j + 1 < divisions)
						points.push_back({ (i + 2.0f / 3.0f) * cell, (j + 2.0f / 3.0f) * cell });
				}
			}
			return points;
		}

		void SamplePart(const DX12::Shape& shape, size_t first, size_t last, const float3& emission, const TileColor& glow, const TileColor& base,
			const DX12::IlluminationPart& part, std::vector<GlowSample>& samples)
		{
			if (last <= first)
				return;
			const auto flags = part.physical ? part.physical->params.flags : 0u;
			const bool vertexTint = (flags & kPhysicalMarked) && (flags & kPhysicalVertexColor) && !part.glowPath.empty();
			constexpr size_t kMaxTriangles = 4096, kFewTriangles = 64, kSomeTriangles = 1024;
			const auto count = last - first;
			const auto points = SpreadPoints(count <= kFewTriangles ? 4 : count <= kSomeTriangles ? 2 :
																									1);
			const auto stride = std::max<size_t>(1, (count + kMaxTriangles - 1) / kMaxTriangles);
			for (size_t triangle = first; triangle < last; triangle += stride) {
				float3 p[3];
				float2 uv[3]{};
				float3 tint[3]{ { 1, 1, 1 }, { 1, 1, 1 }, { 1, 1, 1 } };
				bool valid = true;
				for (size_t j = 0; j < 3 && valid; ++j) {
					const auto vertex = shape.indices[triangle * 3 + j];
					valid = vertex < shape.positions.size();
					if (!valid)
						break;
					p[j] = ToWorld(shape.transform, shape.positions[vertex]);
					const auto corner = shape.alphaBaked ? triangle * 3 + j : vertex;
					if (part.hasUV && corner < shape.illumination->packedUVs.size())
						uv[j] = UnpackUV(shape.illumination->packedUVs[corner]);
					if (vertexTint && corner < shape.illumination->vertexData.size()) {
						const DirectX::PackedVector::XMUBYTEN4 rgba(shape.illumination->vertexData[corner][0]);
						DirectX::XMStoreFloat3(&tint[j], DirectX::PackedVector::XMLoadUByteN4(&rgba));
					}
				}
				if (!valid)
					continue;
				auto normal = (p[1] - p[0]).Cross(p[2] - p[0]);
				const float doubled = normal.Length();
				if (!(doubled > 0) || !std::isfinite(doubled))
					continue;
				normal /= doubled;
				for (const auto& b : points) {
					const float a = 1 - b.x - b.y;
					const auto at = uv[0] * a + uv[1] * b.x + uv[2] * b.y;
					auto radiance = emission * glow.At(at, part.hasUV, flags) * base.At(at, part.hasUV, flags);
					if (vertexTint) {
						const auto rgb = tint[0] * a + tint[1] * b.x + tint[2] * b.y;
						float3 linear;
						DirectX::XMStoreFloat3(&linear, DirectX::XMColorSRGBToRGB(DirectX::XMLoadFloat3(&rgb)));
						radiance *= linear;
					}
					if (PeakChannel(radiance) >= kMinGlowRadiance)
						samples.push_back({ p[0] * a + p[1] * b.x + p[2] * b.y, normal, radiance, doubled * 0.5f * stride / points.size() });
				}
			}
		}
	}

	struct GlowingSurfaces::MovingGlow
	{
		std::shared_ptr<const DX12::Shape> shape;
		std::atomic<std::shared_ptr<const Emitters>> emitters;
	};

	struct GlowingSurfaces::State
	{
		DX12::IlluminationTextures textures;
		std::atomic<std::shared_ptr<const Emitters>> result;
		std::atomic<bool> running{ false }, complete{ false }, failed{ false };

		/** @brief Returns false while the texture is loading. An unreadable glow map leaves the surface dark. */
		bool Load(const std::string& path, const float3& missing, TileColor& color)
		{
			if (path.empty())
				return true;
			auto tile = textures.Request(path);
			if (!tile)
				return false;
			if (tile->valid)
				color.tile = std::move(tile);
			else
				color.constant = missing;
			return true;
		}

		/** @brief Adds the lamps of one shape. Returns false while a texture is loading. */
		bool SearchShape(const DX12::Shape& shape, Emitters& emitters)
		{
			constexpr float kNeutral = 0.18f;
			const auto& parts = shape.illumination->parts;
			const size_t triangles = shape.indices.size() / 3;
			std::vector<GlowSample> samples;
			bool loaded = true;
			for (size_t i = 0; i < parts.size(); ++i) {
				const auto& part = parts[i];
				if (!part.Glows())
					continue;
				TileColor glow, base;
				const bool plain = (part.flags & DX12::kIlluminationSelfLit) != 0 ||
				                   (part.physical && (part.physical->params.flags & kPhysicalMarked));
				const bool ready = Load(DX12::IlluminationMapKey(part.glowPath, DX12::IlluminationCrop::kGlowSuffix), {}, glow);
				if (!(plain || Load(part.path, { kNeutral, kNeutral, kNeutral }, base)) || !ready) {
					loaded = false;
					continue;
				}
				const size_t last = i + 1 < parts.size() ? parts[i + 1].firstTriangle : triangles;
				SamplePart(shape, part.firstTriangle, std::min(last, triangles), plain ? part.emission : part.emission * part.tint,
					glow, base, part, samples);
			}
			AppendGlowEmitters(samples, emitters);
			return loaded;
		}

		void SearchMover(MovingGlow& mover)
		{
			auto emitters = std::make_shared<Emitters>();
			if (SearchShape(*mover.shape, *emitters))
				mover.emitters.store(std::move(emitters), std::memory_order_release);
		}

		void Search(const SceneInputs& inputs)
		{
			ZoneScopedN("DirectLighting::FindGlowingSurfaces");
			auto emitters = std::make_shared<Emitters>();
			bool loaded = true;
			for (const auto& shape : inputs.geometry)
				if (shape && shape->illumination && emitters->size() < kMaxEmitters)
					loaded &= SearchShape(*shape, *emitters);
			if (emitters->size() > kMaxEmitters)
				emitters->resize(kMaxEmitters);
			result.store(std::move(emitters), std::memory_order_release);
			complete.store(loaded, std::memory_order_release);
		}
	};

	GlowingSurfaces::GlowingSurfaces() :
		state(std::make_shared<State>()) {}

	void GlowingSurfaces::Reset()
	{
		if (!observedScope)
			return;
		state = std::make_shared<State>();
		moving.clear();
		published.store(nullptr, std::memory_order_release);
		observed.reset();
		observedScope = 0;
	}

	std::shared_ptr<const GlowingSurfaces::Emitters> GlowingSurfaces::Get() const
	{
		return published.load(std::memory_order_acquire);
	}

	void GlowingSurfaces::Publish(const std::vector<GlowingMover>& movers)
	{
		auto fixed = state->result.load(std::memory_order_acquire);
		std::shared_ptr<Emitters> combined;
		for (const auto& mover : movers) {
			const auto found = moving.find(mover.shape.get());
			const auto emitters = found != moving.end() ? found->second->emitters.load(std::memory_order_acquire) : nullptr;
			if (!emitters || emitters->empty())
				continue;
			if (!combined)
				combined = fixed ? std::make_shared<Emitters>(*fixed) : std::make_shared<Emitters>();
			for (const auto& emitter : *emitters)
				combined->push_back(PlaceGlowEmitter(emitter, mover.transform));
		}
		published.store(combined ? std::move(combined) : std::move(fixed), std::memory_order_release);
	}

	void GlowingSurfaces::Update(const std::shared_ptr<const SceneInputs>& inputs, const std::vector<GlowingMover>& movers, uint32_t scope, uint32_t frame,
		std::shared_ptr<const DX12::Grid> grid)
	{
		if (inputs)
			grid = inputs->residency;
		if (!grid)
			return;
		if (observedScope != scope) {
			Reset();
			observedScope = scope;
		}
		Publish(movers);
		if (state->running.load(std::memory_order_acquire) || state->failed.load(std::memory_order_relaxed) || frame - lastAttempt < kRetryFrames)
			return;
		const bool search = observed.lock() != grid || !state->complete.load(std::memory_order_acquire);
		std::erase_if(moving, [](const auto& entry) { return entry.second->shape.use_count() == 1; });
		std::vector<std::shared_ptr<MovingGlow>> pending;
		for (const auto& mover : movers) {
			const auto [entry, added] = moving.try_emplace(mover.shape.get());
			if (added) {
				entry->second = std::make_shared<MovingGlow>();
				entry->second->shape = mover.shape;
			}
			if (!entry->second->emitters.load(std::memory_order_acquire))
				pending.push_back(entry->second);
		}
		if (!search && pending.empty())
			return;
		const auto scheduler = DX12::GetTaskScheduler();
		if (!scheduler)
			return;
		lastAttempt = frame;
		state->running.store(true, std::memory_order_release);
		const bool accepted = scheduler->TrySubmit(DX12::TaskLane::StaticGuide, [held = state, inputs, grid, search, pending = std::move(pending)] {
			try {
				if (search)
					held->Search(*(inputs ? inputs : CollectSceneInputs(grid)));
				for (const auto& mover : pending)
					held->SearchMover(*mover);
			} catch (const std::exception& error) {
				held->failed.store(true, std::memory_order_relaxed);
				logger::error("[Direct Lighting] Glowing surfaces are unavailable until the next reset: {}", error.what());
			} catch (...) {
				held->failed.store(true, std::memory_order_relaxed);
				logger::error("[Direct Lighting] Glowing surfaces are unavailable until the next reset.");
			}
			held->running.store(false, std::memory_order_release);
		});
		if (accepted)
			observed = grid;
		else
			state->running.store(false, std::memory_order_release);
	}
}
