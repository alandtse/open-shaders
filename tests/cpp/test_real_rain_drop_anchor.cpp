// Runs Particle.hlsl's rain vertex shader on a WARP device with the offsets
// BSParticleShader::SetupGeometry uploads, and reads back where each drop lands.

#include "Features/RealRain/RainMotion.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <d3d11.h>
#include <d3d11shader.h>
#include <d3dcompiler.h>
#include <winrt/base.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <numbers>
#include <string>
#include <string_view>
#include <vector>

namespace
{
	constexpr float kCubeSize = 1500.0f;
	constexpr float kWorldTolerance = 0.05f;

	using Float4 = std::array<float, 4>;

	struct ShaderIncludes : ID3DInclude
	{
		HRESULT __stdcall Open(D3D_INCLUDE_TYPE, LPCSTR a_file, LPCVOID, LPCVOID* a_data, UINT* a_size) noexcept override
		{
			const std::filesystem::path root = CPP_TEST_SOURCE_ROOT;
			for (const auto& directory : { root / "package/Shaders", root / "features/Real Rain/Shaders" }) {
				std::ifstream file(directory / a_file, std::ios::binary);
				if (!file)
					continue;
				const std::string text{ std::istreambuf_iterator<char>(file), {} };
				auto* copy = new char[text.size() + 1];
				std::memcpy(copy, text.c_str(), text.size() + 1);
				*a_data = copy;
				*a_size = static_cast<UINT>(text.size());
				return S_OK;
			}
			return E_FAIL;
		}

		HRESULT __stdcall Close(LPCVOID a_data) noexcept override
		{
			delete[] static_cast<const char*>(a_data);
			return S_OK;
		}
	};

	/** @brief What the engine feeds one rain draw. */
	struct RainDraw
	{
		float cameraZ = 0.0f;
		float pitchDegrees = 0.0f;
		float engineOffsetZ = 0.0f;    ///< Emitter offsetVector.z: the engine's own fall
		float instanceOffsetZ = 0.0f;  ///< Emitter instanceOffsets[extraParam].z
		float fallPhase = -4180.0f;
	};

	class RainVertexShader
	{
	public:
		explicit RainVertexShader(bool a_vr) :
			eyeCount(a_vr ? 2u : 1u)
		{
			const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
			REQUIRE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &level, 1,
				D3D11_SDK_VERSION, device.put(), nullptr, context.put())));

			std::vector<D3D_SHADER_MACRO> defines{ { "VSHADER", "1" }, { "ENVCUBE", "1" }, { "RAIN", "1" }, { "REAL_RAIN", "1" } };
			if (a_vr)
				defines.push_back({ "VR", "1" });
			defines.push_back({ nullptr, nullptr });
			ShaderIncludes includes;
			winrt::com_ptr<ID3DBlob> code, errors;
			const auto source = std::filesystem::path(CPP_TEST_SOURCE_ROOT) / "package/Shaders/Particle.hlsl";
			const HRESULT compiled = D3DCompileFromFile(source.c_str(), defines.data(), &includes, "main", "vs_5_0", 0, 0, code.put(), errors.put());
			INFO((errors ? static_cast<const char*>(errors->GetBufferPointer()) : ""));
			REQUIRE(SUCCEEDED(compiled));

			REQUIRE(SUCCEEDED(D3DReflect(code->GetBufferPointer(), code->GetBufferSize(), __uuidof(ID3D11ShaderReflection), reflection.put_void())));
			REQUIRE(SUCCEEDED(device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, shader.put())));
			const D3D11_SO_DECLARATION_ENTRY output{ 0, "SV_POSITION", 0, 0, 4, 0 };
			const UINT outputStride = sizeof(Float4);
			REQUIRE(SUCCEEDED(device->CreateGeometryShaderWithStreamOutput(code->GetBufferPointer(), code->GetBufferSize(), &output, 1,
				&outputStride, 1, D3D11_SO_NO_RASTERIZED_STREAM, nullptr, streamOutput.put())));
			const D3D11_INPUT_ELEMENT_DESC elements[]{
				{ "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
				{ "TEXCOORD", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0 },
				{ "TEXCOORD", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 32, D3D11_INPUT_PER_VERTEX_DATA, 0 },
			};
			REQUIRE(SUCCEEDED(device->CreateInputLayout(elements, static_cast<UINT>(std::size(elements)), code->GetBufferPointer(), code->GetBufferSize(), layout.put())));

			D3D11_SHADER_DESC shaderDesc{};
			REQUIRE(SUCCEEDED(reflection->GetDesc(&shaderDesc)));
			for (UINT i = 0; i < shaderDesc.ConstantBuffers; ++i) {
				D3D11_SHADER_BUFFER_DESC bufferDesc{};
				REQUIRE(SUCCEEDED(reflection->GetConstantBufferByIndex(i)->GetDesc(&bufferDesc)));
				D3D11_SHADER_INPUT_BIND_DESC binding{};
				REQUIRE(SUCCEEDED(reflection->GetResourceBindingDescByName(bufferDesc.Name, &binding)));
				constants.push_back({ binding.BindPoint, std::vector<std::byte>(bufferDesc.Size) });
			}
		}

		/** @brief World Z of the drop at @p a_seed for each eye. */
		std::vector<float> DropWorldZ(const RainDraw& a_draw, const Float4& a_seed)
		{
			const float forwardShift = 0.5f * kCubeSize * std::sin(a_draw.pitchDegrees * std::numbers::pi_v<float> / 180.0f);
			const float composite = std::fmod(a_draw.engineOffsetZ - a_draw.cameraZ, kCubeSize);
			Set("fVars0", Float4{ 0.0f, 0.0f, composite - forwardShift + a_draw.instanceOffsetZ, 0.0f });
			Set("fVars1", Float4{ 0.0f, 0.0f, forwardShift, 1.0f });
			Set("fVars2", Float4{ kCubeSize });
			for (UINT eye = 0; eye < eyeCount; ++eye) {
				Set("WorldViewProj", std::array<Float4, 4>{ { { 1, 0, 0, 0 }, { 0, 1, 0, 0 }, { 0, 0, 1, a_draw.cameraZ + EyeShift(eye) }, { 0, 0, 0, 1 } } }, eye * sizeof(std::array<Float4, 4>));
				Set("CameraProj", std::array<Float4, 2>{ { { 1, 0, 0, 0 }, { 0, 1, 0, 0 } } }, eye * sizeof(std::array<Float4, 4>));
			}
			if (eyeCount > 1)
				Set("StereoEnabled", 1.0f);
			Set("RainRasterSize", std::array{ 1000.0f, 1000.0f });
			Set("RainEngineZOffset", a_draw.engineOffsetZ);
			Set("realRainSettings.Enable", 1u);
			Set("realRainSettings.FallPhase", a_draw.fallPhase);
			Set("realRainSettings.TextureRadiusScale", std::array{ 1.0f, 1.0f });
			Set("realRainSettings.RainRate", 10.0f);
			return Run(a_seed);
		}

	private:
		struct Constants
		{
			UINT slot;
			std::vector<std::byte> bytes;
		};

		// Tells the eyes' matrices apart, so a drop taken from the other eye's shows
		static float EyeShift(UINT a_eye) { return a_eye ? 7.0f : 0.0f; }

		static bool Named(std::string_view a_reflected, std::string_view a_name)
		{
			return a_reflected == a_name || (a_reflected.ends_with(a_name) && a_reflected.substr(0, a_reflected.size() - a_name.size()).ends_with("::"));
		}

		/** @brief Writes a constant, or "struct.member", at the offset the compiled shader gives it. */
		template <class T>
		void Set(std::string_view a_name, const T& a_value, size_t a_offset = 0)
		{
			const auto dot = a_name.find('.');
			for (UINT i = 0; i < constants.size(); ++i) {
				auto* buffer = reflection->GetConstantBufferByIndex(i);
				D3D11_SHADER_BUFFER_DESC bufferDesc{};
				REQUIRE(SUCCEEDED(buffer->GetDesc(&bufferDesc)));
				for (UINT v = 0; v < bufferDesc.Variables; ++v) {
					auto* variable = buffer->GetVariableByIndex(v);
					D3D11_SHADER_VARIABLE_DESC variableDesc{};
					REQUIRE(SUCCEEDED(variable->GetDesc(&variableDesc)));
					if (!Named(variableDesc.Name, a_name.substr(0, dot)))
						continue;
					size_t offset = variableDesc.StartOffset + a_offset;
					if (dot != std::string_view::npos) {
						D3D11_SHADER_TYPE_DESC memberDesc{};
						REQUIRE(SUCCEEDED(variable->GetType()->GetMemberTypeByName(std::string(a_name.substr(dot + 1)).c_str())->GetDesc(&memberDesc)));
						offset += memberDesc.Offset;
					}
					REQUIRE(offset + sizeof(T) <= constants[i].bytes.size());
					std::memcpy(constants[i].bytes.data() + offset, &a_value, sizeof(T));
					return;
				}
			}
			FAIL("Particle.hlsl has no constant " << a_name);
		}

		winrt::com_ptr<ID3D11Buffer> CreateBuffer(UINT a_size, D3D11_USAGE a_usage, UINT a_bind, UINT a_cpuAccess, const void* a_data)
		{
			const D3D11_BUFFER_DESC desc{ a_size, a_usage, a_bind, a_cpuAccess };
			const D3D11_SUBRESOURCE_DATA data{ a_data };
			winrt::com_ptr<ID3D11Buffer> buffer;
			REQUIRE(SUCCEEDED(device->CreateBuffer(&desc, a_data ? &data : nullptr, buffer.put())));
			return buffer;
		}

		std::vector<float> Run(const Float4& a_seed)
		{
			std::vector<winrt::com_ptr<ID3D11Buffer>> bound;
			for (const auto& [slot, bytes] : constants) {
				bound.push_back(CreateBuffer(static_cast<UINT>(bytes.size()), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, bytes.data()));
				ID3D11Buffer* buffer = bound.back().get();
				context->VSSetConstantBuffers(slot, 1, &buffer);
			}
			// Seed, unused UVs, and the leading corner, which sits at the drop itself while the streak has no length
			const std::array<Float4, 3> vertex{ a_seed, Float4{}, Float4{ 1.0f, 1.0f } };
			const auto vertices = CreateBuffer(sizeof(vertex), D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, vertex.data());
			const UINT outputSize = eyeCount * sizeof(Float4);
			const auto output = CreateBuffer(outputSize, D3D11_USAGE_DEFAULT, D3D11_BIND_STREAM_OUTPUT, 0, nullptr);
			const auto staging = CreateBuffer(outputSize, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, nullptr);

			ID3D11Buffer* vertexBuffer = vertices.get();
			ID3D11Buffer* outputBuffer = output.get();
			const UINT stride = sizeof(vertex), offset = 0;
			context->IASetInputLayout(layout.get());
			context->IASetVertexBuffers(0, 1, &vertexBuffer, &stride, &offset);
			context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
			context->VSSetShader(shader.get(), nullptr, 0);
			context->GSSetShader(streamOutput.get(), nullptr, 0);
			context->SOSetTargets(1, &outputBuffer, &offset);
			context->DrawInstanced(1, eyeCount, 0, 0);
			context->SOSetTargets(0, nullptr, nullptr);
			context->CopyResource(staging.get(), output.get());

			D3D11_MAPPED_SUBRESOURCE mapped{};
			REQUIRE(SUCCEEDED(context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped)));
			std::vector<float> worldZ(eyeCount);
			for (UINT eye = 0; eye < eyeCount; ++eye)
				worldZ[eye] = static_cast<const Float4*>(mapped.pData)[eye][2] - EyeShift(eye);
			context->Unmap(staging.get(), 0);
			return worldZ;
		}

		UINT eyeCount;
		winrt::com_ptr<ID3D11Device> device;
		winrt::com_ptr<ID3D11DeviceContext> context;
		winrt::com_ptr<ID3D11ShaderReflection> reflection;
		winrt::com_ptr<ID3D11VertexShader> shader;
		winrt::com_ptr<ID3D11GeometryShader> streamOutput;
		winrt::com_ptr<ID3D11InputLayout> layout;
		std::vector<Constants> constants;
	};

	constexpr std::array<Float4, 3> kSeeds{ { { 100.0f, 900.0f, 312.5f, 1.0f }, { 733.0f, 41.0f, 1204.0f, 1.0f }, { 1490.0f, 600.0f, 7.0f, 1.0f } } };
}

TEST_CASE("Raindrops stay put in the world as the camera moves and looks around", "[rain]")
{
	for (const bool vr : { false, true }) {
		CAPTURE(vr);
		RainVertexShader rain(vr);
		for (const auto& seed : kSeeds) {
			const float expected = rain.DropWorldZ({ .engineOffsetZ = 240.0f }, seed)[0];
			for (const float cameraZ : { -1200.0f, 0.0f, 450.0f, 28500.0f }) {
				for (const float pitchDegrees : { -75.0f, -15.0f, 0.0f, 40.0f }) {
					for (const float engineOffsetZ : { 0.0f, 735.0f, 1499.0f }) {
						CAPTURE(seed[2], cameraZ, pitchDegrees, engineOffsetZ);
						for (const float worldZ : rain.DropWorldZ({ cameraZ, pitchDegrees, engineOffsetZ }, seed))
							CHECK(std::abs(RealRainMotion::ShortestCubeStep(worldZ, expected, kCubeSize)) < kWorldTolerance);
					}
				}
			}
		}
	}
}

TEST_CASE("Raindrops fall with the fall phase and keep each storm layer's offset", "[rain]")
{
	RainVertexShader rain(true);
	const RainDraw start{ .cameraZ = 1200.0f, .pitchDegrees = 35.0f, .engineOffsetZ = 500.0f };
	for (const auto& seed : kSeeds) {
		const float startZ = rain.DropWorldZ(start, seed)[0];

		auto later = start;
		later.fallPhase -= 80.0f;
		later.engineOffsetZ = 90.0f;
		const float fallen = RealRainMotion::ShortestCubeStep(rain.DropWorldZ(later, seed)[0], startZ, kCubeSize);
		CHECK(fallen < 0.0f);
		// Fall speeds are eighths of the reference drop's, so 80 units of phase move a drop a multiple of 10
		CHECK(std::abs(std::remainder(fallen, 10.0f)) < kWorldTolerance);

		auto layer = start;
		layer.instanceOffsetZ = 375.0f;
		CHECK(RealRainMotion::ShortestCubeStep(rain.DropWorldZ(layer, seed)[0], startZ, kCubeSize) == Catch::Approx(375.0f).margin(kWorldTolerance));
	}
}
