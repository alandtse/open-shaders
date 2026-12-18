#pragma once

#include <BS_thread_pool.hpp>

#include "Utils/ContentHash.h"

/**
 * @brief Finds the DynDOLOD tree LOD shapes and builds their per-vertex bend data.
 *
 * Object LOD merges many trees into one shape with no per-tree origin, so the bend data comes from
 * the CPU copy of the vertices: trunk cards give each tree's base and top, and each crown vertex
 * takes the nearest trunk card of its LOD block. Billboard-only shapes bend each card or piece
 * from its own foot. Builds run on one worker thread where the device allows it, so new LOD blocks
 * do not stall the frame.
 *
 * Tree-mod support covers 3D LOD built differently from DynDOLOD's own models (Happy Little Trees,
 * Nature of the Wild Lands, Ulvenwald, Enhanced Vanilla Trees): trunk cards mixed with 3D trunks and
 * stumps in one shape, and crowns without rim or soft lighting.
 *
 * In the LOD4 ring a 3D crown is many small leaf pieces, so the pieces whose boxes overlap are grouped
 * into one tree that bends as a whole: from its trunk card when it has one, otherwise from its ground,
 * the foot of the 3D trunk below it. The merge cuts such trunks into short pieces (segments); each
 * segment bends with the tree above it.
 */
namespace TreeShapes
{
	enum class Kind
	{
		None,
		Crown,
		Trunk
	};

	/** @brief Classifies tree LOD geometry by its shader flags, shape name and layout. */
	Kind Classify(RE::BSGeometry* a_geometry, const RE::BSShaderProperty* a_property, bool a_treeModSupport, float a_scale);

	class BendWeights
	{
	public:
		BendWeights() = default;
		BendWeights(const BendWeights&) = delete;
		BendWeights& operator=(const BendWeights&) = delete;
		~BendWeights();

		/** @brief Builds tree-mod crown weights while the engine streams an object LOD block. */
		static void PrepareCrowns(RE::NiNode* a_root);

		/**
		 * @brief Returns the bend data for a shape; a new shape is queued for the build thread.
		 * @return nullptr while its first build runs, or when the shape has nothing to sway or its block's trunks have not been drawn yet.
		 */
		ID3D11ShaderResourceView* Get(RE::BSGeometry* a_geometry, Kind a_kind, bool a_treeModSupport);

		/** @brief Takes over the finished builds, once per frame. */
		void Commit();

		/** @brief Frees the bend data of shapes not drawn for a while, and the blocks left without shapes. */
		void Evict();

		/** @brief Frees all bend data, so it is rebuilt with new settings. */
		void Clear();

		/** @brief Whether builds may run on the worker thread; a single-threaded device may only be used from the calling thread. */
		void SetCanStreamWeights(bool a_canStream) { canStream = a_canStream; }

		size_t Count() const
		{
			// Shapes still waiting for their first build have no data yet
			return static_cast<size_t>(std::ranges::count_if(entries, [](const auto& a_entry) { return static_cast<bool>(a_entry.second.srv); }));
		}

		struct TrunkCard
		{
			float x, y, base, top;
			float random = 0.0f;  // timing offset and flutter choice, shared by a tree's crossed cards
			float scale = 1.0f;   // sway scale from the tree height
		};

		/** @brief A 3D crown, grouped from its leaf pieces, that trunk segments of other shapes join. */
		struct CrownTree
		{
			float x, y, radius, crownBase, top;
			int card = -1;  // index of the card the tree follows, -1 for none
		};

		/** @brief A tree of a grouped crown as registered in its block, kept with the cached view to replay the registration. */
		struct CrownTreeRecord
		{
			uint32_t root;
			CrownTree crown;
		};

		/** @brief A short, narrow piece of a mixed trunk shape: part of a 3D trunk the merge cut into pieces. */
		struct Segment
		{
			float x, y, base, top;
		};

		struct Block
		{
			std::vector<TrunkCard> cards;
			Util::ContentHash::Hash128 orderedSignature;
			Util::ContentHash::Hash128 unorderedSignature;
			Util::ContentHash::Hash128 segmentSignature;         // order-independent: a tree's ground is the lowest segment under it
			std::unordered_map<int64_t, std::vector<int>> grid;  // cell -> card indices
			std::unordered_map<const void*, size_t> firstCardByShape;
			std::vector<CrownTree> trees;
			std::unordered_map<int64_t, std::vector<int>> treeGrid;
			std::unordered_map<const void*, std::vector<std::pair<uint32_t, int>>> treesOfShape;  // crown shape -> (group root, index in trees)
			std::vector<Segment> segments;
			std::unordered_map<int64_t, std::vector<int>> segmentGrid;
			uint32_t generation = 0;  // bumped when cards, trees or segments are added, so shapes that follow them rebuild
		};

	private:
		enum class BuildSource
		{
			Draw,
			Stream
		};

		/** @brief Identifies the vertex data, block cards and, for a grouped crown, block segments a cached crown view was built from. */
		struct CrownLayout
		{
			Util::ContentHash::Hash128 cards;
			Util::ContentHash::Hash128 segments;
			const void* vertices;
			const void* indices;
			uint32_t vertexCount;
			uint32_t triangleCount;
			float scale;
			bool independent;
			bool grouped;
			bool orderSensitive;
			size_t cardCount;
			size_t segmentCount;

			bool operator==(const CrownLayout&) const = default;
		};

		/** @brief A shape copied off the render thread for its build. */
		struct Job
		{
			uint64_t id = 0;
			uint32_t epoch = 0;
			const void* vertexBuffer = nullptr;
			winrt::com_ptr<ID3D11Buffer> vertexBufferObject;  // keeps the buffer, and so its private data, alive for the build
			uint64_t blockKey = 0;
			Kind kind = Kind::None;
			bool stream = false;
			bool registerOnly = false;  // a stream trunk: registers its cards and builds no data
			bool treeModSupport = false;
			bool allQuads = false;
			bool treeShapeName = false;
			bool independent = false;  // a crown whose layout does not depend on its block's cards
			float worldScale = 1.0f;
			uint32_t triangleCount = 0;
			const void* cpuVertices = nullptr;  // the shape's own CPU copies, which identify a crown's layout
			const void* cpuIndices = nullptr;
			std::vector<RE::NiPoint3> positions;
			std::vector<uint16_t> indices;  // empty without a CPU index copy
		};

		struct Result
		{
			uint64_t id = 0;
			uint32_t epoch = 0;
			const void* vertexBuffer = nullptr;
			uint64_t blockKey = 0;
			uint32_t generation = 0;    // the block's generation after this build
			bool followsBlock = false;  // rebuild when the block gains cards, trees or segments
			bool gpuFailed = false;     // the buffer or its view could not be created
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
		};

		struct Entry
		{
			winrt::com_ptr<ID3D11ShaderResourceView> srv;  // nullptr while building, or for a shape left still
			uint32_t vertexCount = 0;
			float firstVertex[3]{};
			float lastSeen = 0.0f;  // game seconds
			uint64_t blockKey = 0;
			uint64_t pendingJob = 0;  // the build in flight, 0 for none
			float retryAt = 0.0f;     // game seconds; after a failed buffer creation, 0 for none
			uint32_t generation = 0;
			bool followsBlock = false;  // its bend data depends on other shapes of its block, so it rebuilds when they add to it
		};

		/** @brief Copies a shape off the calling thread for its build; kind is None when it has no usable vertices. */
		Job Capture(RE::BSGeometry* a_geometry, Kind a_kind, bool a_treeModSupport, BuildSource a_source);

		/** @brief Queues a captured shape for its build. @return the job id. */
		uint64_t Queue(Job a_job);

		/** @brief Builds a shape's bend data and buffer. Runs on the thread that owns blocks. */
		Result Build(const Job& a_job);

		/** @brief The crown layout a job expects. a_block is null for an independent crown. */
		CrownLayout CrownLayoutFor(const Job& a_job, const Block* a_block, bool a_orderSensitive, bool a_grouped) const;

		/** @brief The crown view already cached on the shape's vertex buffer, when its layout still matches. */
		winrt::com_ptr<ID3D11ShaderResourceView> CachedCrown(const Job& a_job, const Block* a_block, bool a_grouped) const;

		std::unordered_map<uint64_t, Block> blocks;  // only the thread that runs Build; key = the block's transform translate

		std::unordered_map<const void*, Entry> entries;           // key = the shape's vertex buffer
		std::unordered_map<uint64_t, uint32_t> blockGenerations;  // the latest generation each block reported
		uint64_t nextJob = 1;
		uint32_t epoch = 0;  // bumped by Clear, so builds already queued are dropped
		bool canStream = false;

		std::mutex resultsMutex;
		std::vector<Result> results;

		// Declared last, so it finishes its queue before the members it touches are destroyed
		std::unique_ptr<BS::thread_pool<>> builder;
	};
}
