#include "Utils/SettingsPatch.h"

#include "Utils/SceneBlend.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <limits>
#include <set>

namespace
{
	void OverlaySettingsObject(json& a_defaults, const json& a_userSettings, bool a_preserveAdditionalKeys);

	bool IsCompatibleNumber(const json& a_default, const json& a_user)
	{
		if (!a_user.is_number())
			return false;

		if (a_default.is_number_float()) {
			const double value = a_user.get<double>();
			return std::isfinite(value) && value >= -FLT_MAX && value <= FLT_MAX;
		}

		if (a_default.is_number_unsigned()) {
			if (a_user.is_number_unsigned())
				return a_user.get<std::uint64_t>() <= std::numeric_limits<std::uint32_t>::max();
			if (a_user.is_number_integer()) {
				const auto value = a_user.get<std::int64_t>();
				return value >= 0 && static_cast<std::uint64_t>(value) <= std::numeric_limits<std::uint32_t>::max();
			}

			const double value = a_user.get<double>();
			return std::isfinite(value) && std::trunc(value) == value && value >= 0.0 &&
			       value <= std::numeric_limits<std::uint32_t>::max();
		}

		if (a_user.is_number_unsigned())
			return a_user.get<std::uint64_t>() <= static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max());
		if (a_user.is_number_integer()) {
			const auto value = a_user.get<std::int64_t>();
			return value >= std::numeric_limits<std::int32_t>::min() && value <= std::numeric_limits<std::int32_t>::max();
		}

		const double value = a_user.get<double>();
		return std::isfinite(value) && std::trunc(value) == value &&
		       value >= std::numeric_limits<std::int32_t>::min() && value <= std::numeric_limits<std::int32_t>::max();
	}

	bool TryOverlayValue(json& a_default, const json& a_user);

	bool IsIntegerArray(const json& a_default)
	{
		return a_default.is_array() && !a_default.empty() &&
		       std::ranges::all_of(a_default, [](const json& value) {
				   return value.is_number_integer() || value.is_number_unsigned();
			   });
	}

	bool TryOverlayArray(json& a_default, const json& a_user)
	{
		if (!a_user.is_array())
			return false;
		if (a_default.empty()) {
			a_default = a_user;
			return true;
		}

		json filtered = json::array();
		if (a_user.size() == a_default.size()) {
			for (std::size_t index = 0; index < a_user.size(); ++index) {
				json value = a_default[index];
				if (!TryOverlayValue(value, a_user[index]))
					return false;
				filtered.push_back(std::move(value));
			}
		} else {
			if (!IsIntegerArray(a_default))
				return false;
			for (const auto& userValue : a_user) {
				json value = a_default.front();
				if (!TryOverlayValue(value, userValue))
					return false;
				filtered.push_back(std::move(value));
			}
		}

		a_default = std::move(filtered);
		return true;
	}

	bool TryOverlayValue(json& a_default, const json& a_user)
	{
		if (a_default.is_object()) {
			if (!a_user.is_object())
				return false;
			OverlaySettingsObject(a_default, a_user, true);
			return true;
		}
		if (a_default.is_array()) {
			return TryOverlayArray(a_default, a_user);
		}
		if (a_default.is_number()) {
			if (!IsCompatibleNumber(a_default, a_user))
				return false;
			if (a_default.is_number_float())
				a_default = a_user.get<float>();
			else if (a_default.is_number_unsigned())
				a_default = a_user.get<std::uint32_t>();
			else
				a_default = a_user.get<std::int32_t>();
			return true;
		}
		if (a_default.type() != a_user.type())
			return false;

		a_default = a_user;
		return true;
	}

	void OverlaySettingsObject(json& a_defaults, const json& a_userSettings, bool a_preserveAdditionalKeys)
	{
		for (const auto& [key, userValue] : a_userSettings.items()) {
			auto defaultIt = a_defaults.find(key);
			if (defaultIt != a_defaults.end()) {
				TryOverlayValue(*defaultIt, userValue);
			} else if (a_preserveAdditionalKeys) {
				a_defaults[key] = userValue;
			}
		}
	}
}

// Separate translation unit from SettingsPatch.cpp: these helpers use pure
// nlohmann::json recursion with no Feature dependency, so they can compile
// (and be unit-tested) without the engine headers ApplyPatch needs.
namespace Util::Settings
{
	void EraseMetadataKeys(json& settings)
	{
		if (!settings.is_object())
			return;
		for (auto it = settings.begin(); it != settings.end();)
			it = it.key().starts_with('_') ? settings.erase(it) : std::next(it);
	}

	void MergeSettings(json& target, const json& overlay)
	{
		if (!target.is_object() || !overlay.is_object()) {
			target = overlay;
			return;
		}
		for (const auto& [key, value] : overlay.items()) {
			if (const auto found = target.find(key); found != target.end())
				MergeSettings(*found, value);
			else
				target[key] = value;
		}
	}

	void ApplyEdits(json& target, const json& before, const json& after)
	{
		if (before == after)
			return;
		if (!target.is_object() || !before.is_object() || !after.is_object()) {
			target = after;
			return;
		}
		for (const auto& [key, value] : before.items())
			if (!after.contains(key))
				target.erase(key);
		for (const auto& [key, value] : after.items()) {
			const auto previous = before.find(key);
			if (previous != before.end() && target.contains(key))
				ApplyEdits(target[key], *previous, value);
			else if (previous == before.end() || *previous != value)
				target[key] = value;
		}
	}

	bool IsCompatibleSettingValue(const json& known, const json& value)
	{
		if (known.is_null())
			return true;
		if (known.is_number())
			return value.is_boolean() || IsCompatibleNumber(known, value);
		if (known.is_array()) {
			if (!value.is_array())
				return false;
			if (known.empty())
				return true;
			const bool sameSize = known.size() == value.size();
			if (!sameSize && !IsIntegerArray(known))
				return false;
			for (size_t index = 0; index < value.size(); ++index)
				if (!IsCompatibleSettingValue(known[sameSize ? index : 0], value[index]))
					return false;
		}
		return known.type() == value.type();
	}

	json BuildSettingsSchema(const json& known, const json& values, const json& mapEntries)
	{
		json schema = json::object();
		for (const auto& [key, value] : values.items()) {
			const auto field = known.find(key);
			if (field == known.end())
				continue;
			const auto entry = mapEntries.find(key);
			if (entry == mapEntries.end() || !value.is_object()) {
				schema[key] = *field;
				continue;
			}
			auto& entries = schema[key] = json::object();
			for (const auto& item : value.items())
				entries[item.key()] = *entry;
		}
		return schema;
	}

	void FillEmptySettingMapEntries(json& values, const json& defaults, const json& mapEntries)
	{
		for (const auto& [key, entryDefaults] : mapEntries.items()) {
			const auto entries = values.find(key);
			const auto builtIn = defaults.find(key);
			if (entries == values.end() || !entries->is_object() || builtIn == defaults.end())
				continue;
			for (auto& [name, entry] : entries->items())
				if (entry.is_object() && entry.empty() && !builtIn->contains(name))
					entry = entryDefaults;
		}
	}

	void EraseMismatchedSettings(json& incoming, const json& known, const std::string& prefix, std::vector<std::string>& erasedKeys)
	{
		if (!incoming.is_object() || !known.is_object())
			return;
		for (auto it = incoming.begin(); it != incoming.end();) {
			const auto found = known.find(it.key());
			if (found == known.end()) {
				++it;
				continue;
			}
			const std::string path = prefix.empty() ? it.key() : prefix + "." + it.key();
			if (!IsCompatibleSettingValue(*found, it.value())) {
				erasedKeys.push_back(path);
				it = incoming.erase(it);
				continue;
			}
			if (!SceneBlend::IsValid(it.value()))
				EraseMismatchedSettings(it.value(), *found, path, erasedKeys);
			++it;
		}
	}

	json SelectSettingPaths(const json& values, const std::vector<std::string>& paths)
	{
		const std::set<std::string> selected(paths.begin(), paths.end());
		const auto visit = [&](auto&& self, const json& node, const json::json_pointer& parent) -> json {
			json result = json::object();
			if (!node.is_object())
				return result;
			for (const auto& [key, value] : node.items()) {
				if (parent.empty() && key.starts_with('_'))
					continue;
				const auto path = parent / key;
				if (value.is_object() && !SceneBlend::IsValid(value)) {
					auto nested = self(self, value, path);
					if (!nested.empty())
						result[key] = std::move(nested);
				} else if (selected.contains(path.to_string())) {
					result[key] = value;
				}
			}
			return result;
		};
		return visit(visit, values, json::json_pointer{});
	}

	json SelectSettings(const json& values, const json& mask)
	{
		json selected = json::object();
		if (!values.is_object() || !mask.is_object())
			return selected;
		for (const auto& [key, masked] : mask.items()) {
			const auto value = values.find(key);
			if (value == values.end())
				continue;
			if (masked.is_object() && value->is_object()) {
				auto nested = SelectSettings(*value, masked);
				if (!nested.empty())
					selected[key] = std::move(nested);
			} else {
				selected[key] = *value;
			}
		}
		return selected;
	}

	void RestoreSettings(json& target, const json& source, const json& mask)
	{
		if (!target.is_object() || !mask.is_object())
			return;
		for (const auto& [key, masked] : mask.items()) {
			const auto value = source.is_object() ? source.find(key) : source.end();
			if (masked.is_object() && target.contains(key) && target[key].is_object()) {
				RestoreSettings(target[key], value != source.end() ? *value : json::object(), masked);
				if (target[key].empty() && value == source.end())
					target.erase(key);
			} else if (value != source.end()) {
				target[key] = *value;
			} else {
				target.erase(key);
			}
		}
	}

	void OverlayRecognizedRootSettings(json& a_defaults, const json& a_userSettings)
	{
		if (!a_defaults.is_object() || !a_userSettings.is_object())
			return;

		OverlaySettingsObject(a_defaults, a_userSettings, false);
	}

	void OverlayInputBinding(json& a_binding, const json& a_userBinding)
	{
		const json unsignedValue = std::uint32_t{ 0 };
		if (a_userBinding.is_array()) {
			json values = json::array();
			for (const auto& value : a_userBinding) {
				if (!IsCompatibleNumber(unsignedValue, value))
					return;
				values.push_back(value.get<std::uint32_t>());
			}
			a_binding = std::move(values);
		} else if (IsCompatibleNumber(unsignedValue, a_userBinding)) {
			a_binding = a_userBinding.get<std::uint32_t>();
		}
	}

	bool ControlValuesEqual(const json& current, const json& target)
	{
		if (current == target)
			return true;
		if (current.is_number() && target.is_boolean())
			return current.get<double>() == (target.get<bool>() ? 1.0 : 0.0);
		if (current.is_boolean() && target.is_number())
			return ControlValuesEqual(target, current);
		if (current.is_number() && target.is_number() && (current.is_number_float() || target.is_number_float()))
			return current.get<float>() == target.get<float>();
		if (current.is_array() && target.is_array())
			return std::ranges::equal(current, target, ControlValuesEqual);
		return false;
	}

	enum class Comparison
	{
		ModOverride,
		Baseline,
		Control
	};

	static json BuildOverride(const json& a_current, const json& a_override, Comparison comparison)
	{
		json userOverride = json::object();
		if (!a_current.is_object() || !a_override.is_object())
			return userOverride;

		for (const auto& [key, currentValue] : a_current.items()) {
			const auto found = a_override.find(key);
			if (found == a_override.end()) {
				if (comparison != Comparison::ModOverride)
					userOverride[key] = currentValue;
				continue;
			}

			const auto& overrideValue = *found;
			if (currentValue.is_object() && overrideValue.is_object()) {
				json nestedOverride = BuildOverride(currentValue, overrideValue, comparison);
				if (!nestedOverride.empty())
					userOverride[key] = std::move(nestedOverride);
			} else if (comparison == Comparison::Control) {
				if (!ControlValuesEqual(currentValue, overrideValue))
					userOverride[key] = currentValue;
			} else if (currentValue.is_number() && overrideValue.is_number()) {
				double current = currentValue.get<double>();
				double overridden = overrideValue.get<double>();
				double tolerance = std::max(1e-6, std::abs(overridden) * 1e-5);
				if (std::abs(current - overridden) > tolerance)
					userOverride[key] = currentValue;
			} else if (currentValue != overrideValue) {
				userOverride[key] = currentValue;
			}
		}

		return userOverride;
	}

	json BuildUserOverride(const json& a_current, const json& a_override)
	{
		return BuildOverride(a_current, a_override, Comparison::ModOverride);
	}

	json BuildSettingsDelta(const json& current, const json& baseline)
	{
		return BuildOverride(current, baseline, Comparison::Baseline);
	}

	json BuildControlOverride(const json& current, const json& target)
	{
		return BuildOverride(current, target, Comparison::Control);
	}

	void ReconcileDetectedSettings(json& current, json& personal, json* pending, const json& detected, const json& preset)
	{
		for (const auto& [key, value] : detected.items()) {
			if (value.is_null())
				current.erase(key);
			const auto actual = current.find(key);
			const auto expected = preset.find(key);
			if (actual != current.end() && !ControlValuesEqual(*actual, expected != preset.end() ? *expected : value)) {
				personal[key] = *actual;
			} else {
				personal.erase(key);
				if (pending)
					pending->erase(key);
			}
		}
	}

	bool FavoritesDiffer(const json& current, const json& defaults)
	{
		const auto hasExtraPin = [](const json& a, const json& b) {
			for (const auto& [name, pinned] : a.items()) {
				if (pinned == true && (!b.contains(name) || b.at(name) != true))
					return true;
			}
			return false;
		};
		return hasExtraPin(current, defaults) || hasExtraPin(defaults, current);
	}

	static SettingsCopy SelectSettingsToCopy(const json& source, const json& personal, bool replaceExisting, bool root)
	{
		SettingsCopy result;
		if (!source.is_object())
			return result;
		for (const auto& [key, value] : source.items()) {
			if (root && key.starts_with('_'))
				continue;
			const auto existing = personal.is_object() ? personal.find(key) : personal.end();
			const bool present = personal.is_object() && existing != personal.end();
			if (value.is_object()) {
				auto nested = SelectSettingsToCopy(value, present ? *existing : json::object(), replaceExisting, false);
				if (!nested.values.empty())
					result.values[key] = std::move(nested.values);
				result.copied += nested.copied;
				result.overwritten += nested.overwritten;
				result.skipped += nested.skipped;
			} else if (present && !replaceExisting) {
				++result.skipped;
			} else {
				result.values[key] = value;
				if (present)
					++result.overwritten;
				else
					++result.copied;
			}
		}
		return result;
	}

	SettingsCopy SelectSettingsToCopy(const json& source, const json& personal, bool replaceExisting)
	{
		return SelectSettingsToCopy(source, personal, replaceExisting, true);
	}

	bool EraseSettingPath(json& document, const json::json_pointer& setting)
	{
		if (setting.empty() || !document.contains(setting))
			return false;
		for (auto parent = setting; !parent.empty(); parent = parent.parent_pointer())
			if (!document.at(parent.parent_pointer()).is_object() || (parent.parent_pointer().empty() && parent.back().starts_with('_')))
				return false;
		auto pointer = setting;
		while (!pointer.empty() && document.contains(pointer)) {
			auto& parent = document.at(pointer.parent_pointer());
			parent.erase(pointer.back());
			if (!parent.empty())
				return true;
			pointer = pointer.parent_pointer();
		}
		return true;
	}

	json BuildUserOverride(const json& current, const json& baseline, const json& savedKeys)
	{
		auto edits = BuildSettingsDelta(current, baseline);
		MergeSettings(edits, SelectSettings(current, savedKeys));
		return edits;
	}

	void PruneUnknownSettingKeys(json& a_incoming, const json& a_known,
		const std::string& a_prefix, std::vector<std::string>& a_out)
	{
		PruneUnknownSettingKeys(a_incoming, a_known, a_prefix, a_out, a_out);
	}

	void PruneUnknownSettingKeys(json& a_incoming, const json& a_known,
		const std::string& a_prefix, std::vector<std::string>& a_out, std::vector<std::string>& mismatched)
	{
		if (!a_incoming.is_object())
			return;
		for (auto it = a_incoming.begin(); it != a_incoming.end();) {
			if (a_prefix.empty() && it.key().starts_with('_')) {
				++it;
				continue;
			}
			const std::string path = a_prefix.empty() ? it.key() : a_prefix + "." + it.key();
			if (!a_known.is_object() || !a_known.contains(it.key())) {
				a_out.push_back(path);
				it = a_incoming.erase(it);
				continue;
			}
			const auto& known = a_known[it.key()];
			if (!IsCompatibleSettingValue(known, it.value())) {
				mismatched.push_back(path + " (wrong type)");
				it = a_incoming.erase(it);
				continue;
			}
			// A null known value accepts any shape, so there is nothing to prune its children against.
			if (it.value().is_object() && !it.value().empty() && !known.is_null() && !(SceneBlend::IsValid(known) && SceneBlend::IsValid(it.value()))) {
				PruneUnknownSettingKeys(it.value(), known, path, a_out, mismatched);
				if (it.value().empty()) {
					it = a_incoming.erase(it);
					continue;
				}
			}
			++it;
		}
	}

	void CollectUnknownSettingKeys(const json& a_incoming, const json& a_known,
		const std::string& a_prefix, std::vector<std::string>& a_out)
	{
		auto scratch = a_incoming;
		PruneUnknownSettingKeys(scratch, a_known, a_prefix, a_out);
	}
}
