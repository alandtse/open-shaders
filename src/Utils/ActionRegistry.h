#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <vector>

namespace Util::Actions
{
	/** @brief Published state of an action; values match OSPluginAPI::ActionState. */
	enum class State : uint32_t
	{
		Unavailable = 0,
		Inactive = 1,
		Active = 2,
	};

	/** @brief Outcome of a request; values match OSPluginAPI::ActionResult. */
	enum class Result : uint32_t
	{
		Ok = 0,
		Pending = 1,
		UnknownId = 2,
		Unavailable = 3,
		QueueFull = 4,
		InvalidArgs = 5,
		Expired = 6,
		Failed = 7,
	};

	/**
	 * @brief Named on/off actions and hotkeys that other plugins may drive.
	 *
	 * Owners register at kPostPostLoad. Consumers on any thread read the state published by the
	 * last Pump() and queue requests that the owner thread applies on its next Pump(); no consumer
	 * call waits for a frame.
	 */
	class Registry
	{
	public:
		using ReadFn = std::function<State()>;
		/** @brief Applies the requested state on the owner thread; false when it cannot right now. */
		using SetFn = std::function<bool(bool)>;
		using ErrorFn = std::function<void(std::string_view a_id, std::string_view a_what)>;

		static constexpr std::size_t kMaxPendingRequests = 64;
		static constexpr std::size_t kMaxResults = 256;
		static constexpr uint64_t kResultLifetimePumps = 600;
		static constexpr std::size_t kMaxNameLength = 128;
		static constexpr std::size_t kMaxHotkeyClients = 64;

		static Registry& GetSingleton();

		/** @brief Adds an action, or replaces the callbacks of one with the same id. */
		void RegisterAction(std::string_view a_id, ReadFn a_read, SetFn a_set);
		/** @brief Adds a hotkey other plugins may suppress; repeated ids are ignored. */
		void RegisterHotkey(std::string_view a_id);

		std::size_t ActionCount() const;
		/** @return The id at a_index, stable for the process lifetime, or nullptr past the end. */
		const char* ActionId(std::size_t a_index) const;
		State GetState(std::string_view a_id) const;
		/** @brief Increments whenever a published state changes. */
		uint64_t StateGeneration() const;

		/** @brief Queues a request; o_ticket is set only when the result is Pending. */
		Result RequestActive(std::string_view a_id, bool a_active, uint64_t& o_ticket);
		/** @return Pending until applied, then its result until it expires. */
		Result Poll(uint64_t a_ticket) const;

		std::size_t HotkeyCount() const;
		const char* HotkeyId(std::size_t a_index) const;
		/** @return False while any client has the hotkey disabled. */
		bool IsHotkeyEnabled(std::string_view a_id) const;
		/** @brief Sets a_client's own mask for the hotkey; it stays disabled while any client disables it. */
		Result SetHotkeyEnabled(std::string_view a_client, std::string_view a_id, bool a_enabled);

		/** @brief Owner thread: applies queued requests, then republishes every state. */
		void Pump(const ErrorFn& a_onError = {});

	private:
		struct Action
		{
			std::string id;
			ReadFn read;
			SetFn set;
			State state = State::Unavailable;
		};

		struct Request
		{
			uint64_t ticket;
			std::string id;
			bool active;
		};

		struct Completed
		{
			Result result;
			uint64_t pump;
		};

		struct Hotkey
		{
			std::string id;
			std::set<std::string, std::less<>> disabledBy;
		};

		Action* FindAction(std::string_view a_id);
		const Action* FindAction(std::string_view a_id) const;
		Hotkey* FindHotkey(std::string_view a_id);
		const Hotkey* FindHotkey(std::string_view a_id) const;
		void RecordResult(uint64_t a_ticket, Result a_result);

		mutable std::shared_mutex mutex;
		std::deque<Action> actions;
		std::deque<Hotkey> hotkeys;
		std::vector<Request> pending;
		std::map<uint64_t, Completed> results;
		uint64_t inFlightFirst = 0;  ///< Ticket range Pump() is applying, so Poll reports it Pending.
		uint64_t inFlightLast = 0;
		uint64_t nextTicket = 1;
		uint64_t generation = 0;
		uint64_t pumpCount = 0;
		std::set<std::string, std::less<>> failingReads;  ///< Touched only by Pump(), so a throwing read logs once.
	};
}
