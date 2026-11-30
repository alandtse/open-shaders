#pragma once

#include "DX12ControlMode.h"
#include "Feature.h"

#include <atomic>

/** @brief Session-wide opt-in for DX12 Resources and future native features. */
struct DX12Control final : Feature
{
	struct Settings
	{
		bool Enabled = true;
		int Mode = static_cast<int>(DX12::ControlMode::FullRT);
	};

	std::string GetName() override { return "DX12"; }
	std::string GetShortName() override { return "DX12"; }
	std::string_view GetCategory() const override { return FeatureCategories::kDX12; }
	bool IsCore() const override { return true; }
	// The master checkbox is the only DX12 activation control; do not offer a
	// separate Disable-at-Boot switch that can silently override it.
	bool IsAlwaysEnabled() const override { return true; }
	bool SupportsVR() override { return false; }
	/** @brief Whether native work may be submitted this frame. */
	bool IsActive() const { return loaded && bootActive.load(std::memory_order_acquire); }
	bool IsShadowOffloadMode() const { return GetMode() == DX12::ControlMode::ShadowOffload; }
	bool IsFullRTMode() const { return GetMode() == DX12::ControlMode::FullRT || IsOverdriveMode(); }
	bool IsOverdriveMode() const { return GetMode() == DX12::ControlMode::Overdrive; }
	/** @brief Light producer ownership is latched at boot, including after a DX12 device failure. */
	bool UsesNativeLLF() const { return nativeLLFOwnership.load(std::memory_order_acquire); }
	void DrawSettings() override;
	void RegisterUxActions() override;
	void LoadSettings(json& input) override;
	void SaveSettings(json& output) override;
	void RestoreDefaultSettings() override;
	void OnRuntimeDisabled() override;

private:
	std::atomic<bool> bootActive{ false };
	bool bootCaptured = false;
	std::atomic<bool> nativeLLFOwnership{ false };
	mutable std::atomic<int> activeMode{ Settings{}.Mode };
	void RequestMode(DX12::ControlMode mode);
	DX12::ControlMode GetMode() const;
	void DrawSimpleSettings(bool developerMode);
	mutable std::atomic<int> selectedMode{ Settings{}.Mode };
	Settings settings;
};
