#include "Utils/StagingReadbackRing.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <thread>
#include <vector>

namespace Util
{
	void SetResourceName(ID3D11DeviceChild*, const char*, ...) {}
}

namespace
{
	/** @brief How long to wait for WARP to finish copies a test expects to read back. */
	constexpr auto kReadbackTimeout = std::chrono::seconds(10);
	/** @brief How long to keep polling when a test expects nothing to be read back. */
	constexpr auto kNoReadbackWindow = std::chrono::milliseconds(100);

	struct Device
	{
		Device()
		{
			const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
			REQUIRE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &level, 1,
				D3D11_SDK_VERSION, device.put(), nullptr, context.put())));
			const D3D11_BUFFER_DESC sourceDesc{ sizeof(std::uint32_t), D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE };
			REQUIRE(SUCCEEDED(device->CreateBuffer(&sourceDesc, nullptr, source.put())));
		}

		/** @brief Writes @p a_value into the GPU source buffer and copies it into resource @p a_index of @p a_slot. */
		template <class Slot>
		void CopyValue(Slot& a_slot, std::uint32_t a_value, std::size_t a_index = 0)
		{
			context->UpdateSubresource(source.get(), 0, nullptr, &a_value, 0, 0);
			context->CopyResource(a_slot.resources[a_index].get(), source.get());
		}

		winrt::com_ptr<ID3D11Device> device;
		winrt::com_ptr<ID3D11DeviceContext> context;
		winrt::com_ptr<ID3D11Buffer> source;
	};

	constexpr D3D11_BUFFER_DESC kStagingDesc{ sizeof(std::uint32_t), D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ };

	std::uint32_t Read(const D3D11_MAPPED_SUBRESOURCE& a_mapped)
	{
		return *static_cast<const std::uint32_t*>(a_mapped.pData);
	}

	/** @brief Polls until @p a_expected results arrive or @p a_timeout passes, flushing between attempts so WARP finishes the copies. */
	template <class Ring, class Callback>
	HRESULT PollUntil(Ring& a_ring, ID3D11DeviceContext* a_context, std::size_t a_expected, std::size_t& a_received, Callback&& a_callback,
		const typename Ring::PollOptions& a_options = {}, std::chrono::milliseconds a_timeout = kReadbackTimeout)
	{
		HRESULT result = S_OK;
		const auto deadline = std::chrono::steady_clock::now() + a_timeout;
		while (a_received < a_expected && std::chrono::steady_clock::now() < deadline) {
			a_context->Flush();
			if (const HRESULT polled = a_ring.Poll(a_context, a_callback, a_options); FAILED(polled))
				result = polled;
			std::this_thread::yield();
		}
		return result;
	}
}

TEST_CASE("StagingReadbackRing reads slots oldest first with their metadata", "[readback]")
{
	Device d;
	Util::StagingReadbackRing<ID3D11Buffer, 3, std::uint32_t> ring;
	ring.Create(d.device.get(), kStagingDesc, "Test::Readback%zu");
	REQUIRE(ring.Created());

	for (std::uint32_t value : { 10u, 20u, 30u }) {
		auto* slot = ring.Acquire();
		REQUIRE(slot);
		d.CopyValue(*slot, value);
		slot->meta = value + 1;
		ring.Submit(*slot, value);
	}
	CHECK(ring.Acquire() == nullptr);

	std::vector<std::uint32_t> values;
	std::size_t received = 0;
	const HRESULT result = PollUntil(ring, d.context.get(), 3, received, [&](const auto& a_slot, auto a_mapped) {
		CHECK(a_slot.meta == Read(a_mapped[0]) + 1);
		CHECK(a_slot.frame == Read(a_mapped[0]));
		values.push_back(Read(a_mapped[0]));
		++received;
	},
		{ .stopAtBusy = true });
	CHECK(result == S_OK);
	CHECK(values == std::vector<std::uint32_t>{ 10u, 20u, 30u });
	CHECK(ring.Acquire() != nullptr);
}

TEST_CASE("StagingReadbackRing maps every resource of a slot together", "[readback]")
{
	Device d;
	Util::StagingReadbackRing<ID3D11Buffer, 2, std::monostate, 2> ring;
	ring.Create(d.device.get(), kStagingDesc, "Test::First%zu", 0);
	ring.Create(d.device.get(), kStagingDesc, "Test::Second%zu", 1);

	auto* slot = ring.Acquire();
	REQUIRE(slot);
	d.CopyValue(*slot, 7u, 0);
	d.CopyValue(*slot, 9u, 1);
	ring.Submit(*slot, 0);

	std::size_t received = 0;
	PollUntil(ring, d.context.get(), 1, received, [&](const auto&, auto a_mapped) {
		CHECK(Read(a_mapped[0]) == 7u);
		CHECK(Read(a_mapped[1]) == 9u);
		++received;
	});
	CHECK(received == 1);
}

TEST_CASE("StagingReadbackRing leaves slots younger than the minimum age pending", "[readback]")
{
	Device d;
	Util::StagingReadbackRing<ID3D11Buffer, 2> ring;
	ring.Create(d.device.get(), kStagingDesc, "Test::Readback%zu");
	auto* slot = ring.Acquire();
	REQUIRE(slot);
	d.CopyValue(*slot, 5u);
	ring.Submit(*slot, 100);

	std::size_t received = 0;
	const auto count = [&](const auto&, auto) { ++received; };
	PollUntil(ring, d.context.get(), 1, received, count, { .minimumAge = 3, .currentFrame = 102 }, kNoReadbackWindow);
	CHECK(received == 0);
	PollUntil(ring, d.context.get(), 1, received, count, { .minimumAge = 3, .currentFrame = 103 });
	CHECK(received == 1);
}

TEST_CASE("StagingReadbackRing Reset drops pending slots unread", "[readback]")
{
	Device d;
	Util::StagingReadbackRing<ID3D11Buffer, 1> ring;
	ring.Create(d.device.get(), kStagingDesc, "Test::Readback%zu");
	auto* slot = ring.Acquire();
	REQUIRE(slot);
	d.CopyValue(*slot, 1u);
	ring.Submit(*slot, 0);
	REQUIRE(ring.Acquire() == nullptr);

	ring.Reset();
	CHECK(ring.Acquire() == slot);
	std::size_t received = 0;
	PollUntil(ring, d.context.get(), 1, received, [&](const auto&, auto) { ++received; }, {}, kNoReadbackWindow);
	CHECK(received == 0);
}

namespace
{
	/** @brief Copies one texel from a default-usage texture created from @p a_desc through a one-slot ring and checks it. */
	template <class Texture, class Desc, class CreateSource>
	void CheckTextureReadback(Device& a_device, Desc a_desc, CreateSource&& a_createSource)
	{
		constexpr std::uint32_t kValue = 42u;
		winrt::com_ptr<Texture> source;
		REQUIRE(SUCCEEDED(a_createSource(a_desc, source.put())));
		a_device.context->UpdateSubresource(source.get(), 0, nullptr, &kValue, sizeof(kValue), sizeof(kValue));
		a_desc.Usage = D3D11_USAGE_STAGING;
		a_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		Util::StagingReadbackRing<Texture, 1> ring;
		ring.Create(a_device.device.get(), a_desc, "Test::Readback%zu");
		auto* slot = ring.Acquire();
		REQUIRE(slot);
		a_device.context->CopyResource(slot->resources[0].get(), source.get());
		ring.Submit(*slot, 0);
		std::size_t received = 0;
		PollUntil(ring, a_device.context.get(), 1, received, [&](const auto&, auto a_mapped) {
			CHECK(Read(a_mapped[0]) == kValue);
			++received;
		});
		CHECK(received == 1);
	}
}

TEST_CASE("StagingReadbackRing reads back 1D and 3D textures", "[readback]")
{
	Device d;
	SECTION("1D")
	{
		CheckTextureReadback<ID3D11Texture1D>(d, D3D11_TEXTURE1D_DESC{ 1, 1, 1, DXGI_FORMAT_R32_UINT, D3D11_USAGE_DEFAULT },
			[&](const auto& a_desc, ID3D11Texture1D** a_out) { return d.device->CreateTexture1D(&a_desc, nullptr, a_out); });
	}
	SECTION("3D")
	{
		CheckTextureReadback<ID3D11Texture3D>(d, D3D11_TEXTURE3D_DESC{ 1, 1, 1, 1, DXGI_FORMAT_R32_UINT, D3D11_USAGE_DEFAULT },
			[&](const auto& a_desc, ID3D11Texture3D** a_out) { return d.device->CreateTexture3D(&a_desc, nullptr, a_out); });
	}
}

TEST_CASE("StagingReadbackRing frees a slot whose Map fails outright and reports the failure", "[readback]")
{
	Device d;
	Util::StagingReadbackRing<ID3D11Buffer, 1> ring;
	constexpr D3D11_BUFFER_DESC unmappable{ sizeof(std::uint32_t), D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE };
	ring.Create(d.device.get(), unmappable, "Test::Unmappable%zu");
	auto* slot = ring.Acquire();
	REQUIRE(slot);
	ring.Submit(*slot, 0);

	bool called = false;
	const HRESULT result = ring.Poll(d.context.get(), [&](const auto&, auto) { called = true; });
	CHECK(FAILED(result));
	CHECK(result != DXGI_ERROR_WAS_STILL_DRAWING);
	CHECK_FALSE(called);
	CHECK(ring.Acquire() == slot);
}
