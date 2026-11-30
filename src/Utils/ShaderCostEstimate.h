#pragma once

#include "Utils/StringUtils.h"

#include <algorithm>
#include <cctype>
#include <climits>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Util::ShaderCostEstimate
{
	/** @brief Inlined code bytes per queue priority point, calibrated against ShaderCompilationTask priorities. */
	inline constexpr size_t kBytesPerPriorityPoint = 50;

	namespace detail
	{
		struct Function
		{
			size_t bytes = 0;
			size_t overloads = 0;
			std::vector<std::string_view> calls;
			size_t inlined = 0;
			bool visited = false;
		};

		inline bool IsSpace(char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; }
		inline bool IsWord(char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; }

		inline std::string_view LastWord(std::string_view text)
		{
			size_t begin = text.size();
			while (begin > 0 && IsWord(text[begin - 1]))
				--begin;
			return text.substr(begin);
		}

		/** @brief Name of the function whose definition `head` introduces, or empty. */
		inline std::string_view FunctionName(std::string_view head)
		{
			const auto close = head.rfind(')');
			if (close == std::string_view::npos)
				return {};
			// Only a return semantic may follow the parameter list.
			bool semantic = false;
			for (const char c : head.substr(close + 1)) {
				if (c == ':')
					semantic = true;
				else if (!IsSpace(c) && !(semantic && IsWord(c)))
					return {};
			}
			int depth = 0;
			for (size_t i = close + 1; i-- > 0;) {
				if (head[i] == ')') {
					++depth;
				} else if (head[i] == '(' && --depth == 0) {
					const auto name = LastWord(TrimAscii(head.substr(0, i)));
					return name == "register" || name == "packoffset" ? std::string_view{} : name;
				}
			}
			return {};
		}

		inline size_t Inlined(std::unordered_map<std::string_view, Function>& functions, Function& function)
		{
			// A revisit before the total is known is a name collision cycle and counts as zero.
			if (function.visited)
				return function.inlined;
			function.visited = true;
			size_t total = function.bytes / function.overloads;
			for (const auto call : function.calls) {
				const auto it = functions.find(call);
				if (it != functions.end() && &it->second != &function)
					total += Inlined(functions, it->second);
			}
			return function.inlined = total;
		}
	}

	/**
	 * @brief Source bytes reachable from `entryPoint` with every call inlined, as fxc does.
	 *  `source` must be preprocessed. Returns 0 when the entry point is not found.
	 */
	inline size_t InlinedSize(std::string_view source, std::string_view entryPoint)
	{
		using namespace detail;
		std::string code;
		code.reserve(source.size());
		for (size_t line = 0; line < source.size();) {
			const auto end = std::min(source.find('\n', line), source.size());
			const auto text = source.substr(line, end - line);
			const auto first = text.find_first_not_of(" \t\r");
			if (first == std::string_view::npos || text[first] != '#')
				code.append(text).push_back('\n');
			line = end + 1;
		}

		std::unordered_map<std::string_view, Function> functions;
		const std::string_view view = code;
		std::string_view name;
		size_t depth = 0, head = 0, body = 0;
		for (size_t i = 0; i < view.size(); ++i) {
			if (view[i] == '{') {
				if (depth == 0) {
					const auto text = TrimAscii(view.substr(head, i - head));
					const auto beforeLast = TrimAscii(text.substr(0, text.size() - LastWord(text).size()));
					if (LastWord(beforeLast) == "namespace") {
						head = i + 1;
						continue;
					}
					name = FunctionName(text);
					body = i;
				}
				++depth;
			} else if (view[i] == '}') {
				if (depth > 0 && --depth == 0 && !name.empty()) {
					auto& function = functions[name];
					++function.overloads;
					for (size_t c = body; c <= i; ++c) {
						function.bytes += !IsSpace(view[c]);
						if (view[c] == '(') {
							if (const auto call = LastWord(TrimAscii(view.substr(body, c - body))); !call.empty())
								function.calls.push_back(call);
						}
					}
				}
				if (depth == 0)
					head = i + 1;
			} else if (view[i] == ';' && depth == 0) {
				head = i + 1;
			}
		}

		const auto entry = functions.find(entryPoint);
		return entry == functions.end() ? 0 : Inlined(functions, entry->second);
	}

	/** @brief Queue priority for a standalone compile, comparable with matrix task priorities. */
	inline int Priority(std::string_view source, std::string_view entryPoint)
	{
		return static_cast<int>(std::min(InlinedSize(source, entryPoint) / kBytesPerPriorityPoint, static_cast<size_t>(INT_MAX - 1)));
	}
}
