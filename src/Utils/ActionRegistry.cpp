#include "Utils/ActionRegistry.h"

#include <algorithm>
#include <exception>
#include <ranges>

namespace Util::Actions
{
	namespace
	{
		bool IsValidName(std::string_view a_name)
		{
			return !a_name.empty() && a_name.size() <= Registry::kMaxNameLength;
		}
	}

	Registry& Registry::GetSingleton()
	{
		static Registry registry;
		return registry;
	}

	Registry::Action* Registry::FindAction(std::string_view a_id)
	{
		const auto it = std::ranges::find(actions, a_id, &Action::id);
		return it == actions.end() ? nullptr : &*it;
	}

	const Registry::Action* Registry::FindAction(std::string_view a_id) const
	{
		const auto it = std::ranges::find(actions, a_id, &Action::id);
		return it == actions.end() ? nullptr : &*it;
	}

	Registry::Hotkey* Registry::FindHotkey(std::string_view a_id)
	{
		const auto it = std::ranges::find(hotkeys, a_id, &Hotkey::id);
		return it == hotkeys.end() ? nullptr : &*it;
	}

	const Registry::Hotkey* Registry::FindHotkey(std::string_view a_id) const
	{
		const auto it = std::ranges::find(hotkeys, a_id, &Hotkey::id);
		return it == hotkeys.end() ? nullptr : &*it;
	}

	void Registry::RegisterAction(std::string_view a_id, ReadFn a_read, SetFn a_set)
	{
		if (!IsValidName(a_id) || !a_read || !a_set)
			return;
		std::unique_lock lock(mutex);
		if (auto* action = FindAction(a_id)) {
			action->read = std::move(a_read);
			action->set = std::move(a_set);
			return;
		}
		actions.push_back({ std::string(a_id), std::move(a_read), std::move(a_set) });
	}

	void Registry::RegisterHotkey(std::string_view a_id)
	{
		if (!IsValidName(a_id))
			return;
		std::unique_lock lock(mutex);
		if (!FindHotkey(a_id))
			hotkeys.push_back({ std::string(a_id), {} });
	}

	std::size_t Registry::ActionCount() const
	{
		std::shared_lock lock(mutex);
		return actions.size();
	}

	const char* Registry::ActionId(std::size_t a_index) const
	{
		std::shared_lock lock(mutex);
		return a_index < actions.size() ? actions[a_index].id.c_str() : nullptr;
	}

	State Registry::GetState(std::string_view a_id) const
	{
		std::shared_lock lock(mutex);
		const auto* action = FindAction(a_id);
		return action ? action->state : State::Unavailable;
	}

	uint64_t Registry::StateGeneration() const
	{
		std::shared_lock lock(mutex);
		return generation;
	}

	Result Registry::RequestActive(std::string_view a_id, bool a_active, uint64_t& o_ticket)
	{
		std::unique_lock lock(mutex);
		const auto* action = FindAction(a_id);
		if (!action)
			return Result::UnknownId;
		if (action->state == State::Unavailable)
			return Result::Unavailable;
		if (pending.size() >= kMaxPendingRequests)
			return Result::QueueFull;
		o_ticket = nextTicket++;
		pending.push_back({ o_ticket, std::string(a_id), a_active });
		return Result::Pending;
	}

	Result Registry::Poll(uint64_t a_ticket) const
	{
		std::shared_lock lock(mutex);
		if (a_ticket == 0 || a_ticket >= nextTicket)
			return Result::InvalidArgs;
		if (const auto it = results.find(a_ticket); it != results.end())
			return it->second.result;
		if ((a_ticket >= inFlightFirst && a_ticket <= inFlightLast) ||
			std::ranges::any_of(pending, [a_ticket](const Request& request) { return request.ticket == a_ticket; }))
			return Result::Pending;
		return Result::Expired;
	}

	std::size_t Registry::HotkeyCount() const
	{
		std::shared_lock lock(mutex);
		return hotkeys.size();
	}

	const char* Registry::HotkeyId(std::size_t a_index) const
	{
		std::shared_lock lock(mutex);
		return a_index < hotkeys.size() ? hotkeys[a_index].id.c_str() : nullptr;
	}

	bool Registry::IsHotkeyEnabled(std::string_view a_id) const
	{
		std::shared_lock lock(mutex);
		const auto* hotkey = FindHotkey(a_id);
		return !hotkey || hotkey->disabledBy.empty();
	}

	Result Registry::SetHotkeyEnabled(std::string_view a_client, std::string_view a_id, bool a_enabled)
	{
		if (!IsValidName(a_client))
			return Result::InvalidArgs;
		std::unique_lock lock(mutex);
		auto* hotkey = FindHotkey(a_id);
		if (!hotkey)
			return Result::UnknownId;
		if (a_enabled) {
			if (const auto it = hotkey->disabledBy.find(a_client); it != hotkey->disabledBy.end())
				hotkey->disabledBy.erase(it);
			return Result::Ok;
		}
		if (hotkey->disabledBy.size() >= kMaxHotkeyClients && !hotkey->disabledBy.contains(a_client))
			return Result::QueueFull;
		hotkey->disabledBy.emplace(a_client);
		return Result::Ok;
	}

	void Registry::RecordResult(uint64_t a_ticket, Result a_result)
	{
		results.insert_or_assign(a_ticket, Completed{ a_result, pumpCount });
		while (results.size() > kMaxResults)
			results.erase(results.begin());
	}

	void Registry::Pump(const ErrorFn& a_onError)
	{
		const auto report = [&](std::string_view a_id, std::string_view a_what) {
			if (a_onError)
				a_onError(a_id, a_what);
		};

		std::vector<Request> requests;
		{
			std::unique_lock lock(mutex);
			++pumpCount;
			requests.swap(pending);
			if (!requests.empty()) {
				inFlightFirst = requests.front().ticket;
				inFlightLast = requests.back().ticket;
			}
			std::erase_if(results, [this](const auto& entry) { return entry.second.pump + kResultLifetimePumps < pumpCount; });
		}

		for (const auto& request : requests) {
			SetFn set;
			{
				std::shared_lock lock(mutex);
				if (const auto* action = FindAction(request.id))
					set = action->set;
			}
			Result result = Result::UnknownId;
			if (set) {
				try {
					result = set(request.active) ? Result::Ok : Result::Unavailable;
				} catch (const std::exception& e) {
					result = Result::Failed;
					report(request.id, e.what());
				} catch (...) {
					result = Result::Failed;
					report(request.id, "non-standard exception");
				}
			}
			std::unique_lock lock(mutex);
			RecordResult(request.ticket, result);
		}
		if (!requests.empty()) {
			std::unique_lock lock(mutex);
			inFlightFirst = inFlightLast = 0;
		}

		std::vector<std::pair<std::string, ReadFn>> readers;
		{
			std::shared_lock lock(mutex);
			readers.reserve(actions.size());
			for (const auto& action : actions)
				readers.emplace_back(action.id, action.read);
		}
		std::vector<State> states;
		states.reserve(readers.size());
		for (const auto& [id, read] : readers) {
			State state = State::Unavailable;
			try {
				state = read();
				failingReads.erase(id);
			} catch (const std::exception& e) {
				if (failingReads.insert(id).second)
					report(id, e.what());
			} catch (...) {
				if (failingReads.insert(id).second)
					report(id, "non-standard exception");
			}
			states.push_back(state);
		}

		std::unique_lock lock(mutex);
		bool changed = false;
		for (std::size_t i = 0; i < readers.size(); ++i) {
			if (auto* action = FindAction(readers[i].first); action && action->state != states[i]) {
				action->state = states[i];
				changed = true;
			}
		}
		if (changed)
			++generation;
	}
}
