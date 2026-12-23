#pragma once

#include <array>
#include <atomic>
#include <bitset>
#include <cstddef>
#include <cstdint>

/// Bounded cycle detection over a singly linked chain, so a cyclic BSRenderPass chain can be
/// refused before the engine's walk of it never returns.
namespace PassChainGuard
{
	/// A scene reset drains existing readers without making the engine wait to enter a draw.
	class ShadowSceneGate
	{
		std::atomic<bool> resetting{ false };
		std::atomic<uint32_t> readers{ 0 };

	public:
		/// Counts a live reader until the end of the engine call, including nested calls.
		class Reader
		{
			ShadowSceneGate& gate;
			bool admitted = false;

		public:
			explicit Reader(ShadowSceneGate& owner) : gate(owner)
			{
				if (gate.resetting.load())
					return;
				gate.readers.fetch_add(1);
				admitted = !gate.resetting.load();
				if (!admitted)
					gate.Release();
			}
			Reader(const Reader&) = delete;
			Reader& operator=(const Reader&) = delete;
			~Reader()
			{
				if (admitted)
					gate.Release();
			}
			explicit operator bool() const { return admitted; }
		};

		/// The caller serializes scene writers with the portal graph mutex.
		class Reset
		{
			ShadowSceneGate& gate;

		public:
			explicit Reset(ShadowSceneGate& owner) : gate(owner)
			{
				gate.resetting.store(true);
				while (const auto count = gate.readers.load())
					gate.readers.wait(count);
			}
			Reset(const Reset&) = delete;
			Reset& operator=(const Reset&) = delete;
			~Reset() { gate.resetting.store(false); }
		};

		/// Reports in-flight engine calls to the light teardown hook.
		bool Busy() const { return readers.load() != 0; }

	private:
		void Release()
		{
			if (readers.fetch_sub(1) == 1 && resetting.load())
				readers.notify_one();
		}
	};

	struct ShadowBatch
	{
		bool ready = false;
		uint32_t slots = 1;

		/// The engine loops on the cursor even when a light was skipped.
		template <class Render>
		void RenderOrSkip(uint32_t& index, Render&& render) const
		{
			const auto before = index;
			if (ready)
				render();
			if (index <= before)
				index = slots > UINT32_MAX - before ? UINT32_MAX : before + slots;
		}
	};

	/// Tracks unconsumed shadow batches by identity only. A retired light must never be dereferenced.
	template <std::size_t Capacity>
	class PendingShadowBatches
	{
		struct Entry
		{
			const void* light;
			uint32_t frame;
			bool stale;
			uint32_t slots = 0;  ///< Zero until the engine finishes building the batch.
		};
		std::array<Entry, Capacity> entries{};
		std::size_t count = 0;
		std::bitset<Capacity * 16> abandoned;

		std::size_t Bucket(const void* light) const noexcept
		{
			const auto address = reinterpret_cast<uintptr_t>(light);
			return ((address >> 4) ^ (address >> 16)) % abandoned.size();
		}

	public:
		void Invalidate()
		{
			for (std::size_t i = 0; i < count; ++i)
				entries[i].stale = true;
		}

		/// Capture the actual engine stride while the accumulation arguments are live.
		void CompleteAccumulation(const void* light, uint32_t frame, uint32_t start, uint32_t end)
		{
			for (std::size_t i = 0; i < count; ++i) {
				auto& entry = entries[i];
				if (entry.light == light && entry.frame == frame) {
					entry.slots = end > start ? end - start : 1;
					return;
				}
			}
		}

		/// Consume a current batch or retire it without accessing the light.
		ShadowBatch TakeForRender(const void* light, uint32_t frame, bool sceneReady)
		{
			for (std::size_t i = 0; i < count; ++i) {
				auto& entry = entries[i];
				if (entry.light != light)
					continue;
				if (!entry.slots) {
					entry.stale = true;
					return {};
				}
				const ShadowBatch batch{ sceneReady && !entry.stale && entry.frame == frame, entry.slots };
				if (batch.ready)
					entry = entries[--count];
				else
					entry.stale = true;
				return batch;
			}
			return {};
		}

		/// Only a fresh accumulation supplies a live light through which a stale queue may be cleared.
		template <class Clear>
		bool PrepareAccumulation(const void* light, uint32_t frame, Clear&& clear)
		{
			for (std::size_t i = 0; i < count; ++i) {
				auto& entry = entries[i];
				if (entry.light != light)
					continue;
				if (!entry.slots || (!entry.stale && entry.frame == frame) || !clear())
					return false;
				entry = { light, frame, false };
				return true;
			}
			if (abandoned[Bucket(light)] && !clear())
				return false;
			if (count == Capacity) {
				Entry* oldest = nullptr;
				for (auto& entry : entries) {
					if (!entry.slots || (!entry.stale && entry.frame == frame))
						continue;
					if (!oldest || entry.stale || (!oldest->stale && frame - entry.frame > frame - oldest->frame))
						oldest = &entry;
				}
				if (!oldest)
					return false;
				// A collision only forces an extra clear when a live light next accumulates.
				abandoned.set(Bucket(oldest->light));
				*oldest = { light, frame, false };
			} else
				entries[count++] = { light, frame, false };
			return true;
		}
	};

	enum class Verdict : uint8_t
	{
		Clean,        ///< chain ends in null
		Cycle,        ///< chain loops back on itself
		CapExceeded,  ///< neither proven within the step cap; callers must fail open
	};

	/**
	 * @brief Brent's cycle detection, terminating on null, a repeated node, or `cap` steps.
	 * @param head First node, may be null.
	 * @param nextOf Callable returning the successor of a node (null ends the chain).
	 * @param cap Maximum successor reads before giving up.
	 * @param stepsOut Optional receiver for the number of successor reads performed.
	 */
	template <typename Node, typename NextFn>
	Verdict Walk(const Node* head, NextFn&& nextOf, uint32_t cap, uint32_t* stepsOut = nullptr)
	{
		uint32_t steps = 0;
		bool capped = false;
		const auto read = [&](const Node* node) -> const Node* {
			if (steps >= cap) {
				capped = true;
				return nullptr;
			}
			++steps;
			return nextOf(node);
		};
		Verdict verdict = Verdict::Clean;
		if (head) {
			const Node* tortoise = head;
			const Node* hare = read(head);
			uint32_t power = 1;
			uint32_t lambda = 1;
			while (hare) {
				if (hare == tortoise) {
					verdict = Verdict::Cycle;
					break;
				}
				if (lambda == power) {
					tortoise = hare;
					power <<= 1;
					lambda = 0;
				}
				hare = read(hare);
				++lambda;
			}
			if (capped)
				verdict = Verdict::CapExceeded;
		}
		if (stepsOut)
			*stepsOut = steps;
		return verdict;
	}

	/**
	 * @brief Finds the node whose successor closes a cycle reachable from `head`.
	 *
	 * Severing that node's link leaves every node reachable from `head` visited exactly once, so it
	 * repairs the chain in place. Floyd's algorithm locates the cycle entry, then the node that
	 * points back at it. Every phase is bounded by `cap` successor reads.
	 * @return The closing node, or null if the chain is acyclic or no cycle was found within `cap`.
	 */
	template <typename Node, typename NextFn>
	const Node* FindCycleClosingNode(const Node* head, NextFn&& nextOf, uint32_t cap)
	{
		if (!head)
			return nullptr;

		uint32_t reads = 0;
		const auto read = [&](const Node* node) -> const Node* {
			if (reads >= cap)
				return nullptr;
			++reads;
			return nextOf(node);
		};

		const Node* slow = head;
		const Node* fast = head;
		do {
			fast = read(fast);
			fast = fast ? read(fast) : nullptr;
			slow = read(slow);
			if (!fast || !slow)
				return nullptr;
		} while (slow != fast);

		slow = head;
		while (slow != fast) {
			slow = read(slow);
			fast = read(fast);
			if (!slow || !fast)
				return nullptr;
		}

		const Node* closing = slow;
		for (;;) {
			const Node* next = read(closing);
			if (!next)
				return nullptr;
			if (next == slow)
				return closing;
			closing = next;
		}
	}
}
