#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace DX12Native
{
	/** @brief Identifies the source of one captured character mesh. */
	struct CharacterMeshKey
	{
		uintptr_t topology = 0, vertices = 0;
		size_t vertexCount = 0;
		bool dynamic = false;
		size_t triangleCount = 0;
		uint32_t stride = 0;
		/** @brief Compares two mesh sources. */
		bool operator==(const CharacterMeshKey&) const = default;
	};

	/**
	 * @brief Keeps captured character meshes between captures, so only the bones are copied again.
	 * Owned by the capturing thread. Owner keeps the engine source alive, so an address in the key is never reused while cached.
	 */
	template <class Owner, class Mesh>
	class CharacterMeshCache
	{
	public:
		/** @brief Longest run of captures a mesh is kept before it is read again, which finds edits made in place. */
		static constexpr uint64_t kRefreshCaptures = 64;

		/** @brief Starts a capture and drops the meshes that the previous one did not use. */
		void BeginCapture()
		{
			std::erase_if(entries, [this](const Entry& entry) { return entry.lastUsed != capture; });
			++capture;
		}

		/** @brief Returns the kept mesh, or null when it is missing or due to be read again. */
		std::shared_ptr<const Mesh> Find(const CharacterMeshKey& key)
		{
			for (auto& entry : entries)
				if (entry.key == key && capture < entry.refreshAt) {
					entry.lastUsed = capture;
					return entry.mesh;
				}
			return nullptr;
		}

		/** @brief Keeps a mesh, replacing an older copy. First refreshes are spread so that they do not share a capture. */
		void Store(const CharacterMeshKey& key, Owner owner, std::shared_ptr<const Mesh> mesh)
		{
			for (auto& entry : entries)
				if (entry.key == key) {
					entry.mesh = std::move(mesh);
					entry.lastUsed = capture;
					entry.refreshAt = capture + kRefreshCaptures;
					return;
				}
			entries.push_back({ key, std::move(owner), std::move(mesh), capture, capture + 1 + stored++ % kRefreshCaptures });
		}

		/** @brief Drops every mesh. */
		void Clear() { entries.clear(); }
		/** @brief Returns the number of kept meshes. */
		size_t Size() const { return entries.size(); }

	private:
		struct Entry
		{
			CharacterMeshKey key;
			Owner owner;
			std::shared_ptr<const Mesh> mesh;
			uint64_t lastUsed = 0, refreshAt = 0;
		};
		std::vector<Entry> entries;
		uint64_t capture = 0, stored = 0;
	};
}
