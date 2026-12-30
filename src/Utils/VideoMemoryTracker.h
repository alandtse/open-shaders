#pragma once

#include "Utils/VideoMemoryLedger.h"

#include <string_view>

struct ID3D11Device;
struct ID3D11DeviceChild;

/**
 * @brief Records who creates each D3D11 texture and buffer. Installs no hooks until Install() runs.
 *
 * Covers ID3D11Device::CreateBuffer, CreateTexture2D and CreateTexture3D. Left out: staging and very
 * small resources, 1D textures, the newer ID3D11Device3 creation methods, and memory shared in
 * from D3D12.
 */
namespace Util::VideoMemoryTracker
{
	/** @brief Hooks resource creation on the device. Later calls do nothing. */
	void Install(ID3D11Device* a_device);

	/** @brief The live totals, or null while tracking is not installed. */
	VideoMemoryLedger* GetLedger();

	/** @brief Files a tracked resource under its debug name. The caller must hold a reference to it. */
	void OnResourceNamed(ID3D11DeviceChild* a_resource, std::string_view a_name);
}
