#include "GeometryCapture.h"

#include "Globals.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"

#include <cstring>

namespace ScreenSpacePhysicalParticles::Utils
{
	bool IsPositionOnlyCaptureGeometry(RE::BSGeometry* a_geometry) noexcept
	{
		if (!a_geometry || !a_geometry->AsTriShape())
			return false;
		const auto& data = a_geometry->GetGeometryRuntimeData();
		if (!data.rendererData || !data.rendererData->vertexBuffer || !data.rendererData->indexBuffer ||
			data.skinInstance || !data.shaderProperty ||
			!data.vertexDesc.HasFlag(RE::BSGraphics::Vertex::VF_VERTEX))
			return false;
		if (!IsSolidCaptureCandidate(a_geometry, data.shaderProperty.get()))
			return false;
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		const auto& flags = data.shaderProperty->flags;
		if (flags.none(Flag::kZBufferWrite) || flags.any(
												   Flag::kTempRefraction, Flag::kRefraction, Flag::kEyeReflect, Flag::kDecal,
												   Flag::kDynamicDecal, Flag::kLODLandscape, Flag::kMenuScreen))
			return false;
		const bool terrain = flags.all(Flag::kMultiTextureLandscape);
		if (!terrain && data.shaderProperty->GetRTTI() != globals::rtti::BSLightingShaderPropertyRTTI.get())
			return false;
		const auto ownership = ClassifyGeometryOwnership(a_geometry, !terrain);
		return IsSolidSceneGeometry(data.shaderProperty.get(), ownership) &&
		       (terrain || !data.alphaProperty || !data.alphaProperty->GetAlphaTesting() || ownership.explicitStatic);
	}

	ID3D11InputLayout* CaptureInputLayouts::Get(const RE::BSGraphics::VertexDesc& a_desc, ID3DBlob* a_vertexShader)
	{
		if (!a_vertexShader)
			return nullptr;

		std::uint64_t key{};
		static_assert(sizeof(key) == sizeof(a_desc));
		std::memcpy(&key, &a_desc, sizeof(key));
		if (const auto found = layouts.find(key); found != layouts.end())
			return found->second.get();

		const auto stride = Util::VertexStrideFromDesc(key);
		std::uint32_t positionBytes = stride;
		static constexpr std::pair<RE::BSGraphics::Vertex::Flags, RE::BSGraphics::Vertex::Attribute> attributes[]{
			{ RE::BSGraphics::Vertex::VF_UV, RE::BSGraphics::Vertex::VA_TEXCOORD0 },
			{ RE::BSGraphics::Vertex::VF_UV_2, RE::BSGraphics::Vertex::VA_TEXCOORD1 },
			{ RE::BSGraphics::Vertex::VF_NORMAL, RE::BSGraphics::Vertex::VA_NORMAL },
			{ RE::BSGraphics::Vertex::VF_TANGENT, RE::BSGraphics::Vertex::VA_BINORMAL },
			{ RE::BSGraphics::Vertex::VF_COLORS, RE::BSGraphics::Vertex::VA_COLOR },
			{ RE::BSGraphics::Vertex::VF_SKINNED, RE::BSGraphics::Vertex::VA_SKINNING },
			{ RE::BSGraphics::Vertex::VF_LANDDATA, RE::BSGraphics::Vertex::VA_LANDDATA },
			{ RE::BSGraphics::Vertex::VF_EYEDATA, RE::BSGraphics::Vertex::VA_EYEDATA }
		};
		for (const auto& [flag, attribute] : attributes) {
			if (a_desc.HasFlag(flag)) {
				const auto offset = a_desc.GetAttributeOffset(attribute);
				if (offset > 0 && offset < positionBytes)
					positionBytes = offset;
			}
		}
		if (stride == 0 || (positionBytes != 8 && positionBytes != 16)) {
			layouts.try_emplace(key);
			return nullptr;
		}

		const D3D11_INPUT_ELEMENT_DESC element{
			"POSITION",
			0,
			positionBytes >= 16 ? DXGI_FORMAT_R32G32B32A32_FLOAT : DXGI_FORMAT_R16G16B16A16_FLOAT,
			0,
			0,
			D3D11_INPUT_PER_VERTEX_DATA,
			0
		};
		winrt::com_ptr<ID3D11InputLayout> layout;
		if (FAILED(globals::d3d::device->CreateInputLayout(
				&element,
				1,
				a_vertexShader->GetBufferPointer(),
				a_vertexShader->GetBufferSize(),
				layout.put()))) {
			layouts.try_emplace(key);
			return nullptr;
		}
		Util::SetResourceName(layout.get(), "%s", name);
		auto* result = layout.get();
		layouts.emplace(key, std::move(layout));
		return result;
	}

	std::optional<CaptureDraw> PrepareCaptureDraw(RE::BSGeometry* a_geometry, CaptureInputLayouts& a_layouts, ID3DBlob* a_vertexShader)
	{
		auto* triShape = a_geometry ? a_geometry->AsTriShape() : nullptr;
		if (!triShape)
			return std::nullopt;
		const auto indexCount = static_cast<std::uint32_t>(triShape->GetTrishapeRuntimeData().triangleCount) * 3U;
		if (indexCount == 0)
			return std::nullopt;

		const auto& data = a_geometry->GetGeometryRuntimeData();
		std::uint64_t descriptorKey{};
		std::memcpy(&descriptorKey, &data.vertexDesc, sizeof(descriptorKey));
		const UINT stride = Util::VertexStrideFromDesc(descriptorKey);
		auto* layout = a_layouts.Get(data.vertexDesc, a_vertexShader);
		if (!layout || stride == 0)
			return std::nullopt;

		return CaptureDraw{
			layout,
			reinterpret_cast<ID3D11Buffer*>(data.rendererData->vertexBuffer),
			reinterpret_cast<ID3D11Buffer*>(data.rendererData->indexBuffer),
			stride,
			indexCount
		};
	}

	std::array<float4, 3> CaptureWorldRows(const RE::NiTransform& a_world, const RE::NiPoint3& a_origin) noexcept
	{
		const auto& rotate = a_world.rotate.entry;
		const auto scale = a_world.scale;
		const auto translate = a_world.translate - a_origin;
		return { {
			{ rotate[0][0] * scale, rotate[0][1] * scale, rotate[0][2] * scale, translate.x },
			{ rotate[1][0] * scale, rotate[1][1] * scale, rotate[1][2] * scale, translate.y },
			{ rotate[2][0] * scale, rotate[2][1] * scale, rotate[2][2] * scale, translate.z },
		} };
	}

	void IssueCaptureDraw(ID3D11DeviceContext* a_context, const CaptureDraw& a_draw)
	{
		UINT offset{};
		a_context->IASetInputLayout(a_draw.layout);
		a_context->IASetVertexBuffers(0, 1, &a_draw.vertexBuffer, &a_draw.stride, &offset);
		a_context->IASetIndexBuffer(a_draw.indexBuffer, DXGI_FORMAT_R16_UINT, 0);
		a_context->DrawIndexed(a_draw.indexCount, 0, 0);
	}
}
