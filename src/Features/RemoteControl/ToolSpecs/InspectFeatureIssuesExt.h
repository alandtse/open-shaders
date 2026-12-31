#pragma once

namespace DevBenchBridge::ToolSpecs
{
	/** Devbench descriptor JSON for inspect extension featureissues. {brand} is expanded at registration. */
	inline constexpr const char* kInspectFeatureIssuesExt =
		R"({"description":")"
		R"({brand} feature-issue tracking -> {featureIssues:[{shortName,displayName,version,issueType,rejectionReason,replacementFeature,replacementFeatureDisplayName,replacementFeatureInstalled,)"
		R"(replacementFeatureModLink,userMessage,minimumVersionRequired,modifiedShaderDirectory,iniPath,removedInVersion}],presetNotices:[string],hasIssues,hasObsoleteShaderModifyingFeatures,hasPotentialShaderModifyingFeatures}. )"
		R"(Surfaces the same detection FeatureIssues.h already does at boot for the in-menu warning banner -- obsolete features with a known replacement, INI version mismatches, )"
		R"(Baseline preset or installed override files that failed to load, incompatible mods that disabled a feature, )"
		R"(and unrecognized/unknown feature INIs left in Data/Shaders/Features. presetNotices are harmless: preset files or settings that were skipped. issueType: OBSOLETE|VERSION_MISMATCH|BASELINE_FAILED|OVERRIDE_FAILED|CONFLICT|UNKNOWN. modifiedShaderDirectory/hasObsoleteShaderModifyingFeatures flag features whose obsolete files could still be holding stale shader source -- the more likely of the two shader-modifying flags to explain an otherwise-unexplained compile problem elsewhere.")"
		R"(,"readOnly":true)"
		R"(,"inputSchema":{"type":"object"})"
		R"(})";
}
