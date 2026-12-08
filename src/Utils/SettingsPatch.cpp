#include "Utils/SettingsPatch.h"

#include "Feature.h"

namespace Util::Settings
{
	bool ApplyPatch(Feature& a_feature, const json& a_patch, std::vector<std::string>& o_unknownKeys)
	{
		// WITH_DEFAULT deserialization fills a blob's absent keys from a fresh
		// default, not the live value; merge onto the saved blob first.
		json current;
		a_feature.SaveSettings(current);
		// Reject fields outside the feature's schema before they deserialize away to a silent no-op.
		if (current.is_object()) {
			const auto schema = BuildSettingsSchema(current, a_patch, a_feature.GetSettingMapEntrySchemas());
			CollectUnknownSettingKeys(a_patch, schema, "", o_unknownKeys);
			if (!o_unknownKeys.empty())
				return false;
		}
		current.merge_patch(a_patch);
		a_feature.LoadSettings(current);
		return true;
	}
}
