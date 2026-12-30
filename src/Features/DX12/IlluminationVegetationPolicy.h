#pragma once

#include "IlluminationCapture.h"
#include "IlluminationCrop.h"
#include "ScenePrepMath.h"

namespace DX12Native
{
	using VegetationTransform = std::array<float, 12>;
	inline constexpr size_t kTreeRecordBytes = 8 * sizeof(uint16_t);
	inline constexpr size_t kGrassRecordBytes = 16 * sizeof(uint16_t);

	/** @brief Fit a rooted instance shear through the highest authored grass tip or billboard corner. */
	[[nodiscard]] inline std::shared_ptr<const DX12::VegetationMotion> CaptureVegetationMotion(
		std::span<const float3> positions, std::span<const uint8_t> vertices, uint32_t stride, uint32_t color,
		const DX12::AffineTransform& world, bool tree, float period)
	{
		if (positions.empty() || !std::isfinite(period))
			return {};
		const auto tip = std::ranges::max_element(positions, {}, &float3::z);
		if (!(tip->z > 0) || !std::isfinite(tip->z))
			return {};
		float weight = 1;
		if (!tree && stride >= sizeof(uint32_t) && color <= stride - sizeof(uint32_t) && vertices.size() / stride >= positions.size()) {
			const size_t alpha = size_t(tip - positions.begin()) * stride + color + 3;
			weight = float(vertices[alpha]) / UINT8_MAX;
		}
		const auto& y = world.rotate[1];
		return std::make_shared<const DX12::VegetationMotion>(DX12::VegetationMotion{
			world.translate, tree ? DX12::VegetationMotion::Billboard : DX12::VegetationMotion::Grass,
			{ 0, 0, tip->z }, weight, { period, y[0], y[1], world.scale } });
	}

	/** @brief Match DistantTree and RunGrass rest-pose transforms before vertex wind and collision. */
	[[nodiscard]] inline std::optional<VegetationTransform> VegetationPlacement(
		std::span<const uint8_t> record, bool tree, bool uniform, const DX12::AffineTransform& world)
	{
		const auto size = tree ? kTreeRecordBytes : kGrassRecordBytes;
		if (record.size() < size)
			return std::nullopt;
		std::array<uint16_t, kGrassRecordBytes / sizeof(uint16_t)> packed{};
		std::memcpy(packed.data(), record.data(), size);
		const auto value = [&](size_t i) { return DirectX::PackedVector::XMConvertHalfToFloat(packed[i]); };
		DX12::AffineTransform instance;
		instance.translate = float3{ value(0), value(1), value(2) };
		if (tree) {
			instance.scale = value(3);
			if (!(instance.scale > 0) || !(value(6) > 0))
				return std::nullopt;
			instance.rotate[0] = { value(4), -value(5), 0 };
			instance.rotate[1] = { value(5), value(4), 0 };
		} else {
			const auto z = 1.f + value(13);
			if (!(z > 0))
				return std::nullopt;
			const auto xy = uniform ? z : 1.f;
			instance.rotate[0] = { xy * value(4), xy * value(5), z * value(6) };
			instance.rotate[1] = { xy * value(8), xy * value(9), z * value(10) };
			instance.rotate[2] = { xy * value(12), xy * value(7), z * value(11) };
		}
		auto rows = DX12::TransformToRows3x4(DX12::ComposeAffine(world, instance));
		if (!DX12::IsInvertibleTransform3x4(rows))
			return std::nullopt;
		return rows;
	}

	/** @brief Remap each billboard's rectangle into the independent low-resolution alpha tile for its species. */
	[[nodiscard]] inline bool CropTreeBillboard(DX12::IlluminationCapture& capture)
	{
		if (capture.parts.size() != 1 || capture.packedUVs.empty())
			return false;
		const auto decode = [](uint32_t pair) {
			using DirectX::PackedVector::XMConvertHalfToFloat;
			return float2{ XMConvertHalfToFloat(uint16_t(pair)), XMConvertHalfToFloat(uint16_t(pair >> 16)) };
		};
		float2 lo{ 1, 1 }, hi{};
		for (const auto packed : capture.packedUVs) {
			const auto uv = decode(packed);
			if (!(uv.x >= 0 && uv.x <= 1 && uv.y >= 0 && uv.y <= 1))
				return false;
			lo.x = std::min(lo.x, uv.x);
			lo.y = std::min(lo.y, uv.y);
			hi.x = std::max(hi.x, uv.x);
			hi.y = std::max(hi.y, uv.y);
		}
		if (hi.x <= lo.x || hi.y <= lo.y)
			return false;
		auto& path = capture.parts.front().path;
		path = DX12::IlluminationCropKey(path, lo.x, lo.y, hi.x, hi.y);
		if (path.empty())
			return false;
		for (auto& packed : capture.packedUVs) {
			const auto uv = decode(packed);
			packed = DX12::PackHitUV({ (uv.x - lo.x) / (hi.x - lo.x), (uv.y - lo.y) / (hi.y - lo.y) });
		}
		capture.uvKey = DX12::IlluminationCapture::UVKey(capture.packedUVs, capture.vertexData);
		return true;
	}
}
