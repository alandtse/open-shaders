#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

/// Follows every shadow light from collecting its casters to drawing them, holding a reference in between. Render thread only.
///
/// Draw refuses a light that did not collect, and Settle empties the caster lists that a draw did not empty, so no later
/// frame draws casters whose geometry may be freed by then.
template <class Light, class Reference>
class ShadowDrawGate
{
public:
	struct Entry
	{
		Light* light = nullptr;
		Reference reference;  ///< null for a light whose owner counts no references (the sun, which lives as long as its scene): releasing ours would delete it
		uint32_t frame = 0;
		uint32_t slot = 0;
		bool waiting = true;   ///< may still be drawn
		bool settled = false;  ///< has no casters left to clear
	};

	/// The light's collect if it still waits for its draw, or null.
	const Entry* Waiting(const void* a_light) const
	{
		const auto it = std::ranges::find_if(entries, [&](const Entry& entry) { return entry.waiting && entry.light == a_light; });
		return it != entries.end() ? &*it : nullptr;
	}

	/// True if the caller must collect the light's casters now, false if the gate still holds it or if older casters cannot be cleared.
	template <class Clear>
	bool BeginCollect(Light* a_light, uint32_t a_frame, uint32_t a_slot, Clear&& a_clear)
	{
		if (std::ranges::any_of(entries, [&](const Entry& entry) { return entry.light == a_light; }))
			return false;
		if (const auto it = std::ranges::find(uncleared, static_cast<const void*>(a_light)); it != uncleared.end()) {
			if (!a_clear())
				return false;
			uncleared.erase(it);
		}
		entries.push_back({ a_light, a_light->GetRefCount() > 0 ? Reference(a_light) : Reference(), a_frame, a_slot });
		return true;
	}

	/// Runs a_render at most once per collect. a_render returns whether it emptied the light's caster lists.
	template <class Render>
	bool Draw(const void* a_light, Render&& a_render)
	{
		const auto it = std::ranges::find_if(entries, [&](const Entry& entry) { return entry.waiting && entry.light == a_light; });
		if (it == entries.end())
			return false;
		it->waiting = false;
		it->settled = a_render();
		return it->settled;
	}

	/// Clears the lists that no draw emptied, then releases the lights unless a_release is false.
	/// a_clear returns false on failure, and the light then may not collect until its lists are cleared.
	template <class Clear>
	void Settle(Clear&& a_clear, bool a_release = true)
	{
		for (auto& entry : entries) {
			if (!entry.settled && !a_clear(entry))
				uncleared.push_back(entry.light);
			entry.waiting = false;
			entry.settled = true;
		}
		if (a_release)
			entries.clear();
	}

private:
	std::vector<Entry> entries;
	/// Identity only: never dereference these.
	std::vector<const void*> uncleared;
};
