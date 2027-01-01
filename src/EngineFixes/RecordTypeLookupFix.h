#pragma once

#include "EngineFix.h"

/**
 * @brief Stops the engine's record signature to form type lookup from remembering its last answer.
 *
 * It keeps that answer in two globals without a lock, so two threads that read plugin records at the same time
 * can get each other's form type and miss a record that is there.
 */
struct RecordTypeLookupFix : EngineFix
{
	std::string GetName() override { return "Record Type Lookup Fix"; }

	void Install() override;
};
