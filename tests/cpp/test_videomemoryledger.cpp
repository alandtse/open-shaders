// Unit tests for the video memory totals behind the performance overlay's breakdown
// (src/Utils/VideoMemoryLedger.h, src/Utils/VideoMemorySize.h).

#include "Utils/VideoMemoryLedger.h"
#include "Utils/VideoMemorySize.h"

#include <catch2/catch_test_macros.hpp>

#include <optional>

using Util::VideoMemoryGroup;
using Util::VideoMemoryLedger;

namespace
{
	std::optional<uint64_t> BytesOf(const VideoMemoryLedger::Summary& a_summary, VideoMemoryGroup a_group, std::string_view a_owner = {})
	{
		for (const auto& row : a_summary.rows) {
			if (row.group == a_group && row.owner == a_owner)
				return row.bytes;
		}
		return std::nullopt;
	}
}

TEST_CASE("VideoMemoryLedger totals each owner, largest first", "[videomemory]")
{
	VideoMemoryLedger ledger;
	ledger.Add(1, { .group = VideoMemoryGroup::GameTextures, .bytes = 100 });
	ledger.Add(2, { .group = VideoMemoryGroup::GameTextures, .bytes = 50 });
	ledger.Add(3, { .group = VideoMemoryGroup::Module, .owner = "other", .bytes = 400 });

	const auto summary = ledger.Summarize();
	REQUIRE(summary.trackedBytes == 550);
	REQUIRE(ledger.TotalBytes() == 550);
	REQUIRE(summary.rows.size() == 2);
	REQUIRE(summary.rows[0].owner == "other");
	REQUIRE(summary.rows[1].bytes == 150);
	REQUIRE(summary.rows[1].count == 2);
}

TEST_CASE("VideoMemoryLedger moves only our own allocations when they are named", "[videomemory]")
{
	VideoMemoryLedger ledger;
	ledger.Add(1, { .group = VideoMemoryGroup::OpenShaders, .bytes = 64 });
	ledger.Add(2, { .group = VideoMemoryGroup::GameDepth, .bytes = 32 });
	ledger.Rename(1, "SSGI::Radiance");
	ledger.Rename(2, "ReverseZ::Depth");
	ledger.Rename(99, "Nobody::Home");

	const auto summary = ledger.Summarize();
	REQUIRE(summary.trackedBytes == 96);
	REQUIRE(summary.rows.size() == 2);
	REQUIRE(BytesOf(summary, VideoMemoryGroup::OpenShaders) == std::nullopt);
	REQUIRE(BytesOf(summary, VideoMemoryGroup::OpenShaders, "ScreenSpaceGI") == 64u);
	REQUIRE(BytesOf(summary, VideoMemoryGroup::GameDepth) == 32u);
	REQUIRE(ledger.Largest(2)[1].name == "ReverseZ::Depth");
}

TEST_CASE("VideoMemoryLedger drops an owner with its last allocation", "[videomemory]")
{
	VideoMemoryLedger ledger;
	ledger.Add(1, { .group = VideoMemoryGroup::OpenShaders, .bytes = 64 });
	ledger.Rename(1, "SSGI::Radiance");
	ledger.Remove(1);
	ledger.Remove(1);

	const auto summary = ledger.Summarize();
	REQUIRE(summary.rows.empty());
	REQUIRE(summary.trackedBytes == 0);
	REQUIRE(ledger.Largest(5).empty());
}

TEST_CASE("VideoMemoryLedger reports game targets that outlive a new setup", "[videomemory]")
{
	VideoMemoryLedger ledger;
	ledger.Add(1, { .group = VideoMemoryGroup::GameRenderTargets, .bytes = 10 });
	ledger.Add(2, { .group = VideoMemoryGroup::GameDepth, .bytes = 20 });
	ledger.Add(3, { .group = VideoMemoryGroup::GameTextures, .bytes = 40 });
	REQUIRE(ledger.Summarize().leftoverBytes == 0);

	ledger.BeginTargetSetup();
	REQUIRE(ledger.Summarize().leftoverBytes == 30);
	ledger.Remove(1);
	ledger.Add(4, { .group = VideoMemoryGroup::GameRenderTargets, .bytes = 10 });
	REQUIRE(ledger.Summarize().leftoverBytes == 20);

	ledger.BeginTargetSetup();
	REQUIRE(ledger.Summarize().leftoverBytes == 30);
	ledger.Remove(2);
	ledger.Remove(4);
	REQUIRE(ledger.Summarize().leftoverBytes == 0);
}

TEST_CASE("VideoMemoryLedger lists the largest allocations", "[videomemory]")
{
	VideoMemoryLedger ledger;
	for (uint64_t id = 1; id <= 5; ++id)
		ledger.Add(id, { .group = VideoMemoryGroup::GameTextures, .bytes = id * 10 });

	const auto largest = ledger.Largest(2);
	REQUIRE(largest.size() == 2);
	REQUIRE(largest[0].bytes == 50);
	REQUIRE(largest[1].bytes == 40);
	REQUIRE(ledger.Largest(100).size() == 5);
}

TEST_CASE("One owner's total merges its name prefixes", "[videomemory]")
{
	VideoMemoryLedger ledger;
	ledger.Add(1, { .group = VideoMemoryGroup::OpenShaders, .bytes = 64 });
	ledger.Add(2, { .group = VideoMemoryGroup::OpenShaders, .bytes = 32 });
	ledger.Rename(1, "SCM::Atlas");
	ledger.Rename(2, "LLF::Lights");

	REQUIRE(ledger.BytesOf(VideoMemoryGroup::OpenShaders, "LightLimitFix") == 96);
	REQUIRE(ledger.BytesOf(VideoMemoryGroup::Module, "LightLimitFix") == 0);
	ledger.Remove(1);
	ledger.Remove(2);
	REQUIRE(ledger.BytesOf(VideoMemoryGroup::OpenShaders, "LightLimitFix") == 0);
}

TEST_CASE("Texture size covers mips, compressed blocks and volumes", "[videomemory]")
{
	REQUIRE(Util::TextureBytes(DXGI_FORMAT_R16G16B16A16_FLOAT, 2560, 1440, 1, 1) == 2560ull * 1440 * 8);
	REQUIRE(Util::TextureBytes(DXGI_FORMAT_R8G8B8A8_UNORM, 4, 4, 1, 3) == 64 + 16 + 4);
	REQUIRE(Util::TextureBytes(DXGI_FORMAT_BC7_UNORM, 8, 8, 1, 4) == 64 + 16 + 16 + 16);
	REQUIRE(Util::TextureBytes(DXGI_FORMAT_R16_FLOAT, 4, 4, 4, 2) == 128 + 16);
	REQUIRE(Util::TextureBytes(DXGI_FORMAT_R32_TYPELESS, 4096, 4096, 1, 1) == 4096ull * 4096 * 4);
	REQUIRE(Util::TextureBytes(DXGI_FORMAT_UNKNOWN, 4, 4, 1, 1) == 0);
}

TEST_CASE("The game's resources are grouped by how they are bound", "[videomemory]")
{
	STATIC_REQUIRE(Util::GameGroup(D3D11_RESOURCE_DIMENSION_BUFFER, D3D11_BIND_UNORDERED_ACCESS) == VideoMemoryGroup::GameBuffers);
	STATIC_REQUIRE(Util::GameGroup(D3D11_RESOURCE_DIMENSION_TEXTURE2D, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE) == VideoMemoryGroup::GameDepth);
	STATIC_REQUIRE(Util::GameGroup(D3D11_RESOURCE_DIMENSION_TEXTURE2D, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE) == VideoMemoryGroup::GameRenderTargets);
	STATIC_REQUIRE(Util::GameGroup(D3D11_RESOURCE_DIMENSION_TEXTURE3D, D3D11_BIND_UNORDERED_ACCESS) == VideoMemoryGroup::GameRenderTargets);
	STATIC_REQUIRE(Util::GameGroup(D3D11_RESOURCE_DIMENSION_TEXTURE2D, D3D11_BIND_SHADER_RESOURCE) == VideoMemoryGroup::GameTextures);
}
