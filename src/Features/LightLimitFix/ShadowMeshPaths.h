#pragma once

#include <nlohmann/json.hpp>
#include <optional>
#include <set>
#include <string>
#include <string_view>

#include "Utils/StringUtils.h"

namespace ShadowMeshExclusions
{
	using MeshPaths = std::set<std::string>;

	/** @brief Canonical mesh-relative NIF path used by both JSON files and the picker. */
	inline std::string MeshPath(std::string path)
	{
		auto rooted = Util::NormalizeMeshPath(path);
		if (!Util::IsValidMeshPath(rooted))
			return {};
		return Util::ToForwardSlashes(rooted.substr(Util::kMeshFolder.size() + 1));
	}

	/** @brief Reads one exclusion file as a unit, preserving a malformed file for its author. */
	inline std::optional<MeshPaths> ReadMeshes(const nlohmann::json& document)
	{
		const auto meshes = document.find("meshes");
		if (meshes == document.end() || !meshes->is_array())
			return std::nullopt;
		MeshPaths result;
		for (const auto& mesh : *meshes) {
			if (!mesh.is_string())
				return std::nullopt;
			auto path = MeshPath(mesh.get<std::string>());
			if (path.empty())
				return std::nullopt;
			result.insert(std::move(path));
		}
		return result;
	}

	/** @brief Adds or removes a normalized mesh path in an existing exclusion document. */
	inline bool UpdateMeshList(nlohmann::json& document, const std::string& mesh, bool add)
	{
		const auto meshes = ReadMeshes(document);
		if (!meshes)
			return false;
		auto& entries = document["meshes"];
		if (add && !meshes->contains(mesh))
			entries.push_back("Data/Meshes/" + mesh);
		else if (!add)
			std::erase_if(entries.get_ref<nlohmann::json::array_t&>(), [&](const auto& entry) { return MeshPath(entry.template get<std::string>()) == mesh; });
		return true;
	}
}
