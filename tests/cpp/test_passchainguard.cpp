// Unit tests for the bounded cycle walker that guards SCM shadow renders against a cyclic
// BSRenderPass chain (src/Features/LightLimitFix/PassChainGuard.h).

#include "Features/LightLimitFix/PassChainGuard.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <thread>
#include <vector>

using PassChainGuard::Verdict;
using PassChainGuard::Walk;

namespace
{
	struct Node
	{
		const Node* next = nullptr;
	};

	constexpr auto kNext = [](const Node* n) { return n->next; };

	// Builds a chain of `count` nodes; `loopTo` >= 0 links the last node back to that index.
	std::vector<Node> MakeChain(size_t count, int loopTo = -1)
	{
		std::vector<Node> nodes(count);
		for (size_t i = 0; i + 1 < count; ++i)
			nodes[i].next = &nodes[i + 1];
		if (loopTo >= 0 && count > 0)
			nodes[count - 1].next = &nodes[static_cast<size_t>(loopTo)];
		return nodes;
	}
}

TEST_CASE("Walk accepts empty and acyclic chains", "[llf][passguard]")
{
	REQUIRE(Walk<Node>(nullptr, kNext, 64) == Verdict::Clean);

	auto one = MakeChain(1);
	REQUIRE(Walk(&one[0], kNext, 64) == Verdict::Clean);

	auto hundred = MakeChain(100);
	uint32_t steps = 0;
	REQUIRE(Walk(&hundred[0], kNext, 4096, &steps) == Verdict::Clean);
	REQUIRE(steps == 100);
}

TEST_CASE("Walk detects self loops and short rings", "[llf][passguard]")
{
	auto self = MakeChain(1, 0);
	REQUIRE(Walk(&self[0], kNext, 64) == Verdict::Cycle);

	auto two = MakeChain(2, 0);
	REQUIRE(Walk(&two[0], kNext, 64) == Verdict::Cycle);
}

TEST_CASE("Walk detects the nine-pass ring seen in the SCM hang", "[llf][passguard]")
{
	auto ring = MakeChain(9, 0);
	REQUIRE(Walk(&ring[0], kNext, 8192) == Verdict::Cycle);
}

TEST_CASE("Walk detects a ring entered mid-chain (rho shape)", "[llf][passguard]")
{
	auto rho = MakeChain(14, 5);
	REQUIRE(Walk(&rho[0], kNext, 8192) == Verdict::Cycle);
}

TEST_CASE("Walk detects a ring from any entry node", "[llf][passguard]")
{
	auto ring = MakeChain(9, 0);
	for (auto& node : ring)
		REQUIRE(Walk(&node, kNext, 8192) == Verdict::Cycle);
}

TEST_CASE("Walk terminates at the cap and fails open on long chains", "[llf][passguard]")
{
	auto longChain = MakeChain(1000);
	uint32_t steps = 0;
	REQUIRE(Walk(&longChain[0], kNext, 100, &steps) == Verdict::CapExceeded);
	REQUIRE(steps <= 100);

	// A ring larger than the cap cannot be proven within it; the caller must fail open.
	auto bigRing = MakeChain(1000, 0);
	REQUIRE(Walk(&bigRing[0], kNext, 100) == Verdict::CapExceeded);

	// A legitimately long chain inside the cap is still accepted.
	auto legit = MakeChain(5000);
	REQUIRE(Walk(&legit[0], kNext, 8192) == Verdict::Clean);
}

using PassChainGuard::FindCycleClosingNode;

namespace
{
	// Severs the closing link and returns how many nodes are then reachable from `head`.
	uint32_t SeverAndCount(std::vector<Node>& nodes, const Node* closing)
	{
		const_cast<Node*>(closing)->next = nullptr;
		uint32_t steps = 0;
		REQUIRE(Walk(&nodes[0], kNext, 8192, &steps) == Verdict::Clean);
		return steps;
	}
}

TEST_CASE("FindCycleClosingNode returns null for acyclic chains", "[llf][passguard]")
{
	REQUIRE(FindCycleClosingNode<Node>(nullptr, kNext, 64) == nullptr);

	auto chain = MakeChain(50);
	REQUIRE(FindCycleClosingNode(&chain[0], kNext, 4096) == nullptr);
}

TEST_CASE("FindCycleClosingNode finds the node that closes the nine-pass ring", "[llf][passguard]")
{
	auto ring = MakeChain(9, 0);
	const Node* closing = FindCycleClosingNode(&ring[0], kNext, 8192);
	REQUIRE(closing == &ring[8]);
	REQUIRE(SeverAndCount(ring, closing) == 9);
}

TEST_CASE("FindCycleClosingNode repairs a tail leading into a ring", "[llf][passguard]")
{
	auto rho = MakeChain(14, 5);
	const Node* closing = FindCycleClosingNode(&rho[0], kNext, 8192);
	REQUIRE(closing == &rho[13]);
	REQUIRE(SeverAndCount(rho, closing) == 14);
}

TEST_CASE("FindCycleClosingNode handles a self loop", "[llf][passguard]")
{
	auto self = MakeChain(1, 0);
	const Node* closing = FindCycleClosingNode(&self[0], kNext, 64);
	REQUIRE(closing == &self[0]);
	REQUIRE(SeverAndCount(self, closing) == 1);
}

TEST_CASE("FindCycleClosingNode gives up beyond the cap", "[llf][passguard]")
{
	auto bigRing = MakeChain(1000, 0);
	REQUIRE(FindCycleClosingNode(&bigRing[0], kNext, 100) == nullptr);
}

TEST_CASE("Successor reads never exceed the cap", "[llf][passguard]")
{
	auto bigRing = MakeChain(1000, 0);
	auto longChain = MakeChain(1000);
	uint32_t reads = 0;
	const auto counting = [&reads](const Node* n) {
		++reads;
		return n->next;
	};

	for (const uint32_t cap : { 1u, 7u, 100u }) {
		reads = 0;
		Walk(&longChain[0], counting, cap);
		REQUIRE(reads <= cap);

		reads = 0;
		Walk(&bigRing[0], counting, cap);
		REQUIRE(reads <= cap);

		reads = 0;
		FindCycleClosingNode(&bigRing[0], counting, cap);
		REQUIRE(reads <= cap);
	}
}

TEST_CASE("Walk accepts a chain whose end is read exactly at the cap", "[llf][passguard]")
{
	auto chain = MakeChain(50);
	REQUIRE(Walk(&chain[0], kNext, 50) == Verdict::Clean);
	REQUIRE(Walk(&chain[0], kNext, 49) == Verdict::CapExceeded);
}

TEST_CASE("Only unconsumed shadow batches are cleared across frames and scene resets", "[llf][passguard]")
{
	PassChainGuard::PendingShadowBatches<2> batches;
	Node sun, local;
	int clears = 0;
	auto clear = [&] { ++clears; return true; };

	REQUIRE(batches.PrepareAccumulation(&sun, 1, clear));
	batches.CompleteAccumulation(&sun, 1, 0, 1);
	REQUIRE_FALSE(batches.PrepareAccumulation(&sun, 1, clear));
	REQUIRE(batches.PrepareAccumulation(&local, 1, clear));
	batches.CompleteAccumulation(&local, 1, 0, 1);
	REQUIRE(batches.TakeForRender(&local, 1, true).ready);
	REQUIRE(batches.PrepareAccumulation(&local, 2, clear));
	batches.CompleteAccumulation(&local, 2, 0, 1);
	REQUIRE(clears == 0);
	REQUIRE_FALSE(batches.TakeForRender(&sun, 2, true).ready);
	REQUIRE(clears == 0);
	REQUIRE(batches.PrepareAccumulation(&sun, 2, clear));
	batches.CompleteAccumulation(&sun, 2, 0, 1);
	REQUIRE(clears == 1);

	batches.Invalidate();
	REQUIRE_FALSE(batches.TakeForRender(&local, 2, true).ready);
	REQUIRE(clears == 1);
	REQUIRE_FALSE(batches.PrepareAccumulation(&local, 2, [] { return false; }));
	REQUIRE_FALSE(batches.TakeForRender(&local, 2, true).ready);
	REQUIRE(batches.PrepareAccumulation(&local, 2, clear));
	batches.CompleteAccumulation(&local, 2, 0, 1);
	REQUIRE(batches.TakeForRender(&local, 2, true).ready);
	REQUIRE(batches.PrepareAccumulation(&local, 2, clear));
	batches.CompleteAccumulation(&local, 2, 0, 1);
	REQUIRE(batches.PrepareAccumulation(&sun, 2, clear));
	batches.CompleteAccumulation(&sun, 2, 0, 1);
	REQUIRE(clears == 3);
	REQUIRE(batches.TakeForRender(&sun, 2, true).ready);
	REQUIRE(clears == 3);
}

TEST_CASE("Abandoned lights cannot exhaust the shadow batch history", "[llf][passguard]")
{
	PassChainGuard::PendingShadowBatches<1> batches;
	Node oldLight, newLight;
	auto clear = [] { return true; };
	REQUIRE(batches.PrepareAccumulation(&oldLight, 1, clear));
	batches.CompleteAccumulation(&oldLight, 1, 0, 1);
	REQUIRE_FALSE(batches.PrepareAccumulation(&newLight, 1, clear));
	REQUIRE_FALSE(batches.TakeForRender(&newLight, 1, true).ready);
	REQUIRE(batches.PrepareAccumulation(&newLight, 2, clear));
	batches.CompleteAccumulation(&newLight, 2, 0, 1);
	REQUIRE_FALSE(batches.TakeForRender(&oldLight, 2, true).ready);
	REQUIRE(batches.TakeForRender(&newLight, 2, true).ready);
	REQUIRE_FALSE(batches.PrepareAccumulation(&oldLight, 3, [] { return false; }));
	REQUIRE(batches.PrepareAccumulation(&oldLight, 3, clear));
	batches.CompleteAccumulation(&oldLight, 3, 0, 1);
	batches.Invalidate();
	REQUIRE_FALSE(batches.TakeForRender(&oldLight, 3, true).ready);
}

TEST_CASE("A scene reset drains nested engine readers and refuses new shadow draws", "[llf][passguard]")
{
	PassChainGuard::ShadowSceneGate scene;
	using Reader = PassChainGuard::ShadowSceneGate::Reader;
	using Reset = PassChainGuard::ShadowSceneGate::Reset;
	std::atomic<bool> entered = false;
	std::jthread writer;
	{
		Reader outer(scene);
		REQUIRE(outer);
		Reader nested(scene);
		REQUIRE(nested);
		CHECK(scene.Busy());
		writer = std::jthread([&] {
			Reset reset(scene);
			entered = true;
		});
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (Reader{ scene } && std::chrono::steady_clock::now() < deadline)
			std::this_thread::yield();
		CHECK_FALSE(Reader{ scene });
		CHECK_FALSE(entered.load());
	}
	writer.join();
	CHECK(entered.load());
	CHECK_FALSE(scene.Busy());
	{
		Reset reset(scene);
		CHECK_FALSE(Reader{ scene });
		CHECK_FALSE(scene.Busy());
	}
	CHECK(Reader{ scene });
}

TEST_CASE("Skipped shadow draws advance the engine cursor without touching stale lights", "[llf][passguard]")
{
	PassChainGuard::PendingShadowBatches<2> batches;
	Node sun, local, missing;
	int draws = 0;
	uint32_t index = 0;
	auto draw = [&] { ++draws; };
	auto clear = [] { return true; };
	REQUIRE(batches.PrepareAccumulation(&sun, 1, clear));
	batches.CompleteAccumulation(&sun, 1, 0, 1);
	REQUIRE(batches.PrepareAccumulation(&local, 1, clear));
	batches.CompleteAccumulation(&local, 1, 1, 3);

	batches.TakeForRender(&sun, 1, false).RenderOrSkip(index, draw);
	CHECK(index == 1);
	batches.TakeForRender(&local, 1, false).RenderOrSkip(index, draw);
	CHECK(index == 3);
	CHECK_FALSE(batches.TakeForRender(&local, 1, true).ready);
	batches.TakeForRender(&missing, 1, true).RenderOrSkip(index, draw);
	CHECK(index == 4);
	batches.Invalidate();
	batches.TakeForRender(&local, 2, true).RenderOrSkip(index, draw);
	CHECK(index == 6);
	index = UINT32_MAX - 1;
	batches.TakeForRender(&local, 2, true).RenderOrSkip(index, draw);
	CHECK(index == UINT32_MAX);
	CHECK(draws == 0);
	int clears = 0;
	CHECK(batches.PrepareAccumulation(&local, 2, [&] { ++clears; return true; }));
	CHECK(clears == 1);
}

TEST_CASE("Shadow rendering preserves engine progress and covers empty or unadvanced batches", "[llf][passguard]")
{
	PassChainGuard::PendingShadowBatches<1> batches;
	Node light;
	int draws = 0;
	uint32_t index = 7;
	auto clear = [] { return true; };
	REQUIRE(batches.PrepareAccumulation(&light, 1, clear));
	batches.CompleteAccumulation(&light, 1, 7, 9);
	batches.TakeForRender(&light, 1, true).RenderOrSkip(index, [&] {
		++draws;
		index += 3;
	});
	CHECK(index == 10);
	REQUIRE(batches.PrepareAccumulation(&light, 2, clear));
	batches.CompleteAccumulation(&light, 2, 10, 12);
	batches.TakeForRender(&light, 2, true).RenderOrSkip(index, [&] { ++draws; });
	CHECK(index == 12);
	REQUIRE(batches.PrepareAccumulation(&light, 3, clear));
	batches.CompleteAccumulation(&light, 3, 12, 12);
	batches.TakeForRender(&light, 3, false).RenderOrSkip(index, [&] { ++draws; });
	CHECK(index == 13);
	CHECK(draws == 2);
}

TEST_CASE("An in-flight shadow batch cannot be drawn, cleared or evicted", "[llf][passguard]")
{
	PassChainGuard::PendingShadowBatches<1> batches;
	Node light, other;
	int clears = 0;
	auto clear = [&] { ++clears; return true; };
	REQUIRE(batches.PrepareAccumulation(&light, 1, clear));
	CHECK_FALSE(batches.TakeForRender(&light, 1, true).ready);
	batches.Invalidate();
	CHECK_FALSE(batches.PrepareAccumulation(&light, 2, clear));
	CHECK_FALSE(batches.PrepareAccumulation(&other, 2, clear));
	CHECK(clears == 0);
	batches.CompleteAccumulation(&light, 1, 0, 2);
	CHECK_FALSE(batches.TakeForRender(&light, 1, true).ready);
	CHECK(batches.PrepareAccumulation(&light, 2, clear));
	CHECK(clears == 1);
}
