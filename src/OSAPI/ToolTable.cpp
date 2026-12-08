#include "OSAPI/ToolTable.h"

#include <mutex>
#include <nlohmann/json.hpp>

namespace OSPluginAPI
{
	ToolTable& ToolTable::GetSingleton()
	{
		static ToolTable table;
		return table;
	}

	void ToolTable::Register(std::string_view a_name, std::string_view a_descriptorJson, ToolFn a_fn, void* a_ctx)
	{
		if (a_name.empty() || !a_fn)
			return;
		std::unique_lock lock(mutex);
		tools.insert_or_assign(std::string(a_name), Entry{ std::string(a_descriptorJson), a_fn, a_ctx });
	}

	bool ToolTable::Call(std::string_view a_name, const char* a_argsJson, void* a_sink, WriteFn a_write) const
	{
		if (!a_write)
			return false;
		Entry entry;
		{
			std::shared_lock lock(mutex);
			const auto it = tools.find(a_name);
			if (it == tools.end())
				return false;
			entry = it->second;
		}
		entry.fn(entry.ctx, a_argsJson ? a_argsJson : "", a_sink, a_write);
		return true;
	}

	std::string ToolTable::List() const
	{
		auto out = nlohmann::json::array();
		std::shared_lock lock(mutex);
		for (const auto& [name, entry] : tools) {
			auto descriptor = nlohmann::json::parse(entry.descriptorJson, nullptr, false);
			if (descriptor.is_discarded())
				descriptor = entry.descriptorJson;
			out.push_back({ { "name", name }, { "descriptor", std::move(descriptor) } });
		}
		return out.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
	}
}
