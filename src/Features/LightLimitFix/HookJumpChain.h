#pragma once

#include <cstddef>
#include <cstdint>

namespace HookJumpChain
{
	inline constexpr std::uint32_t kMaxJumps = 4;

	/**
	 * @brief Follows the hook jumps written over a function's entry: JMP rel32 (E9) and JMP [rip+disp32] (FF 25), at most kMaxJumps.
	 * @param a_read bool(std::uintptr_t address, void* out, std::size_t size): copies code bytes, false where they cannot be read.
	 * @param a_visit bool(std::uintptr_t target): called with each jump's target in order; returning true stops the walk.
	 * @return True when a_visit stopped the walk.
	 */
	template <class Read, class Visit>
	[[nodiscard]] bool Walk(std::uintptr_t a_address, Read&& a_read, Visit&& a_visit)
	{
		for (std::uint32_t i = 0; i < kMaxJumps; ++i) {
			std::uint8_t opcode[2]{};
			std::int32_t displacement = 0;
			if (!a_read(a_address, opcode, 1))
				return false;
			if (opcode[0] == 0xE9) {
				if (!a_read(a_address + 1, &displacement, sizeof(displacement)))
					return false;
				a_address += 5 + static_cast<std::intptr_t>(displacement);
			} else if (opcode[0] == 0xFF && a_read(a_address, opcode, 2) && opcode[1] == 0x25) {
				std::uintptr_t target = 0;
				if (!a_read(a_address + 2, &displacement, sizeof(displacement)) ||
					!a_read(a_address + 6 + static_cast<std::intptr_t>(displacement), &target, sizeof(target)))
					return false;
				a_address = target;
			} else {
				return false;
			}
			if (a_visit(a_address))
				return true;
		}
		return false;
	}
}
