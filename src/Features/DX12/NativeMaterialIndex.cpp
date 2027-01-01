#include "NativeMaterialIndex.h"

#ifdef OS_NATIVE_RENDERER
#	include "IlluminationMaterialPolicy.h"
#	include "NativeSession.h"
#	include "RE/B/BGSTextureSet.h"
#	include "RE/T/TESDataHandler.h"
#	include "RE/T/TESLandTexture.h"

#	include <algorithm>
#	include <tuple>
#	include <unordered_map>
#	include <utility>
#	include <vector>

namespace OSNative
{
	namespace
	{
		using Index = std::unordered_map<std::string, std::vector<AuthoredSet>>;
		struct Registry
		{
			Index surfaces, landscape;
			std::vector<const char*> texturePaths;
			bool published{};

			void publish()
			{
				// Shared diffuse maps may have many normal/response variants.
				// Collapse duplicate records before publishing stable path pointers.
				const auto fields = [](const AuthoredSet& set) { return std::tie(set.editor, set.paths); };
				for (auto* index : { &landscape, &surfaces }) {
					for (auto& entry : *index) {
						auto& variants = entry.second;
						if (variants.size() > 1) {
							std::sort(variants.begin(), variants.end(), [&](const auto& a, const auto& b) { return fields(a) < fields(b); });
							const auto last = std::unique(variants.begin(), variants.end(), [&](const auto& a, const auto& b) { return fields(a) == fields(b); });
							variants.erase(last, variants.end());
						}
						for (const auto& record : variants)
							for (const auto& path : record.paths)
								if (!path.empty())
									texturePaths.push_back(path.c_str());
					}
				}
				published = true;
			}
		};

		Registry& Materials()
		{
			static Registry registry;
			return registry;
		}

		std::string Path(const char* value)
		{
			if (!value || !*value)
				return {};
			auto path = Util::NormalizeTexturePath(value);
			return Util::IsValidTexturePath(path) ? path : std::string{};
		}

		void Add(Index& index, RE::BGSTextureSet* set)
		{
			if (!set)
				return;
			using Slot = RE::BSTextureSet::Texture;
			const auto diffuse = Path(set->GetTexturePath(Slot::kDiffuse));
			if (diffuse.empty())
				return;
			AuthoredSet candidate;
			if (const auto* editor = set->GetFormEditorID())
				candidate.editor = editor;
			static_assert(std::tuple_size_v<decltype(candidate.paths)> == static_cast<size_t>(Slot::kUsedTotal));
			candidate.paths[0] = diffuse;
			for (size_t i = 1; i < candidate.paths.size(); ++i)
				candidate.paths[i] = Path(set->GetTexturePath(static_cast<Slot>(i)));
			index[diffuse].emplace_back(std::move(candidate));
		}
	}

	void IndexMaterials() noexcept
	{
		try {
			auto* data = RE::TESDataHandler::GetSingleton();
			if (!data || Materials().published)
				return;
			Registry next;
			for (auto* set : data->GetFormArray<RE::BGSTextureSet>())
				Add(next.surfaces, set);
			for (const auto* land : data->GetFormArray<RE::TESLandTexture>())
				if (land)
					Add(next.landscape, land->textureSet);
			next.publish();
			logger::info("[Native Renderer] Indexed {} object and {} LAND diffuse keys with {} texture bindings",
				next.surfaces.size(), next.landscape.size(), next.texturePaths.size());
			Materials() = std::move(next);
		} catch (const std::exception& e) {
			logger::warn("[Native Renderer] Using live bindings only: {}", e.what());
		}
	}

	const char* TextureAt(uint32_t index) noexcept
	{
		const auto& paths = Materials().texturePaths;
		return index < paths.size() ? paths[index] : nullptr;
	}

	const AuthoredSet* FindMaterial(const char* diffuse, const char* normal, const char* response, bool terrain)
	{
		const auto& index = terrain ? Materials().landscape : Materials().surfaces;
		const auto found = index.find(Path(diffuse));
		if (found == index.end())
			return nullptr;
		const auto n = Path(normal);
		const auto r = Path(response);
		if ((normal && *normal && n.empty()) || (response && *response && r.empty()))
			return nullptr;
		constexpr size_t kNormal = 1, kResponse = 5;
		const AuthoredSet* match = nullptr;
		for (const auto& record : found->second) {
			if ((!n.empty() && n != record.paths[kNormal]) || (!r.empty() && r != record.paths[kResponse]))
				continue;
			if (match)
				return nullptr;
			match = &record;
		}
		if (!match || (match->editor.empty() && DX12::IlluminationResponsePath(match->paths[kResponse].c_str(), false).empty()))
			return nullptr;
		return match;
	}
}
#endif
