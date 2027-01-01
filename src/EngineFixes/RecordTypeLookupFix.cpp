#include "RecordTypeLookupFix.h"

namespace
{
	// The whole lookup, identical on SE, AE and VR: the remembered answer, the table search, the two stores.
	constexpr auto FormTypeLookup = REL::make_pattern<"3B 0D ?? ?? ?? ?? 8B D1 75 07 8B 05 ?? ?? ?? ?? C3 33 C0 48 8D 0D ?? ?? ?? ?? 66 0F 1F 44 00 00 39 11 74 10 FF C0 48 83 C1 18 3D 8A 00 00 00 72 EF 33 C0 C3 89 05 ?? ?? ?? ?? 89 15 ?? ?? ?? ?? C3">();
	constexpr std::uintptr_t FirstStoreOffset = 0x34;
}

void RecordTypeLookupFix::Install()
{
	const auto lookup = REL::VariantID(14468, 14624, 0x1A4450).address();
	if (!REL::verify_code(lookup, FormTypeLookup)) {
		logger::warn("[Engine Fixes] {} not applied: unexpected code at TESForm::GetFormTypeFromRecordType (another mod or an unverified runtime)", GetName());
		return;
	}
	// The form type is already in eax here, and a remembered answer that never changes again is right for every thread.
	REL::safe_write(lookup + FirstStoreOffset, REL::RET);
}
