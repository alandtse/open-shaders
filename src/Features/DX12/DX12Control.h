#pragma once

#include "AdaptiveWorkloadBudget.h"
#include "Feature.h"

#include <atomic>

// Session-wide native DX12 opt-in.
struct DX12Control final : Feature
{
	struct Settings
	{
		DX12::AdaptiveBudgetSettings Budget;
	};

	std::string GetName() override { return "DX12"; }
	std::string GetShortName() override { return "DX12"; }
	std::string_view GetCategory() const override { return FeatureCategories::kDX12; }
	bool IsCore() const override { return true; }
	bool AllowsPresetBootPreference() const override { return false; }
	bool HasCustomBootUI() const override { return true; }
	bool HasAnyPendingRestart() const override;
	bool SupportsVR() override { return false; }
	// Whether native work may be submitted this frame.
	bool IsActive() const { return loaded && bootActive.load(std::memory_order_acquire); }
	// Light producer ownership is latched at boot, including after a DX12 device failure.
	bool UsesNativeLLF() const { return nativeLLFOwnership.load(std::memory_order_acquire); }
	void DrawSettings() override;
	void DrawUnloadedUI() override;
	void LoadSettings(json& input) override;
	void SaveSettings(json& output) override;
	void RestoreDefaultSettings() override;
	void OnRuntimeDisabled() override;

private:
	std::atomic<bool> bootActive{ false };
	bool bootCaptured = false;
	std::atomic<bool> nativeLLFOwnership{ false };
	void DrawSimpleSettings();
	Settings settings;
};
