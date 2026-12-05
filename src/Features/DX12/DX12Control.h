#pragma once

#include "Feature.h"
#include "DX12ControlMode.h"

#include <atomic>

/** @brief Session-wide opt-in for DX12 Resources and future native features. */
struct DX12Control final : Feature
{
	struct Settings
	{
		bool Enabled = true;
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
	/** @brief Light producer ownership is latched at boot, including after a DX12 device failure. */
	bool UsesNativeLLF() const { return nativeLLFOwnership.load(std::memory_order_acquire); }
	uint64_t ShadowModeRevision() const { return shadowModeRevision.load(std::memory_order_acquire); }
	bool IsOverdrive() const { return DX12Native::IsOverdriveRevision(ShadowModeRevision()); }
	bool IsShadowOffload() const { return !IsOverdrive(); }
	void SetShadowMode(DX12Native::ShadowMode mode);
	void DrawSettings() override;
	void LoadSettings(json& input) override;
	void SaveSettings(json& output) override;
	void RestoreDefaultSettings() override;
	void OnRuntimeDisabled() override;

private:
	std::atomic<bool> bootActive{ false };
	bool bootCaptured = false;
	std::atomic<bool> nativeLLFOwnership{ false };
	std::atomic<uint64_t> shadowModeRevision{ 1 };
	void DrawSimpleSettings();
	Settings settings;
};
