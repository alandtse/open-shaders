// Unit tests for HookJumpChain::Walk, which follows the hook jumps written over a function's entry.

#include "Features/LightLimitFix/HookJumpChain.h"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

namespace
{
	constexpr std::uintptr_t kBase = 0x10000;

	struct Code
	{
		std::array<std::uint8_t, 256> bytes{};

		bool Read(std::uintptr_t a_address, void* a_out, std::size_t a_size) const
		{
			if (a_address < kBase || a_address + a_size > kBase + bytes.size())
				return false;
			std::memcpy(a_out, bytes.data() + (a_address - kBase), a_size);
			return true;
		}

		void Jump(std::size_t a_at, std::size_t a_to)
		{
			bytes[a_at] = 0xE9;
			const auto displacement = static_cast<std::int32_t>(static_cast<std::intptr_t>(a_to) - static_cast<std::intptr_t>(a_at + 5));
			std::memcpy(bytes.data() + a_at + 1, &displacement, sizeof(displacement));
		}

		void IndirectJump(std::size_t a_at, std::size_t a_slot, std::uintptr_t a_target)
		{
			bytes[a_at] = 0xFF;
			bytes[a_at + 1] = 0x25;
			const auto displacement = static_cast<std::int32_t>(static_cast<std::intptr_t>(a_slot) - static_cast<std::intptr_t>(a_at + 6));
			std::memcpy(bytes.data() + a_at + 2, &displacement, sizeof(displacement));
			std::memcpy(bytes.data() + a_slot, &a_target, sizeof(a_target));
		}
	};

	std::vector<std::uintptr_t> Targets(const Code& a_code, std::uintptr_t a_entry)
	{
		std::vector<std::uintptr_t> targets;
		const bool stopped = HookJumpChain::Walk(
			a_entry, [&](std::uintptr_t a, void* o, std::size_t s) { return a_code.Read(a, o, s); },
			[&](std::uintptr_t t) {
				targets.push_back(t);
				return false;
			});
		CHECK_FALSE(stopped);
		return targets;
	}
}

TEST_CASE("An entry that is no jump has no targets", "[HookJumpChain]")
{
	Code code;
	code.bytes[0] = 0x48;
	CHECK(Targets(code, kBase).empty());
}

TEST_CASE("A relative jump forward and backward is followed", "[HookJumpChain]")
{
	Code code;
	code.Jump(64, 200);
	CHECK(Targets(code, kBase + 64) == std::vector<std::uintptr_t>{ kBase + 200 });
	Code back;
	back.Jump(200, 16);
	CHECK(Targets(back, kBase + 200) == std::vector<std::uintptr_t>{ kBase + 16 });
}

TEST_CASE("A relative jump into an indirect gate is followed to the gate's target", "[HookJumpChain]")
{
	Code code;
	code.Jump(0, 32);
	code.IndirectJump(32, 38, 0x7FF812345678);
	CHECK(Targets(code, kBase) == std::vector<std::uintptr_t>{ kBase + 32, 0x7FF812345678 });
}

TEST_CASE("An indirect jump written straight over the entry is followed", "[HookJumpChain]")
{
	Code code;
	code.IndirectJump(0, 6, kBase + 100);
	code.Jump(100, 150);
	CHECK(Targets(code, kBase) == std::vector<std::uintptr_t>{ kBase + 100, kBase + 150 });
}

TEST_CASE("The walk stops where the visitor asks and after kMaxJumps", "[HookJumpChain]")
{
	Code code;
	code.Jump(0, 10);
	code.Jump(10, 20);
	code.Jump(20, 30);
	code.Jump(30, 40);
	code.Jump(40, 50);
	CHECK(Targets(code, kBase).size() == HookJumpChain::kMaxJumps);
	const bool stopped = HookJumpChain::Walk(
		kBase, [&](std::uintptr_t a, void* o, std::size_t s) { return code.Read(a, o, s); },
		[](std::uintptr_t t) { return t == kBase + 20; });
	CHECK(stopped);
}

TEST_CASE("Unreadable bytes end the walk", "[HookJumpChain]")
{
	Code code;
	code.bytes[254] = 0xE9;
	CHECK(Targets(code, kBase + 254).empty());
	Code gate;
	gate.bytes[0] = 0xFF;
	gate.bytes[1] = 0x25;
	const std::int32_t outside = 4096;
	std::memcpy(gate.bytes.data() + 2, &outside, sizeof(outside));
	CHECK(Targets(gate, kBase).empty());
}
