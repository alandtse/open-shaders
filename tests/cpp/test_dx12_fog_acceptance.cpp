#include "Features/DX12/NativeFogAcceptance.h"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>

using DX12Native::FogPublicationAccepted;
using DX12Native::FogPublicationStamp;
using DX12Native::FogReceiverGrid;
using DX12Native::kMaxFogPublicationAge;
using DX12Native::SameReceiverGrid;

namespace
{
	FogPublicationStamp Stamp(uint32_t a_receiverFrame)
	{
		return { .contextEpoch = 7, .sceneIdentity = 0x1000, .scope = 3, .cell = 0x14, .receiverFrame = a_receiverFrame };
	}
}

TEST_CASE("Fog publications are read for at most the publication age", "[dx12][fog]")
{
	const auto published = Stamp(100);
	CHECK(FogPublicationAccepted(published, Stamp(100)));
	CHECK(FogPublicationAccepted(published, Stamp(100 + kMaxFogPublicationAge)));
	CHECK_FALSE(FogPublicationAccepted(published, Stamp(101 + kMaxFogPublicationAge)));
	CHECK_FALSE(FogPublicationAccepted(published, Stamp(99)));
	CHECK(FogPublicationAccepted(Stamp(UINT32_MAX - 1), Stamp(0)));
}

TEST_CASE("Fog publications from another scope, scene, context or cell are refused", "[dx12][fog]")
{
	const auto published = Stamp(100);
	auto current = Stamp(101);
	current.scope = 4;
	CHECK_FALSE(FogPublicationAccepted(published, current));
	current = Stamp(101);
	current.sceneIdentity = 0x2000;
	CHECK_FALSE(FogPublicationAccepted(published, current));
	current = Stamp(101);
	current.contextEpoch = 8;
	CHECK_FALSE(FogPublicationAccepted(published, current));
	current = Stamp(101);
	current.cell = 0x15;
	CHECK_FALSE(FogPublicationAccepted(published, current));
}

TEST_CASE("Fog publications need the same receiver grid", "[dx12][fog]")
{
	const FogReceiverGrid published{ 160, 90, 64, { 1.0f, 2.0f, 3.0f, 4.0f }, false };
	auto current = published;
	CHECK(SameReceiverGrid(published, current));
	current.width = 161;
	CHECK_FALSE(SameReceiverGrid(published, current));
	current = published;
	current.height = 91;
	CHECK_FALSE(SameReceiverGrid(published, current));
	current = published;
	current.depth = 65;
	CHECK_FALSE(SameReceiverGrid(published, current));
	current = published;
	current.slices.w = 4.5f;
	CHECK_FALSE(SameReceiverGrid(published, current));
	current = published;
	current.distanceSlices = true;
	CHECK_FALSE(SameReceiverGrid(published, current));
}

TEST_CASE("Fog publications need the same, fresh character casters", "[dx12][fog]")
{
	auto published = Stamp(100);
	published.characterFrame = 100;
	published.hasCharacters = true;
	auto current = Stamp(100 + kMaxFogPublicationAge);
	CHECK_FALSE(FogPublicationAccepted(published, current));
	current.hasCharacters = true;
	CHECK(FogPublicationAccepted(published, current));
	published.characterFrame = 99;
	CHECK_FALSE(FogPublicationAccepted(published, current));
	published.hasCharacters = false;
	current.hasCharacters = false;
	CHECK(FogPublicationAccepted(published, current));
}

TEST_CASE("Fog publications cannot cross shadow mode generations", "[dx12][fog]")
{
	auto published = Stamp(100);
	published.modeRevision = 1;
	auto current = published;
	CHECK(FogPublicationAccepted(published, current));
	current.modeRevision = 2;
	CHECK_FALSE(FogPublicationAccepted(published, current));
	current.modeRevision = 3;
	CHECK_FALSE(FogPublicationAccepted(published, current));
}
