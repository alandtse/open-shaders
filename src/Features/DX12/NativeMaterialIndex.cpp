#include "NativeMaterialIndex.h"

#ifdef OS_NATIVE_RENDERER
#	include "IlluminationMaterialPolicy.h"
#	include "NativeSession.h"
#	include "RE/B/BGSTextureSet.h"
#	include "RE/T/TESDataHandler.h"
#	include "RE/T/TESLandTexture.h"

#	include <memory>
#	include <unordered_map>

namespace OSNative
{
	namespace
	{
		using Index = std::unordered_map<std::string, std::unique_ptr<AuthoredSet>>;
		struct Registry
		{
			Index surfaces, landscape;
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
			auto [it, fresh] = index.try_emplace(diffuse);
			if (!fresh && !it->second)
				return;
			AuthoredSet candidate;
			if (const auto* editor = set->GetFormEditorID())
				candidate.editor = editor;
			static_assert(std::tuple_size_v<decltype(candidate.paths)> == static_cast<size_t>(Slot::kUsedTotal));
			for (size_t i = 0; i < candidate.paths.size(); ++i)
				candidate.paths[i] = Path(set->GetTexturePath(static_cast<Slot>(i)));
			if (fresh)
				it->second = std::make_unique<AuthoredSet>(std::move(candidate));
			else if (candidate.editor != it->second->editor || candidate.paths != it->second->paths)
				it->second.reset();
		}
	}

	void IndexMaterials() noexcept
	{
		try {
			auto* data = RE::TESDataHandler::GetSingleton();
			if (!data)
				return;
			Registry next;
			for (auto* set : data->GetFormArray<RE::BGSTextureSet>())
				Add(next.surfaces, set);
			for (const auto* land : data->GetFormArray<RE::TESLandTexture>())
				if (land)
					Add(next.landscape, land->textureSet);
			logger::info("[Native Renderer] Indexed {} object and {} LAND diffuse keys including ambiguous entries", next.surfaces.size(), next.landscape.size());
			Materials() = std::move(next);
		} catch (const std::exception& e) {
			logger::warn("[Native Renderer] Using live bindings only: {}", e.what());
		}
	}

	const AuthoredSet* FindMaterial(const char* diffuse, const char* normal, const char* response, bool terrain)
	{
		const auto& index = terrain ? Materials().landscape : Materials().surfaces;
		const auto found = index.find(Path(diffuse));
		if (found == index.end() || !found->second)
			return nullptr;
		const auto& record = *found->second;
		const auto compatible = [&](const char* live, const std::string& authored) {
			return !live || !*live || (!authored.empty() && Path(live) == authored);
		};
		constexpr size_t kNormal = 1, kResponse = 5;
		if (!compatible(normal, record.paths[kNormal]) || !compatible(response, record.paths[kResponse]))
			return nullptr;
		if (record.editor.empty() && DX12::IlluminationResponsePath(record.paths[kResponse].c_str(), false).empty())
			return nullptr;
		return &record;
	}
}
#endif
