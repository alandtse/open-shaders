// Unit tests for Util::ReadChildSlot, which keeps collision walks inside a child array the game may be resizing.

#include "Utils/ChildSlots.h"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <utility>
#include <vector>

namespace
{
	struct Child
	{
		std::uint64_t payload = 0;
	};

	struct Slot
	{
		Child* child = nullptr;
		Child* get() const { return child; }
	};

	struct Children
	{
		std::vector<Slot> storage;
		std::uint16_t used = 0;
		std::uint16_t usedAfterStorageRead = 0;
		bool released = false;
		mutable bool storageRead = false;

		explicit Children(std::vector<Slot> a_storage) :
			storage(std::move(a_storage)), used(static_cast<std::uint16_t>(storage.size())), usedAfterStorageRead(used) {}

		std::uint16_t free_idx() const { return storageRead ? usedAfterStorageRead : used; }
		std::uint16_t capacity() const { return static_cast<std::uint16_t>(storage.size()); }
		const Slot* begin() const
		{
			storageRead = true;
			return released ? nullptr : storage.data();
		}
	};
}

TEST_CASE("A used slot returns its child", "[utils][collision]")
{
	Child first, second;
	const Children children({ { &first }, { &second } });
	CHECK(Util::ReadChildSlot(children, 0) == &first);
	CHECK(Util::ReadChildSlot(children, 1) == &second);
}

TEST_CASE("A detached child leaves an empty slot", "[utils][collision]")
{
	const Children children({ {} });
	CHECK(Util::ReadChildSlot(children, 0) == nullptr);
}

TEST_CASE("A slot past the used count is never read from storage", "[utils][collision]")
{
	Child child;
	Children children({ { &child }, { &child } });
	children.used = 1;
	children.usedAfterStorageRead = 1;
	CHECK(Util::ReadChildSlot(children, 1) == nullptr);
	CHECK_FALSE(children.storageRead);
}

TEST_CASE("Released storage yields no child while the count is still set", "[utils][collision]")
{
	Child child;
	Children children({ { &child } });
	children.released = true;
	CHECK(Util::ReadChildSlot(children, 0) == nullptr);
}

TEST_CASE("A count that shrinks during the read rejects the slot", "[utils][collision]")
{
	Child child;
	Children children({ { &child }, { &child } });
	children.usedAfterStorageRead = 1;
	CHECK(Util::ReadChildSlot(children, 1) == nullptr);
}

TEST_CASE("Data that cannot be an object address is not returned as a child", "[utils][collision]")
{
	constexpr std::uintptr_t kIndexBufferData = 0x0003000200010000ull;
	const Children children({ { reinterpret_cast<Child*>(kIndexBufferData) } });
	CHECK(Util::ReadChildSlot(children, 0) == nullptr);
}

TEST_CASE("A walk visits the used slots only and skips empty ones", "[utils][collision]")
{
	Child first, second, pastTheEnd;
	Children children({ { &first }, {}, { &second }, { &pastTheEnd } });
	children.used = 3;
	children.usedAfterStorageRead = 3;
	std::vector<Child*> visited;
	Util::VisitChildSlots(children, [&](Child* a_child) {
		visited.push_back(a_child);
		return true;
	});
	CHECK(visited == std::vector<Child*>{ &first, &second });
}

TEST_CASE("A walk ends when the visitor stops it", "[utils][collision]")
{
	Child first, second;
	const Children children({ { &first }, { &second } });
	int visits = 0;
	Util::VisitChildSlots(children, [&](Child*) {
		++visits;
		return false;
	});
	CHECK(visits == 1);
}
