#pragma once

#include "OSAPI/OSInterface001.h"

#include <functional>
#include <map>
#include <shared_mutex>
#include <string>
#include <string_view>

namespace OSPluginAPI
{
	/** @brief DevBench's tool contract: JSON-object arguments in, exactly one a_write of the result. */
	using ToolFn = void (*)(void* a_ctx, const char* a_argsJson, void* a_sink, WriteFn a_write);

	/** @brief Tools shared by DevBench and OSAP, so registering one exposes it through both. */
	class ToolTable
	{
	public:
		static ToolTable& GetSingleton();

		/** @brief Adds or replaces a tool; a_descriptorJson is its DevBench {description, inputSchema}. */
		void Register(std::string_view a_name, std::string_view a_descriptorJson, ToolFn a_fn, void* a_ctx);

		/** @return false, without writing, when no tool has that name. */
		bool Call(std::string_view a_name, const char* a_argsJson, void* a_sink, WriteFn a_write) const;

		/** @return JSON array of {name, descriptor} sorted by name; an unparsable descriptor stays a string. */
		std::string List() const;

	private:
		struct Entry
		{
			std::string descriptorJson;
			ToolFn fn = nullptr;
			void* ctx = nullptr;
		};

		mutable std::shared_mutex mutex;
		std::map<std::string, Entry, std::less<>> tools;
	};
}
