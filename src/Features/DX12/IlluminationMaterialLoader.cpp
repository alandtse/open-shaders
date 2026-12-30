#include "IlluminationMaterialLoader.h"

#include "IlluminationMaterialPolicy.h"
#include "RE/B/BGSTextureSet.h"
#include "RE/T/TESDataHandler.h"
#include "RE/T/TESLandTexture.h"

#include <atomic>
#include <unordered_map>

namespace DX12
{
	namespace
	{
		using LandResponses = std::unordered_map<std::string, std::string>;
		LandResponses landResponses;
		std::atomic_bool indexed = false;
	}

	void IndexIlluminationLandMaterials()
	{
		auto* data = RE::TESDataHandler::GetSingleton();
		if (!data || indexed.load())
			return;
		constexpr auto kDiffuse = static_cast<RE::BSTextureSet::Texture>(0);
		constexpr auto kResponse = static_cast<RE::BSTextureSet::Texture>(5);
		for (const auto* land : data->GetFormArray<RE::TESLandTexture>()) {
			auto* set = land ? land->textureSet : nullptr;
			if (!set)
				continue;
			auto response = IlluminationResponsePath(set->GetTexturePath(kResponse), false);
			const auto* name = set->GetTexturePath(kDiffuse);
			if (response.empty() || !name)
				continue;
			auto path = Util::NormalizeTexturePath(name);
			if (!Util::IsValidTexturePath(path))
				continue;
			// A raster layer only identifies its diffuse. Do not guess between conflicting sets.
			auto [it, inserted] = landResponses.try_emplace(std::move(path), response);
			if (!inserted && it->second != response)
				it->second.clear();
		}
		indexed.store(true);
	}

	std::string IlluminationLandResponse(const std::string& diffuse)
	{
		if (indexed.load() && !diffuse.empty()) {
			if (const auto it = landResponses.find(diffuse); it != landResponses.end())
				return it->second;
		}
		return {};
	}
}
