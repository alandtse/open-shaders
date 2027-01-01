#include "ShaderCache.h"
#include "Globals.h"
#include "LightingBudget.h"
#include "ShaderCompileStatus.h"
#include "ShaderFileWatcher.h"
#include "Util.h"
#include "Utils/PerfUtils.h"

#ifdef DEVBENCH_BRIDGE_ENABLED
#	include <DevBenchAPI.h>
#endif

#include <algorithm>
#include <cassert>
#include <cctype>
#include <chrono>
#include <cmath>
#include <d3dcompiler.h>
#include <fstream>
#include <future>
#include <mutex>
#include <unordered_map>

#include "Deferred.h"
#include "Feature.h"
#include "HiZPyramid.h"
#include "I18n/I18n.h"
#include "State.h"
#include "Utils/CacheInvalidation.h"
#include "Utils/CompileDedupe.h"
#include "Utils/CompileThreadLimit.h"
#include "Utils/ContentHash.h"
#include "Utils/D3D.h"
#include "Utils/FeatureFlipImpact.h"
#include "Utils/GenerationClaim.h"
#include "Utils/Logging.h"
#include "Utils/ShaderCacheManifest.h"
#include "Utils/ShaderCompileFlags.h"
#include "Utils/ShaderContentStore.h"
#include "Utils/ShaderCostEstimate.h"
#include "Utils/ShaderLookupCache.h"
#include "Utils/ShaderSourceDependencies.h"
#include "Utils/ShaderTaskSteps.h"
#include "Utils/StandaloneShaderCacheKey.h"
#include "Utils/StringUtils.h"

#include "Features/DynamicCubemaps.h"
#include "Features/ExtendedMaterials.h"
#include "Features/RenderDoc.h"
#include "Features/ReverseZ.h"
#include "Features/TreeWind.h"
#include "Features/VolumetricLighting.h"

#include "Plugin.h"

namespace SIE
{
	namespace TaskSteps = Util::ShaderTaskSteps;

	// Chrono-free snapshot of compile counters for consumers that can't include
	// ShaderCache.h (see ShaderCompileStatus.h). Thread-safe: atomics + the
	// shader-map lock inside GetCurrentFailedCount.
	ShaderCompileStatus GetShaderCompileStatus()
	{
		auto* cache = globals::shaderCache;
		if (!cache)
			return {};
		// Read the task counters once and derive `compiling` from the same
		// snapshot, so callers never observe compiling=false with work still
		// outstanding. Named-field init avoids depending on member order.
		const uint64_t completed = cache->GetCompletedTasks();
		const uint64_t failed = cache->GetFailedTasks();
		const uint64_t total = cache->GetTotalTasks();
		ShaderCompileStatus status{};
		status.valid = true;
		status.compiling = completed + failed < total;
		status.completedTasks = completed;
		status.totalTasks = total;
		status.failedTasks = failed;
		status.currentFailedCount = cache->GetCurrentFailedCount();
		return status;
	}

	// Shared by GetMaxShaderMTime and GetShaderContentDigest so a closure is
	// parsed for #includes at most once per session no matter which caller
	// (or both) queries it first.
	ShaderSourceDependencies g_shaderIncludeParseCache;

	static std::chrono::system_clock::time_point GetMaxShaderMTime(
		const std::filesystem::path& path,
		const std::filesystem::path& shadersRoot,
		ShaderIncludeParseCache& parseCache,
		Util::ContentHash::Hash128* fingerprint = nullptr)
	{
		std::unordered_map<std::string, std::chrono::system_clock::time_point> callResults;
		return GetMaxShaderMTimeInternal(path, shadersRoot, parseCache, callResults, fingerprint);
	}

	// Root-only memo of GetShaderContentDigest's closure digest; interior nodes
	// must never be memoized here, since callResults is only valid per-traversal.
	struct ClosureDigestEntry
	{
		Util::ContentHash::Hash128 closureFingerprint;
		Util::ContentHash::Hash128 digest;
	};
	std::unordered_map<std::string, ClosureDigestEntry> g_shaderClosureDigestCache;
	std::mutex g_shaderClosureDigestCacheMutex;

	/// Merkle-style content digest over a shader source and its recursive quoted
	/// includes (path-sorted, so ordering doesn't affect the result). Reads the
	/// same parse cache GetMaxShaderMTimeInternal populates rather than
	/// re-scanning for #includes itself. nullopt only if the root is unreadable;
	/// an unreadable descendant is skipped, not fatal to the whole digest.
	static std::optional<Util::ContentHash::Hash128> GetShaderContentDigestInternal(
		const std::filesystem::path& path,
		std::unordered_map<std::string, IncludeParseEntry>& parseCache,
		std::mutex& parseCacheMutex,
		std::unordered_map<std::string, std::optional<Util::ContentHash::Hash128>>& callResults)
	{
		const std::string key = NormalizedPathKey(path);
		if (auto it = callResults.find(key); it != callResults.end())
			return it->second;
		callResults[key] = std::nullopt;  // cycle guard: a cycle contributes nothing extra to its own combine

		std::error_code ec;
		const auto selfMTime = std::chrono::clock_cast<std::chrono::system_clock>(std::filesystem::last_write_time(path, ec));

		std::optional<Util::ContentHash::Hash128> selfHash;
		std::vector<std::filesystem::path> includes;
		{
			std::lock_guard lock(parseCacheMutex);
			if (auto it = parseCache.find(key); it != parseCache.end()) {
				includes = it->second.includes;
				if (!ec && it->second.selfMTime == selfMTime && it->second.selfContentHash.has_value())
					selfHash = it->second.selfContentHash;
			}
		}

		if (!selfHash) {
			selfHash = Util::ContentHash::HashFile(path);
			if (selfHash && !ec) {
				std::lock_guard lock(parseCacheMutex);
				// Only attach the hash to the parse that produced this mtime, or a stale include list pairs with it.
				if (auto it = parseCache.find(key); it != parseCache.end() && it->second.selfMTime == selfMTime)
					it->second.selfContentHash = selfHash;
			}
		}
		if (!selfHash) {
			callResults[key] = std::nullopt;
			return std::nullopt;
		}

		std::vector<std::pair<std::string, std::filesystem::path>> keyedIncludes;
		keyedIncludes.reserve(includes.size());
		for (auto& inc : includes)
			keyedIncludes.emplace_back(NormalizedPathKey(inc), inc);
		std::sort(keyedIncludes.begin(), keyedIncludes.end(), [](const auto& a, const auto& b) { return a.first < b.first; });

		auto combined = *selfHash;
		for (const auto& [includeKey, includePath] : keyedIncludes) {
			if (auto childHash = GetShaderContentDigestInternal(includePath, parseCache, parseCacheMutex, callResults))
				combined = Util::ContentHash::CombineHashes(combined, *childHash);
		}

		callResults[key] = combined;
		return combined;
	}

	static std::optional<Util::ContentHash::Hash128> GetShaderContentDigest(
		const std::filesystem::path& path,
		const std::filesystem::path& shadersRoot)
	{
		// Builds this call's closure fingerprint, checked against the digest memo
		// below so a repeat call for the same source skips the recursive walk.
		Util::ContentHash::Hash128 fingerprint{};
		const auto parseCache = g_shaderIncludeParseCache.Snapshot();
		GetMaxShaderMTime(path, shadersRoot, *parseCache, &fingerprint);

		const std::string rootKey = NormalizedPathKey(path);
		{
			std::lock_guard lock(g_shaderClosureDigestCacheMutex);
			if (auto it = g_shaderClosureDigestCache.find(rootKey);
				it != g_shaderClosureDigestCache.end() && it->second.closureFingerprint == fingerprint)
				return it->second.digest;
		}

		std::unordered_map<std::string, std::optional<Util::ContentHash::Hash128>> callResults;
		const auto result = GetShaderContentDigestInternal(path, parseCache->entries, parseCache->mutex, callResults);
		if (result) {
			std::lock_guard lock(g_shaderClosureDigestCacheMutex);
			g_shaderClosureDigestCache[rootKey] = ClosureDigestEntry{ fingerprint, *result };
		}
		return result;
	}

	// Times a digest computation and folds it into the cache's running stats, so
	// the two call sites (the disk-cache validity check and the post-compile
	// manifest write) share one measurement instead of duplicating the
	// QueryPerformanceCounter dance ProcessCompilationSet already uses for task timing.
	static std::optional<Util::ContentHash::Hash128> GetShaderContentDigestTimed(
		const std::filesystem::path& path,
		const std::filesystem::path& shadersRoot,
		ShaderCache& cache)
	{
		LARGE_INTEGER start, end, freq;
		QueryPerformanceFrequency(&freq);
		QueryPerformanceCounter(&start);
		auto result = GetShaderContentDigest(path, shadersRoot);
		QueryPerformanceCounter(&end);
		cache.RecordDigestComputeTime((end.QuadPart - start.QuadPart) * 1000000LL / freq.QuadPart);
		return result;
	}

	/// Manifest key for a GetDiskPath() result: the path relative to
	/// Data/ShaderCache/, narrow-encoded, matching what SyncShaderDeploy.cmake
	/// and hlslkit will use for the same blob.
	static std::string GetManifestKey(const std::wstring& diskPath)
	{
		static constexpr std::wstring_view prefix = L"Data/ShaderCache/";
		const std::wstring_view rel = diskPath.starts_with(prefix) ? std::wstring_view(diskPath).substr(prefix.size()) : std::wstring_view(diskPath);
		return Util::WStringToString(std::wstring(rel));
	}

	/// True only for a whole DXBC container; a torn or corrupt cache file must never reach CreateXShader.
	static bool IsIntactDxbc(ID3DBlob* blob)
	{
		constexpr size_t kHeaderSize = 32;
		constexpr size_t kTotalSizeOffset = 24;
		if (!blob || blob->GetBufferSize() < kHeaderSize)
			return false;
		const auto* bytes = static_cast<const uint8_t*>(blob->GetBufferPointer());
		uint32_t totalSize = 0;
		std::memcpy(&totalSize, bytes + kTotalSizeOffset, sizeof(totalSize));
		return std::memcmp(bytes, "DXBC", 4) == 0 && totalSize == blob->GetBufferSize();
	}

	/// Reads a whole DXBC container; only writable cache files may be removed on corruption.
	static winrt::com_ptr<ID3DBlob> ReadIntactBlob(const std::wstring& diskPath, bool removeCorrupt = true)
	{
		winrt::com_ptr<ID3DBlob> blob;
		if (FAILED(D3DReadFileToBlob(diskPath.c_str(), blob.put())))
			return nullptr;
		if (IsIntactDxbc(blob.get()))
			return blob;
		logger::warn("Ignoring corrupt cached shader {}", Util::WStringToString(diskPath));
		if (removeCorrupt) {
			std::error_code ec;
			std::filesystem::remove(diskPath, ec);
		}
		return nullptr;
	}

	/// Writes via a sibling temp file and rename so a crash mid-write cannot leave a torn blob at diskPath.
	static bool WriteBlobAtomic(const std::wstring& diskPath, ID3DBlob* blob)
	{
		// A temp name per call: two compiles of one key (two threads, or two game instances) must not
		// write or delete each other's temp file. Both renames carry the same bytes, so either may win.
		static std::atomic<uint32_t> tempCounter{ 0 };
		const std::wstring tempPath = std::format(L"{}.{}-{}-{}.tmp", diskPath, GetCurrentProcessId(), GetCurrentThreadId(),
			tempCounter.fetch_add(1, std::memory_order_relaxed));
		std::error_code ec;
		if (SUCCEEDED(D3DWriteBlobToFile(blob, tempPath.c_str(), true))) {
			std::filesystem::rename(tempPath, diskPath, ec);
			if (!ec)
				return true;
		}
		std::filesystem::remove(tempPath, ec);
		return false;
	}

	/// Link timestamp, image size and checksum of the loaded d3dcompiler, read from its PE header in memory,
	/// so a compiler update cannot reuse bytecode the old one built. Empty if the module cannot be identified.
	static const std::string& GetCompilerIdentity()
	{
		static const std::string identity = []() -> std::string {
			const HMODULE module = GetModuleHandleW(L"d3dcompiler_47.dll");
			if (!module)
				return {};
			const auto* base = reinterpret_cast<const std::byte*>(module);
			const auto* dosHeader = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
			if (dosHeader->e_magic != IMAGE_DOS_SIGNATURE)
				return {};
			const auto* ntHeaders = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dosHeader->e_lfanew);
			if (ntHeaders->Signature != IMAGE_NT_SIGNATURE)
				return {};
			return std::format("{:08x}:{:08x}:{:08x}", ntHeaders->FileHeader.TimeDateStamp, ntHeaders->OptionalHeader.SizeOfImage, ntHeaders->OptionalHeader.CheckSum);
		}();
		return identity;
	}

	/// Shares one compile between tasks with identical preprocessed code and compile inputs.
	static Util::CompileDedupe::Registry& GetCompileDedupe()
	{
		static Util::CompileDedupe::Registry registry;
		return registry;
	}

	static const std::filesystem::path& DiskCachePath();
	static const std::filesystem::path& PreviousDiskCachePath();
	static Util::ShaderCacheManifest::Manifest& GetShaderCacheManifest();

	static std::mutex g_previousManifestMutex;
	static std::shared_ptr<Util::ShaderCacheManifest::Manifest> g_previousManifest;

	/// The rollback slot's manifest, loaded on first use.
	static std::shared_ptr<Util::ShaderCacheManifest::Manifest> GetPreviousManifest()
	{
		std::scoped_lock lock(g_previousManifestMutex);
		if (!g_previousManifest) {
			g_previousManifest = std::make_shared<Util::ShaderCacheManifest::Manifest>();
			g_previousManifest->Load(PreviousDiskCachePath() / L"Manifest.json");
		}
		return g_previousManifest;
	}

	/// Drops the loaded rollback manifest; call whenever the cache slots change.
	static void ResetPreviousManifest()
	{
		std::scoped_lock lock(g_previousManifestMutex);
		g_previousManifest.reset();
	}

	enum class SharedCompileSource
	{
		None,
		Dedupe,
		ActiveCache,
		PreviousCache,
		ContentStore
	};

	/// Read the exact bytecode attested by this cache slot's manifest.
	static winrt::com_ptr<ID3DBlob> ReadRecordedBlob(const std::wstring& diskPath, const std::string& relative, const Util::ShaderCacheManifest::Manifest& manifest)
	{
		auto blob = ReadIntactBlob(diskPath);
		if (blob && manifest.MatchesRecordedBlob(relative, blob->GetBufferPointer(), blob->GetBufferSize()))
			return blob;
		return nullptr;
	}

	/// Finds an intact blob compiled from exactly this code in the active cache or the rollback slot.
	static winrt::com_ptr<ID3DBlob> FindReusableBlob(const Util::ContentHash::Hash128& a_key, const std::wstring& a_diskPath, SharedCompileSource& a_source)
	{
		const auto relative = GetManifestKey(a_diskPath);
		const auto keyHex = a_key.ToHex();
		auto& active = GetShaderCacheManifest();
		if (active.GetContentKey(relative) == keyHex) {
			if (auto blob = ReadRecordedBlob(a_diskPath, relative, active)) {
				a_source = SharedCompileSource::ActiveCache;
				return blob;
			}
		}
		const auto previousBlob = (PreviousDiskCachePath() / relative).wstring();
		const auto previous = GetPreviousManifest();
		if (previous->GetContentKey(relative) == keyHex) {
			if (auto blob = ReadRecordedBlob(previousBlob, relative, *previous)) {
				a_source = SharedCompileSource::PreviousCache;
				return blob;
			}
		}
		return nullptr;
	}

	static Util::ShaderCacheManifest::Manifest& GetShaderCacheManifest()
	{
		static Util::ShaderCacheManifest::Manifest manifest;
		static std::once_flag loaded;
		std::call_once(loaded, [] { manifest.Load(L"Data/ShaderCache/Manifest.json"); });
		return manifest;
	}

	// Developer Mode, the custom Shader Defines setting and the optimization policy affect every
	// compile without changing a shader's own source; fold all of them into the digest so flipping
	// any forces a recompile instead of reusing a mismatched blob.
	// Takes the compile policy rather than re-reading State: a toggle that lands between the compile
	// and the manifest write would otherwise record a digest for flags the bytecode does not have.
	static Util::ContentHash::Hash128 GetGlobalDefinesDigest(ShaderClass a_shaderClass, RE::BSShader::Type a_type,
		bool a_partialPrecision, bool a_avoidFlowControl)
	{
		const bool lightingPixel = a_shaderClass == ShaderClass::Pixel && a_type == RE::BSShader::Type::Lighting;
		const bool effectPixel = a_shaderClass == ShaderClass::Pixel && a_type == RE::BSShader::Type::Effect;
		std::string state;
		if (ShaderCache::IsDebugCompile())
			state += "D3DCOMPILE_SKIP_OPTIMIZATION;D3DCOMPILE_DEBUG;";
		if (globals::game::isVR)
			state += "VR;";
		state += Util::ShaderCompileFlags::DigestTag(Util::ShaderCompileFlags::SkipsOptimization(
			lightingPixel, effectPixel, a_partialPrecision, a_avoidFlowControl));
		state += globals::state->GetDefinesString();
		return Util::ContentHash::HashString(state);
	}

	static std::string GetCurrentCompileFlagsTag()
	{
		return Util::CacheInvalidation::BuildCompileFlagsTag(
			globals::state->enablePartialPrecision.load(std::memory_order_relaxed),
			globals::state->enableAvoidFlowControl.load(std::memory_order_relaxed));
	}

	class PrecompiledShaderCache
	{
	public:
		PrecompiledShaderCache()
		{
			CSimpleIniA ini;
			ini.SetUnicode();
			if (ini.LoadFile((root / L"Info.ini").c_str()) < 0 ||
				std::string_view(ini.GetValue("Cache", "Runtime", "")) != (globals::game::isVR ? "VR" : "SE"))
				return;
			manifest.Load(root / L"Manifest.json", true);
			if (!manifest.Empty())
				compileFlags = ini.GetValue("Cache", "CompileFlags", "");
		}

		bool Available() const
		{
			return !compileFlags.empty() && !disabled.load(std::memory_order_relaxed) && compileFlags == GetCurrentCompileFlagsTag();
		}

		std::optional<std::string> Digest(const std::string& key) const
		{
			return Available() ? manifest.Get(key) : std::nullopt;
		}

		winrt::com_ptr<ID3DBlob> Read(const std::string& key) const
		{
			const std::filesystem::path relative{ key };
			if (relative.has_root_path() || std::ranges::find(relative, L"..") != relative.end())
				return nullptr;
			auto blob = ReadIntactBlob((root / relative).wstring(), false);
			if (blob && manifest.IsBytecodeAsRecorded(key, blob->GetBufferPointer(), blob->GetBufferSize(), true))
				return blob;
			return nullptr;
		}

		void Exclude(const std::string& key) { manifest.Forget(key); }
		void ExcludeDirectory(const std::string& prefix)
		{
			manifest.PruneIf([&](const auto& key) { return key.starts_with(prefix); });
		}
		void ExcludeAll() { disabled.store(true, std::memory_order_relaxed); }

	private:
		const std::filesystem::path root = Util::PathHelpers::GetCommunityShaderPath() / L"PrecompiledShaderCache";
		std::string compileFlags;
		Util::ShaderCacheManifest::Manifest manifest;
		std::atomic_bool disabled{ false };
	};

	static PrecompiledShaderCache& GetPrecompiledCache()
	{
		static PrecompiledShaderCache pack;
		return pack;
	}

	void ShaderCache::ExcludePrecompiledShader(const std::wstring& diskPath)
	{
		GetPrecompiledCache().Exclude(GetManifestKey(diskPath));
	}

	// `key` already encodes the descriptor's actual #defines; omitting it lets a C++-side
	// change to that mapping keep a stale disk-cached blob reading as valid forever.
	static Util::ContentHash::Hash128 GetPerShaderDefinesDigest(const std::string& key)
	{
		return Util::ContentHash::HashString(key);
	}

	using FeatureDefines = std::set<std::string, std::less<>>;
	static std::atomic<std::shared_ptr<const FeatureDefines>> g_addedFeatureDefines;

	// Batches manifest writes instead of re-serializing the whole file per
	// shader; CompilationSet::Complete() guarantees a final flush per batch.
	constexpr uint64_t kManifestFlushBatchSize = 25;
	// Slow compiles finish one by one at the end; without a time limit, quitting then discards them.
	constexpr uint64_t kManifestFlushIntervalMs = 5000;
	std::atomic<uint64_t> g_manifestPendingWrites = 0;
	std::atomic<uint64_t> g_manifestLastFlushMs = 0;

	static void RecordBlobDigest(Util::ShaderCacheManifest::Manifest& manifest, const std::string& key, const std::string& digestHex, ID3DBlob* blob)
	{
		manifest.Set(key, digestHex, Util::ContentHash::HashBytes(blob->GetBufferPointer(), blob->GetBufferSize()).ToHex());
	}

	static void RecordDigestAndMaybeFlush(Util::ShaderCacheManifest::Manifest& manifest, const std::string& key, const std::string& digestHex, ID3DBlob* blob)
	{
		RecordBlobDigest(manifest, key, digestHex, blob);
		const uint64_t lastFlushMs = g_manifestLastFlushMs.load(std::memory_order_acquire);
		const uint64_t nowMs = GetTickCount64();
		if (g_manifestPendingWrites.fetch_add(1, std::memory_order_relaxed) + 1 >= kManifestFlushBatchSize ||
			nowMs - lastFlushMs >= kManifestFlushIntervalMs) {
			g_manifestPendingWrites.store(0, std::memory_order_relaxed);
			g_manifestLastFlushMs.store(nowMs, std::memory_order_release);
			manifest.Save();
		}
	}

	/// Least recently used blobs beyond the user's limit are evicted; a cold build stores about 120 MB, 1.1 GB in Developer Mode.
	static uint64_t ContentStoreMaxBytes()
	{
		return static_cast<uint64_t>(globals::state->contentStoreMaxMB.load(std::memory_order_relaxed)) << 20;
	}

	static std::filesystem::path ContentStorePath()
	{
		return std::filesystem::path(L"Data/ShaderCache") / Util::CacheInvalidation::kContentStoreDirName;
	}

	/// Absolute store path as UTF-8, for logs and the menu; `path::string()` throws on characters outside the ANSI code page.
	static std::string ContentStoreDisplayPath()
	{
		std::error_code ec;
		const auto absolute = std::filesystem::absolute(ContentStorePath(), ec);
		return Util::WStringToString((ec ? ContentStorePath() : absolute).wstring());
	}

	/// The store once it has been opened, whether or not the setting is still on.
	static std::atomic<Util::ShaderContentStore::Store*> g_openedContentStore{ nullptr };

	/// Content-addressed blob store inside the disk cache; null while the setting is off or the compiler cannot be identified.
	static Util::ShaderContentStore::Store* GetContentStore()
	{
		if (!ShaderCache::Instance().IsDiskCache() || !globals::state->enableContentStore.load(std::memory_order_relaxed))
			return nullptr;
		if (GetCompilerIdentity().empty()) {
			static Util::OnceFlag warned;
			if (warned.First())
				logger::warn("Shader content store disabled: could not identify d3dcompiler_47.dll");
			return nullptr;
		}
		static Util::ShaderContentStore::Store& store = []() -> Util::ShaderContentStore::Store& {
			static Util::ShaderContentStore::Store created(ContentStorePath(), ContentStoreMaxBytes());
			// Before any Put, so unfinished writes from an earlier session can be removed in the same walk.
			Util::ShaderContentStore::Usage usage;
			const auto trimmed = created.Trim(ContentStoreMaxBytes(), true, &usage);
			logger::info("Shader content store: {} blobs, {} MB at {}, trimmed {} entries", usage.blobs, usage.bytes >> 20, ContentStoreDisplayPath(), trimmed);
			g_openedContentStore = &created;
			return created;
		}();
		// The limit can change after the store opened (slider, settings reload).
		store.SetMaxBytes(ContentStoreMaxBytes());
		return &store;
	}

	/// An intact stored blob for this key, or null on a miss. A corrupt entry is deleted.
	static winrt::com_ptr<ID3DBlob> ReadStoredBlob(const Util::ShaderContentStore::Store& a_store, const Util::ContentHash::Hash128& a_key)
	{
		const auto storeKey = Util::ShaderContentStore::StoreKey(a_key);
		auto blob = ReadIntactBlob(a_store.PathFor(storeKey).wstring());
		if (blob)
			a_store.Touch(storeKey);
		return blob;
	}

	/// A disk-cache load counts as a use of its stored blob, so Trim keeps it for the recompile after an invalidation.
	static void TouchStoredBlob(const std::string& a_manifestKey)
	{
		if (!globals::state->enableContentStore.load(std::memory_order_relaxed))
			return;
		if (const auto compileKey = GetShaderCacheManifest().GetContentKey(a_manifestKey)) {
			// Not GetContentStore(): opening the store trims it, which would run ahead of this session's touches.
			static const Util::ShaderContentStore::Store store(ContentStorePath());
			store.TouchCompileKey(*compileKey);
		}
	}

	// Custom include handler to track all includes during shader compilation
	class TrackingIncludeHandler : public ID3DInclude
	{
	public:
		// Captured include paths (normalized)
		std::vector<std::string> includes;
		// Owned buffers for include contents; kept alive for the lifetime of this handler
		std::vector<std::unique_ptr<char[]>> buffers;
		std::filesystem::path baseDir;
		std::filesystem::path sourcePath;

		TrackingIncludeHandler(const std::filesystem::path& source) :
			baseDir(source.parent_path()), sourcePath(source) {}

		HRESULT Open(D3D_INCLUDE_TYPE IncludeType, LPCSTR pFileName, LPCVOID /*pParentData*/, LPCVOID* ppData, UINT* pBytes) noexcept override
		{
			(void)IncludeType;
			*ppData = nullptr;
			*pBytes = 0;
			std::filesystem::path includePath;
			try {
				includePath = baseDir / pFileName;
				// Normalize path to reduce duplicates (weakly_canonical may throw)
				std::error_code ec;
				auto canonical = std::filesystem::weakly_canonical(includePath, ec);
				std::string openPath = (ec ? includePath.string() : canonical.string());
				std::string pathStr = openPath;
				// On Windows, normalize to lowercase for comparison
#ifdef _WIN32
				pathStr = Util::ToLowerAscii(pathStr);
#endif
				includes.push_back(pathStr);

				Util::ShaderInclude::File contents;
				Util::ShaderInclude::ReadError error;
				if (!Util::ShaderInclude::Read(openPath, contents, error)) {
					Util::ShaderInclude::Report(sourcePath, openPath, error);
					return E_FAIL;
				}
				buffers.push_back(std::move(contents.data));
				*ppData = buffers.back().get();
				*pBytes = contents.size;
				return S_OK;
			} catch (const std::bad_alloc&) {
				Util::ShaderInclude::Report(sourcePath, includePath,
					{ "prepare_include", ERROR_NOT_ENOUGH_MEMORY });
				return E_OUTOFMEMORY;
			} catch (...) {
				Util::ShaderInclude::Report(sourcePath, includePath,
					{ "prepare_include", ERROR_UNHANDLED_EXCEPTION });
				return E_FAIL;
			}
		}

		HRESULT Close(LPCVOID /*pData*/) noexcept override
		{
			// Buffers are owned by this handler; no action required on Close.
			return S_OK;
		}
	};

	class SharedBlob final : public ID3DBlob
	{
	public:
		explicit SharedBlob(ID3DBlob& a_source) :
			bytes(static_cast<const uint8_t*>(a_source.GetBufferPointer()),
				static_cast<const uint8_t*>(a_source.GetBufferPointer()) + a_source.GetBufferSize())
		{}

		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID a_riid, void** a_object) override
		{
			if (!a_object)
				return E_POINTER;
			if (a_riid == __uuidof(IUnknown) || a_riid == __uuidof(ID3DBlob)) {
				*a_object = static_cast<ID3DBlob*>(this);
				AddRef();
				return S_OK;
			}
			*a_object = nullptr;
			return E_NOINTERFACE;
		}

		ULONG STDMETHODCALLTYPE AddRef() override { return ++refCount; }

		ULONG STDMETHODCALLTYPE Release() override
		{
			const ULONG count = --refCount;
			if (count == 0)
				delete this;
			return count;
		}

		LPVOID STDMETHODCALLTYPE GetBufferPointer() override { return bytes.data(); }
		SIZE_T STDMETHODCALLTYPE GetBufferSize() override { return bytes.size(); }

	private:
		std::atomic<ULONG> refCount{ 1 };
		std::vector<uint8_t> bytes;
	};

	// Capacity of the preprocessor-define arrays handed to the per-type GetXShaderDefines writers, none of which
	// bounds-check. A Lighting permutation with many features loaded fills a large share of the array, and user
	// "Shader Defines" are written in front of it, so the capacity leaves headroom past both.
	constexpr size_t kMaxShaderDefines = 128;
	// User defines sit in front of the generated ones; cap them so the generated set always fits behind.
	constexpr size_t kMaxUserShaderDefines = 32;

	namespace SShaderCache
	{
		static std::string GetShaderString(ShaderClass, const RE::BSShader&, uint32_t, bool = false, const FeatureDefines* = nullptr);
		/**
		 * @brief Resolve image-space shader descriptor when applicable.
		 *
		 * If @p shader is an image-space shader, attempts to map it to a
		 * runtime image-space descriptor via GetImagespaceShaderDescriptor and
		 * returns true on success. If the shader is not image-space the
		 * function returns true and leaves @p descriptor unchanged. Returns
		 * false only when the shader is image-space and no valid descriptor
		 * could be resolved.
		 *
		 * This helper is used by the shader loading and caching code paths to
		 * determine whether an image-space shader can be loaded or cached. If
		 * this function returns false the caller should skip loading/compiling
		 * and caching that shader.
		 *
		 * @param shader The shader to resolve (may be an image-space shader).
		 * @param[out] descriptor Resolved descriptor for image-space shaders.
		 * @return True if descriptor is valid or not applicable, false on failure.
		 */
		static bool ResolveImageSpaceDescriptor(const RE::BSShader& shader, uint32_t& descriptor);
		/**
		@brief Get the BSShader::Type from the ShaderString
		@param a_key The key generated from GetShaderString
		@return A string with a valid BSShader::Type
		*/
		static std::string GetTypeFromShaderString(const std::string&);
		constexpr const char* VertexShaderProfile = "vs_5_0";
		constexpr const char* PixelShaderProfile = "ps_5_0";
		constexpr const char* ComputeShaderProfile = "cs_5_0";

		static std::wstring GetShaderPath(const std::string_view& name)
		{
			return std::format(L"Data/Shaders/{}.hlsl", std::wstring(name.begin(), name.end()));
		}

		// ImageSpace shaders are keyed by technique (fxpFilename) but all compile
		// from a shared source file named by originalShaderName instead.
		static std::string_view GetShaderSourceName(const RE::BSShader& shader)
		{
			return shader.shaderType == RE::BSShader::Type::ImageSpace ?
			           static_cast<const RE::BSImagespaceShader&>(shader).originalShaderName :
			           std::string_view(shader.fxpFilename);
		}

		static const char* GetShaderProfile(ShaderClass shaderClass)
		{
			switch (shaderClass) {
			case ShaderClass::Vertex:
				return VertexShaderProfile;
			case ShaderClass::Pixel:
				return PixelShaderProfile;
			case ShaderClass::Compute:
				return ComputeShaderProfile;
			case ShaderClass::Total:
				break;
			}
			return nullptr;
		}

		static void GetLightingShaderDefines(uint32_t descriptor, std::span<D3D_SHADER_MACRO> defines)
		{
			constexpr auto pbrMato = static_cast<uint32_t>(ShaderCache::LightingShaderFlags::PbrMato);
			uint32_t variantMask = pbrMato;
			for (auto* feature : Feature::GetFeatureList()) {
				if (feature->loaded)
					variantMask |= feature->GetLightingVariantFlag();
			}

			RE::GetLightingShaderDefines(descriptor & ~variantMask, reinterpret_cast<REX::W32::D3D_SHADER_MACRO*>(defines.data()));

			size_t lastIndex = std::ranges::find_if(defines, [](const D3D_SHADER_MACRO& macro) { return macro.Name == nullptr; }) - defines.begin();

			if (descriptor & static_cast<uint32_t>(ShaderCache::LightingShaderFlags::Deferred)) {
				defines[lastIndex++] = { "DEFERRED", nullptr };
			}
			if ((descriptor & static_cast<uint32_t>(ShaderCache::LightingShaderFlags::TruePbr)) != 0) {
				defines[lastIndex++] = { "TRUE_PBR", nullptr };
				if ((descriptor & static_cast<uint32_t>(ShaderCache::LightingShaderFlags::AnisoLighting)) != 0) {
					defines[lastIndex++] = { "GLINT", nullptr };
				}
			} else if ((descriptor & pbrMato) && (descriptor & static_cast<uint32_t>(ShaderCache::LightingShaderFlags::ProjectedUV))) {
				defines[lastIndex++] = { "PBR_MATO", nullptr };
				defines[lastIndex++] = { "GLINT", nullptr };
			}
			if ((descriptor & static_cast<uint32_t>(ShaderCache::LightingShaderFlags::FurShells)) != 0) {
				defines[lastIndex++] = { "FUR_SHELLS", nullptr };
				if ((descriptor & static_cast<uint32_t>(ShaderCache::LightingShaderFlags::FurShellsDepth)) != 0) {
					defines[lastIndex++] = { "FUR_SHELLS_DEPTH", nullptr };
				}
			}
			for (auto* feature : Feature::GetFeatureList()) {
				if (!feature->loaded)
					continue;
				const uint32_t flag = feature->GetLightingVariantFlag();
				const auto define = feature->GetLightingVariantDefine();
				if (flag != 0 && !define.empty() && (descriptor & flag) != 0)
					defines[lastIndex++] = { define.data(), nullptr };
			}

			for (auto* feature : Feature::GetFeatureList()) {
				if (feature->loaded && feature->HasShaderDefine(RE::BSShader::Type::Lighting)) {
					defines[lastIndex++] = { feature->GetShaderDefineName().data(), nullptr };
					auto options = feature->GetShaderDefineOptions();
					if (!options.empty()) {
						for (auto& option : options) {
							const char* definition = option.second.empty() ? nullptr : option.second.data();
							defines[lastIndex++] = { option.first.data(), definition };
						}
					}
				}
			}

			defines[lastIndex] = { nullptr, nullptr };
		}

		static void GetBloodSplaterShaderDefines(uint32_t descriptor, std::span<D3D_SHADER_MACRO> defines)
		{
			size_t lastIndex = 0;
			if (descriptor == static_cast<uint32_t>(ShaderCache::BloodSplatterShaderTechniques::Splatter)) {
				defines[lastIndex++] = { "SPLATTER", nullptr };
			} else if (descriptor == static_cast<uint32_t>(ShaderCache::BloodSplatterShaderTechniques::Flare)) {
				defines[lastIndex++] = { "FLARE", nullptr };
			}

			for (auto* feature : Feature::GetFeatureList()) {
				if (feature->loaded && feature->HasShaderDefine(RE::BSShader::Type::BloodSplatter)) {
					defines[lastIndex++] = { feature->GetShaderDefineName().data(), nullptr };
					auto options = feature->GetShaderDefineOptions();
					if (!options.empty()) {
						for (auto& option : options) {
							const char* definition = option.second.empty() ? nullptr : option.second.data();
							defines[lastIndex++] = { option.first.data(), definition };
						}
					}
				}
			}

			defines[lastIndex] = { nullptr, nullptr };
		}

		static void GetDistantTreeShaderDefines(uint32_t descriptor, std::span<D3D_SHADER_MACRO> defines)
		{
			const auto technique = descriptor & 1;
			size_t lastIndex = 0;
			if (technique == static_cast<uint32_t>(ShaderCache::DistantTreeShaderTechniques::Depth)) {
				defines[lastIndex++] = { "RENDER_DEPTH", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::DistantTreeShaderFlags::AlphaTest)) {
				defines[lastIndex++] = { "DO_ALPHA_TEST", nullptr };
			}

			if (descriptor & static_cast<uint32_t>(ShaderCache::DistantTreeShaderFlags::Deferred)) {
				defines[lastIndex++] = { "DEFERRED", nullptr };
			}

			for (auto* feature : Feature::GetFeatureList()) {
				if (feature->loaded && feature->HasShaderDefine(RE::BSShader::Type::DistantTree)) {
					defines[lastIndex++] = { feature->GetShaderDefineName().data(), nullptr };
					auto options = feature->GetShaderDefineOptions();
					if (!options.empty()) {
						for (auto& option : options) {
							const char* definition = option.second.empty() ? nullptr : option.second.data();
							defines[lastIndex++] = { option.first.data(), definition };
						}
					}
				}
			}

			defines[lastIndex] = { nullptr, nullptr };
		}

		static void GetSkyShaderDefines(uint32_t descriptor, std::span<D3D_SHADER_MACRO> defines)
		{
			using enum ShaderCache::SkyShaderTechniques;

			const auto technique = static_cast<ShaderCache::SkyShaderTechniques>(descriptor & 255);
			size_t lastIndex = 0;
			switch (technique) {
			case SunOcclude:
				{
					defines[lastIndex++] = { "OCCLUSION", nullptr };
					break;
				}
			case SunGlare:
				{
					defines[lastIndex++] = { "TEX", nullptr };
					defines[lastIndex++] = { "DITHER", nullptr };
					break;
				}
			case MoonAndStarsMask:
				{
					defines[lastIndex++] = { "TEX", nullptr };
					defines[lastIndex++] = { "MOONMASK", nullptr };
					break;
				}
			case Stars:
				{
					defines[lastIndex++] = { "HORIZFADE", nullptr };
					break;
				}
			case Clouds:
				{
					defines[lastIndex++] = { "TEX", nullptr };
					defines[lastIndex++] = { "CLOUDS", nullptr };
					break;
				}
			case CloudsLerp:
				{
					defines[lastIndex++] = { "TEX", nullptr };
					defines[lastIndex++] = { "CLOUDS", nullptr };
					defines[lastIndex++] = { "TEXLERP", nullptr };
					break;
				}
			case CloudsFade:
				{
					defines[lastIndex++] = { "TEX", nullptr };
					defines[lastIndex++] = { "CLOUDS", nullptr };
					defines[lastIndex++] = { "TEXFADE", nullptr };
					break;
				}
			case Texture:
				{
					defines[lastIndex++] = { "TEX", nullptr };
					break;
				}
			case Sky:
				{
					defines[lastIndex++] = { "DITHER", nullptr };
					break;
				}
			}

			uint32_t flags = descriptor >> 8;

			if (flags) {
				defines[lastIndex++] = { "DEFERRED", nullptr };
			}

			for (auto* feature : Feature::GetFeatureList()) {
				if (feature->loaded && feature->HasShaderDefine(RE::BSShader::Type::Sky)) {
					defines[lastIndex++] = { feature->GetShaderDefineName().data(), nullptr };
					auto options = feature->GetShaderDefineOptions();
					if (!options.empty()) {
						for (auto& option : options) {
							const char* definition = option.second.empty() ? nullptr : option.second.data();
							defines[lastIndex++] = { option.first.data(), definition };
						}
					}
				}
			}

			defines[lastIndex] = { nullptr, nullptr };
		}

		static void GetGrassShaderDefines(uint32_t descriptor, std::span<D3D_SHADER_MACRO> defines)
		{
			const auto technique = descriptor & 0b1111;
			size_t lastIndex = 0;
			if (technique == static_cast<uint32_t>(ShaderCache::GrassShaderTechniques::RenderDepthStencil) ||
				technique == static_cast<uint32_t>(ShaderCache::GrassShaderTechniques::RenderDepth)) {
				defines[lastIndex++] = { "RENDER_DEPTH", nullptr };
			} else if (technique == static_cast<uint32_t>(ShaderCache::GrassShaderTechniques::TruePbr)) {
				defines[lastIndex++] = { "TRUE_PBR", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::GrassShaderFlags::AlphaTest)) {
				defines[lastIndex++] = { "DO_ALPHA_TEST", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::GrassShaderFlags::SimpleShading)) {
				defines[lastIndex++] = { "GRASS_SIMPLE_SHADING", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::GrassShaderFlags::PbrNoFuzz)) {
				defines[lastIndex++] = { "GRASS_PBR_NO_FUZZ", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::GrassShaderFlags::PbrNoDisplacement)) {
				defines[lastIndex++] = { "GRASS_PBR_NO_DISPLACEMENT", nullptr };
			}

			for (auto* feature : Feature::GetFeatureList()) {
				if (feature->loaded && feature->HasShaderDefine(RE::BSShader::Type::Grass)) {
					defines[lastIndex++] = { feature->GetShaderDefineName().data(), nullptr };
					auto options = feature->GetShaderDefineOptions();
					if (!options.empty()) {
						for (auto& option : options) {
							const char* definition = option.second.empty() ? nullptr : option.second.data();
							defines[lastIndex++] = { option.first.data(), definition };
						}
					}
				}
			}

			defines[lastIndex] = { nullptr, nullptr };
		}

		static void GetParticleShaderDefines(uint32_t descriptor, std::span<D3D_SHADER_MACRO> defines)
		{
			using enum ShaderCache::ParticleShaderTechniques;

			const auto technique = static_cast<ShaderCache::ParticleShaderTechniques>(descriptor);
			size_t lastIndex = 0;
			switch (technique) {
			case Particles:
				break;
			case ParticlesGryColor:
				{
					defines[lastIndex++] = { "GRAYSCALE_TO_COLOR", nullptr };
					break;
				}
			case ParticlesGryAlpha:
				{
					defines[lastIndex++] = { "GRAYSCALE_TO_ALPHA", nullptr };
					break;
				}
			case ParticlesGryColorAlpha:
				{
					defines[lastIndex++] = { "GRAYSCALE_TO_COLOR", nullptr };
					defines[lastIndex++] = { "GRAYSCALE_TO_ALPHA", nullptr };
					break;
				}
			case EnvCubeSnow:
				{
					defines[lastIndex++] = { "ENVCUBE", nullptr };
					defines[lastIndex++] = { "SNOW", nullptr };
					break;
				}
			case EnvCubeRain:
				{
					defines[lastIndex++] = { "ENVCUBE", nullptr };
					defines[lastIndex++] = { "RAIN", nullptr };
					break;
				}
			}

			for (auto* feature : Feature::GetFeatureList()) {
				if (feature->loaded && feature->HasShaderDefine(RE::BSShader::Type::Particle)) {
					defines[lastIndex++] = { feature->GetShaderDefineName().data(), nullptr };
					auto options = feature->GetShaderDefineOptions();
					if (!options.empty()) {
						for (auto& option : options) {
							const char* definition = option.second.empty() ? nullptr : option.second.data();
							defines[lastIndex++] = { option.first.data(), definition };
						}
					}
				}
			}

			defines[lastIndex] = { nullptr, nullptr };
		}

		static void GetEffectShaderDefines(uint32_t descriptor, std::span<D3D_SHADER_MACRO> defines)
		{
			size_t lastIndex = 0;

			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::Vc)) {
				defines[lastIndex++] = { "VC", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::TexCoord)) {
				defines[lastIndex++] = { "TEXCOORD", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::TexCoordIndex)) {
				defines[lastIndex++] = { "TEXCOORD_INDEX", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::Skinned)) {
				defines[lastIndex++] = { "SKINNED", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::Normals)) {
				defines[lastIndex++] = { "NORMALS", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::BinormalTangent)) {
				defines[lastIndex++] = { "BINORMAL_TANGENT", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::Texture)) {
				defines[lastIndex++] = { "TEXTURE", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::IndexedTexture)) {
				defines[lastIndex++] = { "INDEXED_TEXTURE", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::Falloff)) {
				defines[lastIndex++] = { "FALLOFF", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::AddBlend)) {
				defines[lastIndex++] = { "ADDBLEND", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::MultBlend)) {
				defines[lastIndex++] = { "MULTBLEND", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::Particles)) {
				defines[lastIndex++] = { "PARTICLES", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::StripParticles)) {
				defines[lastIndex++] = { "STRIP_PARTICLES", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::Blood)) {
				defines[lastIndex++] = { "BLOOD", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::Membrane)) {
				defines[lastIndex++] = { "MEMBRANE", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::Lighting)) {
				defines[lastIndex++] = { "LIGHTING", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::ProjectedUv)) {
				defines[lastIndex++] = { "PROJECTED_UV", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::Soft)) {
				defines[lastIndex++] = { "SOFT", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::GrayscaleToColor)) {
				defines[lastIndex++] = { "GRAYSCALE_TO_COLOR", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::GrayscaleToAlpha)) {
				defines[lastIndex++] = { "GRAYSCALE_TO_ALPHA", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::IgnoreTexAlpha)) {
				defines[lastIndex++] = { "IGNORE_TEX_ALPHA", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::MultBlendDecal)) {
				defines[lastIndex++] = { "MULTBLEND_DECAL", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::AlphaTest)) {
				defines[lastIndex++] = { "ALPHA_TEST", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::SkyObject)) {
				defines[lastIndex++] = { "SKY_OBJECT", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::MsnSpuSkinned)) {
				defines[lastIndex++] = { "MSN_SPU_SKINNED", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::MotionVectorsNormals)) {
				defines[lastIndex++] = { "MOTIONVECTORS_NORMALS", nullptr };
			}

			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::Deferred)) {
				defines[lastIndex++] = { "DEFERRED", nullptr };
			}

			for (auto* feature : Feature::GetFeatureList()) {
				if (feature->loaded && feature->HasShaderDefine(RE::BSShader::Type::Effect)) {
					defines[lastIndex++] = { feature->GetShaderDefineName().data(), nullptr };
					auto options = feature->GetShaderDefineOptions();
					if (!options.empty()) {
						for (auto& option : options) {
							const char* definition = option.second.empty() ? nullptr : option.second.data();
							defines[lastIndex++] = { option.first.data(), definition };
						}
					}
				}
			}

			defines[lastIndex] = { nullptr, nullptr };
		}

		static void GetWaterShaderDefines(uint32_t descriptor, std::span<D3D_SHADER_MACRO> defines)
		{
			size_t lastIndex = 0;
			defines[lastIndex++] = { "WATER", nullptr };
			defines[lastIndex++] = { "FOG", nullptr };

			if (descriptor & static_cast<uint32_t>(ShaderCache::WaterShaderFlags::Vc)) {
				defines[lastIndex++] = { "VC", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::WaterShaderFlags::NormalTexCoord)) {
				defines[lastIndex++] = { "NORMAL_TEXCOORD", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::WaterShaderFlags::Reflections)) {
				defines[lastIndex++] = { "REFLECTIONS", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::WaterShaderFlags::Refractions)) {
				defines[lastIndex++] = { "REFRACTIONS", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::WaterShaderFlags::Depth)) {
				defines[lastIndex++] = { "DEPTH", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::WaterShaderFlags::Interior)) {
				defines[lastIndex++] = { "INTERIOR", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::WaterShaderFlags::Wading)) {
				defines[lastIndex++] = { "WADING", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::WaterShaderFlags::VertexAlphaDepth)) {
				defines[lastIndex++] = { "VERTEX_ALPHA_DEPTH", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::WaterShaderFlags::Cubemap)) {
				defines[lastIndex++] = { "CUBEMAP", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::WaterShaderFlags::Flowmap)) {
				defines[lastIndex++] = { "FLOWMAP", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::WaterShaderFlags::BlendNormals)) {
				defines[lastIndex++] = { "BLEND_NORMALS", nullptr };
			}

			const auto technique = (descriptor >> 11) & 0xF;
			if (technique == static_cast<uint32_t>(ShaderCache::WaterShaderTechniques::Underwater)) {
				defines[lastIndex++] = { "UNDERWATER", nullptr };
			} else if (technique == static_cast<uint32_t>(ShaderCache::WaterShaderTechniques::Lod)) {
				defines[lastIndex++] = { "LOD", nullptr };
			} else if (technique == static_cast<uint32_t>(ShaderCache::WaterShaderTechniques::Stencil)) {
				defines[lastIndex++] = { "STENCIL", nullptr };
			} else if (technique == static_cast<uint32_t>(ShaderCache::WaterShaderTechniques::Simple)) {
				defines[lastIndex++] = { "SIMPLE", nullptr };
			} else if (technique < 8) {
				static constexpr std::array<const char*, 8> numLightDefines = { { "0", "1", "2", "3", "4",
					"5", "6", "7" } };
				defines[lastIndex++] = { "SPECULAR", nullptr };
				defines[lastIndex++] = { "NUM_SPECULAR_LIGHTS", numLightDefines[technique] };
			}

			for (auto* feature : Feature::GetFeatureList()) {
				if (feature->loaded && feature->HasShaderDefine(RE::BSShader::Type::Water)) {
					defines[lastIndex++] = { feature->GetShaderDefineName().data(), nullptr };
					auto options = feature->GetShaderDefineOptions();
					if (!options.empty()) {
						for (auto& option : options) {
							const char* definition = option.second.empty() ? nullptr : option.second.data();
							defines[lastIndex++] = { option.first.data(), definition };
						}
					}
				}
			}

			defines[lastIndex] = { nullptr, nullptr };
		}

		static void GetUtilityShaderDefines(uint32_t descriptor, std::span<D3D_SHADER_MACRO> defines)
		{
			using enum ShaderCache::UtilityShaderFlags;

			size_t lastIndex = 0;
			const auto shadowMaskFlags = static_cast<uint32_t>(RenderShadowmask) |
			                             static_cast<uint32_t>(RenderShadowmaskDpb) |
			                             static_cast<uint32_t>(RenderShadowmaskPb) |
			                             static_cast<uint32_t>(RenderShadowmaskSpot);
			const bool hasShadowMask = (descriptor & shadowMaskFlags) != 0;

			if (descriptor & static_cast<uint32_t>(Vc)) {
				defines[lastIndex++] = { "VC", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(Texture)) {
				defines[lastIndex++] = { "TEXTURE", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(Skinned)) {
				defines[lastIndex++] = { "SKINNED", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(Normals)) {
				defines[lastIndex++] = { "NORMALS", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(AlphaTest)) {
				defines[lastIndex++] = { "ALPHA_TEST", nullptr };
			}

			if (descriptor & static_cast<uint32_t>(LodLandscape)) {
				if (descriptor &
					(static_cast<uint32_t>(RenderShadowmask) |
						static_cast<uint32_t>(RenderShadowmaskSpot))) {
					defines[lastIndex++] = { "FOCUS_SHADOW", nullptr };
				} else {
					defines[lastIndex++] = { "LOD_LANDSCAPE", nullptr };
				}
			}

			if ((descriptor & static_cast<uint32_t>(RenderNormal)) &&
				!(descriptor & static_cast<uint32_t>(RenderNormalClear))) {
				defines[lastIndex++] = { "RENDER_NORMAL", nullptr };

			} else if (!(descriptor & static_cast<uint32_t>(RenderNormal)) &&
					   (descriptor & static_cast<uint32_t>(RenderNormalClear))) {
				defines[lastIndex++] = { "RENDER_NORMAL_CLEAR", nullptr };

			} else if ((descriptor & static_cast<uint32_t>(RenderNormal)) &&
					   (descriptor & static_cast<uint32_t>(RenderNormalClear))) {
				defines[lastIndex++] = { "STENCIL_ABOVE_WATER", nullptr };
			}

			if (descriptor & static_cast<uint32_t>(RenderNormalFalloff)) {
				defines[lastIndex++] = { "RENDER_NORMAL_FALLOFF", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(RenderNormalClamp)) {
				defines[lastIndex++] = { "RENDER_NORMAL_CLAMP", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(RenderDepth)) {
				defines[lastIndex++] = { "RENDER_DEPTH", nullptr };
			}

			if (descriptor & static_cast<uint32_t>(OpaqueEffect)) {
				defines[lastIndex++] = { "OPAQUE_EFFECT", nullptr };

				if (!(descriptor & static_cast<uint32_t>(RenderShadowmap)) &&
					(descriptor & static_cast<uint32_t>(AdditionalAlphaMask))) {
					defines[lastIndex++] = { "ADDITIONAL_ALPHA_MASK", nullptr };
				}
				if (descriptor & static_cast<uint32_t>(GrayscaleToAlpha)) {
					defines[lastIndex++] = { "GRAYSCALE_TO_ALPHA", nullptr };
				}
			} else {
				if (descriptor & static_cast<uint32_t>(RenderShadowmap)) {
					defines[lastIndex++] = { "RENDER_SHADOWMAP", nullptr };

					if (descriptor & static_cast<uint32_t>(RenderShadowmapPb)) {
						defines[lastIndex++] = { "RENDER_SHADOWMAP_PB", nullptr };
					}
				} else if (descriptor &
						   static_cast<uint32_t>(AdditionalAlphaMask)) {
					defines[lastIndex++] = { "ADDITIONAL_ALPHA_MASK", nullptr };
				}
				if (descriptor & static_cast<uint32_t>(RenderShadowmapClamped)) {
					defines[lastIndex++] = { "RENDER_SHADOWMAP_CLAMPED", nullptr };
				}
			}

			if ((descriptor & static_cast<uint32_t>(GrayscaleMask)) &&
				!hasShadowMask) {
				defines[lastIndex++] = { "GRAYSCALE_MASK", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(RenderShadowmask)) {
				defines[lastIndex++] = { "RENDER_SHADOWMASK", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(RenderShadowmaskSpot)) {
				defines[lastIndex++] = { "RENDER_SHADOWMASKSPOT", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(RenderShadowmaskPb)) {
				defines[lastIndex++] = { "RENDER_SHADOWMASKPB", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(RenderShadowmaskDpb)) {
				defines[lastIndex++] = { "RENDER_SHADOWMASKDPB", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(RenderBaseTexture)) {
				defines[lastIndex++] = { "RENDER_BASE_TEXTURE", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(TreeAnim)) {
				defines[lastIndex++] = { "TREE_ANIM", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(LodObject)) {
				defines[lastIndex++] = { "LOD_OBJECT", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(LocalMapFogOfWar)) {
				defines[lastIndex++] = { "LOCALMAP_FOGOFWAR", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(TruePbr)) {
				defines[lastIndex++] = { "TRUE_PBR", nullptr };
			}

			if (hasShadowMask) {
				auto shaderFilter = (descriptor >> 17) & 0xFu;
				switch (shaderFilter) {
				case 0:
				case 1:
				case 2:
				case 4:
				case 8:
					break;
				default:
					logger::error("Unsupported Utility shadow-filter selector {:#x} in descriptor {:#010x}", shaderFilter, descriptor);
					shaderFilter = 0;
					break;
				}

				static constexpr std::array<const char*, 9> shadowFilters = {
					{ "0", "1", "2", nullptr, "4", nullptr, nullptr, nullptr, "8" }
				};
				defines[lastIndex++] = { "SHADOWFILTER", shadowFilters[shaderFilter] };
			} else if ((!(descriptor & static_cast<uint32_t>(OpaqueEffect)) &&
						   (descriptor &
							   static_cast<uint32_t>(RenderShadowmap))) ||
					   (descriptor & static_cast<uint32_t>(RenderDepth))) {
				if (descriptor & static_cast<uint32_t>(DepthWriteDecals)) {
					defines[lastIndex++] = { "DEPTH_WRITE_DECALS", nullptr };
				}
			} else {
				if (descriptor & (static_cast<uint32_t>(DepthWriteDecals) |
									 static_cast<uint32_t>(DebugColor))) {
					defines[lastIndex++] = { "DEBUG_COLOR", nullptr };
				}
				if (descriptor & static_cast<uint32_t>(DebugShadowSplit)) {
					defines[lastIndex++] = { "DEBUG_SHADOWSPLIT", nullptr };
				}
			}

			defines[lastIndex++] = { "SHADOWSPLITCOUNT", "3" };

			auto& reverseZ = globals::features::reverseZ;
			if (reverseZ.loaded && reverseZ.HasShaderDefine(RE::BSShader::Type::Utility)) {
				defines[lastIndex++] = { reverseZ.GetShaderDefineName().data(), nullptr };
			}

			if ((descriptor & 0x14000) != 0x14000 &&
				((descriptor & 0x20004000) == 0x4000 || (descriptor & 0x1E02000) == 0x2000) &&
				!(descriptor & 0x80) && (descriptor & 0x14000) != 0x10000) {
				defines[lastIndex++] = { "NO_PIXEL_SHADER", nullptr };
			}

			// Utility does not take the general feature defines (features that define for every shader type would
			// change Utility permutations); Tree Wind needs its define here so depth and shadows sway with Lighting.
			if (globals::features::treeWind.loaded && globals::features::treeWind.HasShaderDefine(RE::BSShader::Type::Utility)) {
				defines[lastIndex++] = { globals::features::treeWind.GetShaderDefineName().data(), nullptr };
			}
			// LOD land's depth pass snaps to the LAND heights as its Lighting pass does.
			if ((descriptor & static_cast<uint32_t>(LodLandscape)) && globals::features::extendedMaterials.loaded && globals::features::extendedMaterials.TerrainVTActive()) {
				defines[lastIndex++] = { "EM_TERRAIN_VT", nullptr };
			}

			defines[lastIndex++] = { nullptr, nullptr };
		}

		static void GetImagespaceShaderDefines(const RE::BSShader& shader, std::span<D3D_SHADER_MACRO> defines)
		{
			auto& isShader = const_cast<RE::BSImagespaceShader&>(static_cast<const RE::BSImagespaceShader&>(shader));
			auto* macros = reinterpret_cast<RE::BSImagespaceShader::ShaderMacro*>(defines.data());
			isShader.GetShaderMacros(macros);
			size_t lastIndex = std::ranges::find_if(defines, [](const D3D_SHADER_MACRO& macro) { return macro.Name == nullptr; }) - defines.begin();
			for (auto* feature : Feature::GetFeatureList()) {
				if (feature->loaded && feature->HasShaderDefine(RE::BSShader::Type::ImageSpace)) {
					defines[lastIndex++] = { feature->GetShaderDefineName().data(), nullptr };
					auto options = feature->GetShaderDefineOptions();
					if (!options.empty()) {
						for (auto& option : options) {
							const char* definition = option.second.empty() ? nullptr : option.second.data();
							defines[lastIndex++] = { option.first.data(), definition };
						}
					}
				}
			}
			if (globals::features::volumetricLighting.IsBlurShader(shader))
				defines[lastIndex++] = { "WINDOW", VolumetricLighting::BlurWindowDefine.c_str() };
			defines[lastIndex] = { nullptr, nullptr };
			return;
		}

		static void GetShaderDefines(const RE::BSShader& shader, uint32_t descriptor, std::span<D3D_SHADER_MACRO> defines)
		{
			switch (shader.shaderType.get()) {
			case RE::BSShader::Type::Grass:
				GetGrassShaderDefines(descriptor, defines);
				break;
			case RE::BSShader::Type::Sky:
				GetSkyShaderDefines(descriptor, defines);
				break;
			case RE::BSShader::Type::Water:
				GetWaterShaderDefines(descriptor, defines);
				break;
			case RE::BSShader::Type::BloodSplatter:
				GetBloodSplaterShaderDefines(descriptor, defines);
				break;
			case RE::BSShader::Type::ImageSpace:
				GetImagespaceShaderDefines(shader, defines);
				break;
			case RE::BSShader::Type::Lighting:
				GetLightingShaderDefines(descriptor, defines);
				break;
			case RE::BSShader::Type::DistantTree:
				GetDistantTreeShaderDefines(descriptor, defines);
				break;
			case RE::BSShader::Type::Particle:
				GetParticleShaderDefines(descriptor, defines);
				break;
			case RE::BSShader::Type::Effect:
				GetEffectShaderDefines(descriptor, defines);
				break;
			case RE::BSShader::Type::Utility:
				GetUtilityShaderDefines(descriptor, defines);
				break;
			case RE::BSShader::Type::None:
			case RE::BSShader::Type::Total:
				break;
			}
		}

		static std::array<std::array<std::unordered_map<std::string, int32_t>,
							  static_cast<size_t>(ShaderClass::Total)>,
			static_cast<size_t>(RE::BSShader::Type::Total)>
		GetVariableIndices()
		{
			std::array<std::array<std::unordered_map<std::string, int32_t>,
						   static_cast<size_t>(ShaderClass::Total)>,
				static_cast<size_t>(RE::BSShader::Type::Total)>
				result;

			auto& lightingVS =
				result[static_cast<size_t>(RE::BSShader::Type::Lighting)][static_cast<size_t>(ShaderClass::Vertex)];
			lightingVS = {
				{ "World", 0 },
				{ "PreviousWorld", 1 },
				{ "EyePosition", 2 },
				{ "LandBlendParams", 3 },
				{ "TreeParams", 4 },
				{ "WindTimers", 5 },
				{ "TextureProj", 6 },
				{ "IndexScale", 7 },
				{ "WorldMapOverlayParameters", 8 },
				{ "LeftEyeCenter", 9 },
				{ "RightEyeCenter", 10 },
				{ "TexcoordOffset", 11 },
				{ "HighDetailRange", 12 },
				{ "FogParam", 13 },
				{ "FogNearColor", 14 },
				{ "FogFarColor", 15 },
				{ "Bones", 16 },
			};

			const auto& lightingPSConstants = ShaderConstants::LightingPS::Get();

			auto& lightingPS = result[static_cast<size_t>(RE::BSShader::Type::Lighting)]
									 [static_cast<size_t>(ShaderClass::Pixel)];

			lightingPS = {
				{ "NumLightNumShadowLight", lightingPSConstants.NumLightNumShadowLight },
				{ "PointLightPosition", lightingPSConstants.PointLightPosition },
				{ "PointLightColor", lightingPSConstants.PointLightColor },
				{ "DirLightDirection", lightingPSConstants.DirLightDirection },
				{ "DirLightColor", lightingPSConstants.DirLightColor },
				{ "DirectionalAmbient", lightingPSConstants.DirectionalAmbient },
				{ "AmbientSpecularTintAndFresnelPower", lightingPSConstants.AmbientSpecularTintAndFresnelPower },
				{ "MaterialData", lightingPSConstants.MaterialData },
				{ "EmitColor", lightingPSConstants.EmitColor },
				{ "AlphaTestRef", lightingPSConstants.AlphaTestRef },
				{ "ShadowLightMaskSelect", lightingPSConstants.ShadowLightMaskSelect },
				{ "VPOSOffset", lightingPSConstants.VPOSOffset },
				{ "ProjectedUVParams", lightingPSConstants.ProjectedUVParams },
				{ "ProjectedUVParams2", lightingPSConstants.ProjectedUVParams2 },
				{ "ProjectedUVParams3", lightingPSConstants.ProjectedUVParams3 },
				{ "SplitDistance", lightingPSConstants.SplitDistance },
				{ "SSRParams", lightingPSConstants.SSRParams },
				{ "WorldMapOverlayParametersPS", lightingPSConstants.WorldMapOverlayParametersPS },
				{ "ShadowSampleParam", lightingPSConstants.ShadowSampleParam },      // VR only
				{ "EndSplitDistances", lightingPSConstants.EndSplitDistances },      // VR only
				{ "StartSplitDistances", lightingPSConstants.StartSplitDistances },  // VR only
				{ "DephBiasParam", lightingPSConstants.DephBiasParam },              // VR only
				{ "ShadowLightParam", lightingPSConstants.ShadowLightParam },        // VR only
				{ "ShadowMapProj", lightingPSConstants.ShadowMapProj },              // VR only
				{ "AmbientColor", lightingPSConstants.AmbientColor },
				{ "FogColor", lightingPSConstants.FogColor },
				{ "ColourOutputClamp", lightingPSConstants.ColourOutputClamp },
				{ "EnvmapData", lightingPSConstants.EnvmapData },
				{ "ParallaxOccData", lightingPSConstants.ParallaxOccData },
				{ "TintColor", lightingPSConstants.TintColor },
				{ "LODTexParams", lightingPSConstants.LODTexParams },
				{ "SpecularColor", lightingPSConstants.SpecularColor },
				{ "SparkleParams", lightingPSConstants.SparkleParams },
				{ "MultiLayerParallaxData", lightingPSConstants.MultiLayerParallaxData },
				{ "LightingEffectParams", lightingPSConstants.LightingEffectParams },
				{ "IBLParams", lightingPSConstants.IBLParams },
				{ "LandscapeTexture1to4IsSnow", lightingPSConstants.LandscapeTexture1to4IsSnow },
				{ "LandscapeTexture5to6IsSnow", lightingPSConstants.LandscapeTexture5to6IsSnow },
				{ "LandscapeTexture1to4IsSpecPower", lightingPSConstants.LandscapeTexture1to4IsSpecPower },
				{ "LandscapeTexture5to6IsSpecPower", lightingPSConstants.LandscapeTexture5to6IsSpecPower },
				{ "SnowRimLightParameters", lightingPSConstants.SnowRimLightParameters },
				{ "CharacterLightParams", lightingPSConstants.CharacterLightParams },
				{ "InvWorldMat", lightingPSConstants.InvWorldMat },            // VR only
				{ "PreviousWorldMat", lightingPSConstants.PreviousWorldMat },  // VR only

				{ "PBRFlags", lightingPSConstants.PBRFlags },
				{ "PBRParams1", lightingPSConstants.PBRParams1 },
				{ "LandscapeTexture2PBRParams", lightingPSConstants.LandscapeTexture2PBRParams },
				{ "LandscapeTexture3PBRParams", lightingPSConstants.LandscapeTexture3PBRParams },
				{ "LandscapeTexture4PBRParams", lightingPSConstants.LandscapeTexture4PBRParams },
				{ "LandscapeTexture5PBRParams", lightingPSConstants.LandscapeTexture5PBRParams },
				{ "LandscapeTexture6PBRParams", lightingPSConstants.LandscapeTexture6PBRParams },
				{ "PBRParams2", lightingPSConstants.PBRParams2 },
				{ "LandscapeTexture1GlintParameters", lightingPSConstants.LandscapeTexture1GlintParameters },
				{ "LandscapeTexture2GlintParameters", lightingPSConstants.LandscapeTexture2GlintParameters },
				{ "LandscapeTexture3GlintParameters", lightingPSConstants.LandscapeTexture3GlintParameters },
				{ "LandscapeTexture4GlintParameters", lightingPSConstants.LandscapeTexture4GlintParameters },
				{ "LandscapeTexture5GlintParameters", lightingPSConstants.LandscapeTexture5GlintParameters },
				{ "LandscapeTexture6GlintParameters", lightingPSConstants.LandscapeTexture6GlintParameters },
				{ "MaterialObjectRGBScale", lightingPSConstants.MaterialObjectRGBScale },
			};

			auto& bloodSplatterVS = result[static_cast<size_t>(RE::BSShader::Type::BloodSplatter)]
										  [static_cast<size_t>(ShaderClass::Vertex)];
			bloodSplatterVS = {
				{ "WorldViewProj", 0 },
				{ "LightLoc", 1 },
				{ "Ctrl", 2 },
			};

			auto& bloodSplatterPS = result[static_cast<size_t>(RE::BSShader::Type::BloodSplatter)]
										  [static_cast<size_t>(ShaderClass::Pixel)];
			bloodSplatterPS = {
				{ "Alpha", 0 },
			};

			auto& distantTreeVS = result[static_cast<size_t>(RE::BSShader::Type::DistantTree)]
										[static_cast<size_t>(ShaderClass::Vertex)];

			distantTreeVS = {
				{ "InstanceData", 0 },
				{ "WorldViewProj", 1 },
				{ "World", 2 },
				{ "PreviousWorld", 3 },
				{ "FogParam", 4 },
				{ "FogNearColor", 5 },
				{ "FogFarColor", 6 },
				{ "DiffuseDir", 7 },
				{ "IndexScale", 8 },
			};

			auto& distantTreePS = result[static_cast<size_t>(RE::BSShader::Type::DistantTree)]
										[static_cast<size_t>(ShaderClass::Pixel)];
			distantTreePS = {
				{ "DiffuseColor", 0 },
				{ "AmbientColor", 1 },
			};

			auto& skyVS = result[static_cast<size_t>(RE::BSShader::Type::Sky)]
								[static_cast<size_t>(ShaderClass::Vertex)];
			skyVS = {
				{ "WorldViewProj", 0 },
				{ "World", 1 },
				{ "PreviousWorld", 2 },
				{ "BlendColor", 3 },
				{ "EyePosition", 4 },
				{ "TexCoordOff", 5 },
				{ "VParams", 6 },
			};

			auto& skyPS = result[static_cast<size_t>(RE::BSShader::Type::Sky)]
								[static_cast<size_t>(ShaderClass::Pixel)];
			skyPS = {
				{ "PParams", 0 },
			};

			auto& grassVS = result[static_cast<size_t>(RE::BSShader::Type::Grass)]
								  [static_cast<size_t>(ShaderClass::Vertex)];
			grassVS = {
				{ "WorldViewProj", 0 },
				{ "WorldView", 1 },
				{ "World", 2 },
				{ "PreviousWorld", 3 },
				{ "FogNearColor", 4 },
				{ "WindVector", 5 },
				{ "WindTimer", 6 },
				{ "DirLightDirection", 7 },
				{ "PreviousWindTimer", 8 },
				{ "DirLightColor", 9 },
				{ "AlphaParam1", 10 },
				{ "AmbientColor", 11 },
				{ "AlphaParam2", 12 },
				{ "ScaleMask", 13 },
			};

			const auto& grassPSConstants = ShaderConstants::GrassPS::Get();

			auto& grassPS = result[static_cast<size_t>(RE::BSShader::Type::Grass)]
								  [static_cast<size_t>(ShaderClass::Pixel)];
			grassPS = {
				{ "WorldViewProj", grassPSConstants.WorldViewProj },
				{ "WorldView", grassPSConstants.WorldView },
				{ "World", grassPSConstants.World },
				{ "PreviousWorld", grassPSConstants.PreviousWorld },
				{ "FogNearColor", grassPSConstants.FogNearColor },
				{ "WindVector", grassPSConstants.WindVector },
				{ "WindTimer", grassPSConstants.WindTimer },
				{ "DirLightDirection", grassPSConstants.DirLightDirection },
				{ "PreviousWindTimer", grassPSConstants.PreviousWindTimer },
				{ "DirLightColor", grassPSConstants.DirLightColor },
				{ "AlphaParam1", grassPSConstants.AlphaParam1 },
				{ "AmbientColor", grassPSConstants.AmbientColor },
				{ "AlphaParam2", grassPSConstants.AlphaParam2 },
				{ "ScaleMask", grassPSConstants.ScaleMask },
				{ "PBRFlags", grassPSConstants.PBRFlags },
				{ "PBRParams1", grassPSConstants.PBRParams1 },
				{ "PBRParams2", grassPSConstants.PBRParams2 },
				{ "PBRParams3", grassPSConstants.PBRParams3 },
				{ "PBRParams4", grassPSConstants.PBRParams4 },
				{ "PBRParams5", grassPSConstants.PBRParams5 },
			};

			auto& particleVS = result[static_cast<size_t>(RE::BSShader::Type::Particle)]
									 [static_cast<size_t>(ShaderClass::Vertex)];
			particleVS = {
				{ "WorldViewProj", 0 },
				{ "PrevWorldViewProj", 1 },
				{ "PrecipitationOcclusionWorldViewProj", 2 },
				{ "fVars0", 3 },
				{ "fVars1", 4 },
				{ "fVars2", 5 },
				{ "fVars3", 6 },
				{ "fVars4", 7 },
				{ "Color1", 8 },
				{ "Color2", 9 },
				{ "Color3", 10 },
				{ "Velocity", 11 },
				{ "Acceleration", 12 },
				{ "ScaleAdjust", 13 },
				{ "Wind", 14 },
			};

			auto& particlePS = result[static_cast<size_t>(RE::BSShader::Type::Particle)]
									 [static_cast<size_t>(ShaderClass::Pixel)];
			particlePS = {
				{ "ColorScale", 0 },
				{ "TextureSize", 1 },
			};

			auto& effectVS = result[static_cast<size_t>(RE::BSShader::Type::Effect)]
								   [static_cast<size_t>(ShaderClass::Vertex)];
			effectVS = {
				{ "World", 0 },
				{ "PreviousWorld", 1 },
				{ "Bones", 2 },
				{ "EyePosition", 3 },
				{ "FogParam", 4 },
				{ "FogNearColor", 5 },
				{ "FogFarColor", 6 },
				{ "FalloffData", 7 },
				{ "SoftMateralVSParams", 8 },
				{ "TexcoordOffset", 9 },
				{ "TexcoordOffsetMembrane", 10 },
				{ "SubTexOffset", 11 },
				{ "PosAdjust", 12 },
				{ "MatProj", 13 },
			};

			const auto& effectPSConstants = ShaderConstants::EffectPS::Get();

			auto& effectPS = result[static_cast<size_t>(RE::BSShader::Type::Effect)]
								   [static_cast<size_t>(ShaderClass::Pixel)];
			effectPS = {
				{ "PropertyColor", effectPSConstants.PropertyColor },
				{ "AlphaTestRef", effectPSConstants.AlphaTestRef },
				{ "MembraneRimColor", effectPSConstants.MembraneRimColor },
				{ "MembraneVars", effectPSConstants.MembraneVars },
				{ "PLightPositionX", effectPSConstants.PLightPositionX },
				{ "PLightPositionY", effectPSConstants.PLightPositionY },
				{ "PLightPositionZ", effectPSConstants.PLightPositionZ },
				{ "PLightingRadiusInverseSquared", effectPSConstants.PLightingRadiusInverseSquared },
				{ "PLightColorR", effectPSConstants.PLightColorR },
				{ "PLightColorG", effectPSConstants.PLightColorG },
				{ "PLightColorB", effectPSConstants.PLightColorB },
				{ "DLightColor", effectPSConstants.DLightColor },
				{ "VPOSOffset", effectPSConstants.VPOSOffset },
				{ "CameraDataEffect", effectPSConstants.CameraData },
				{ "FilteringParam", effectPSConstants.FilteringParam },
				{ "BaseColor", effectPSConstants.BaseColor },
				{ "BaseColorScale", effectPSConstants.BaseColorScale },
				{ "LightingInfluence", effectPSConstants.LightingInfluence },

				{ "ExtendedFlags", effectPSConstants.ExtendedFlags },
			};

			auto& waterVS = result[static_cast<size_t>(RE::BSShader::Type::Water)]
								  [static_cast<size_t>(ShaderClass::Vertex)];
			waterVS = {
				{ "WorldViewProj", 0 },
				{ "World", 1 },
				{ "PreviousWorld", 2 },
				{ "QPosAdjust", 3 },
				{ "ObjectUV", 4 },
				{ "NormalsScroll0", 5 },
				{ "NormalsScroll1", 6 },
				{ "NormalsScale", 7 },
				{ "VSFogParam", 8 },
				{ "VSFogNearColor", 9 },
				{ "VSFogFarColor", 10 },
				{ "CellTexCoordOffset", 11 },
			};

			if (!globals::game::isVR) {
				waterVS.insert(
					{
						{ "SubTexOffset", 12 },
						{ "PosAdjust", 13 },
						{ "MatProj", 14 },
					});
			}

			auto& waterPS = result[static_cast<size_t>(RE::BSShader::Type::Water)]
								  [static_cast<size_t>(ShaderClass::Pixel)];
			waterPS = {
				{ "TextureProj", 0 },
				{ "ShallowColor", 1 },
				{ "DeepColor", 2 },
				{ "ReflectionColor", 3 },
				{ "FresnelRI", 4 },
				{ "BlendRadius", 5 },
				{ "PosAdjust", 6 },
				{ "ReflectPlane", 7 },
				{ "CameraDataWater", 8 },
				{ "ProjData", 9 },
				{ "VarAmounts", 10 },
				{ "FogParam", 11 },
				{ "FogNearColor", 12 },
				{ "FogFarColor", 13 },
				{ "SunDir", 14 },
				{ "SunColor", 15 },
				{ "NumLights", 16 },
				{ "LightPos", 17 },
				{ "LightColor", 18 },
				{ "WaterParams", 19 },
				{ "DepthControl", 20 },
				{ "SSRParams", 21 },
				{ "SSRParams2", 22 },
				{ "NormalsAmplitude", 23 },
				{ "VPOSOffset", 24 },
			};

			auto& utilityVS = result[static_cast<size_t>(RE::BSShader::Type::Utility)]
									[static_cast<size_t>(ShaderClass::Vertex)];
			utilityVS = {
				{ "World", 0 },
				{ "TexcoordOffset", 1 },
				{ "EyePos", 2 },
				{ "HighDetailRange", 3 },
				{ "ParabolaParam", 4 },
				{ "ShadowFadeParam", 5 },
				{ "TreeParams", 6 },
				{ "WaterParams", 7 },
				{ "Bones", 8 },
			};

			auto& utilityPS = result[static_cast<size_t>(RE::BSShader::Type::Utility)]
									[static_cast<size_t>(ShaderClass::Pixel)];
			utilityPS = {
				{ "AlphaTestRef", 0 },
				{ "RefractionPower", 1 },
				{ "DebugColor", 2 },
				{ "BaseColor", 3 },
				{ "PropertyColor", 4 },
				{ "FocusShadowMapProj", 5 },
				{ "ShadowMapProj", 6 },
				{ "ShadowSampleParam", 7 },
				{ "ShadowLightParam", 8 },
			};

			if (!globals::game::isVR) {
				utilityPS.insert(
					{
						{ "ShadowFadeParam", 9 },
						{ "VPOSOffset", 10 },
						{ "EndSplitDistances", 11 },
						{ "StartSplitDistances", 12 },
						{ "FocusShadowFadeParam", 13 },
					});
			} else {
				utilityPS.insert(
					{
						{ "StereoClipRects", 9 },  // VR only
						{ "ShadowFadeParam", 10 },
						{ "VPOSOffset", 11 },
						{ "EndSplitDistances", 12 },
						{ "StartSplitDistances", 13 },
						{ "FocusShadowFadeParam", 14 },
					});
			}

			return result;
		}

		static int32_t GetVariableIndex(ShaderClass shaderClass, const RE::BSShader& shader, const char* name)
		{
			if (shader.shaderType == RE::BSShader::Type::ImageSpace) {
				const auto& imagespaceShader = static_cast<const RE::BSImagespaceShader&>(shader);

				if (shaderClass == ShaderClass::Vertex) {
					for (size_t nameIndex = 0; nameIndex < imagespaceShader.vsConstantNames.size();
						++nameIndex) {
						if (std::string_view(imagespaceShader.vsConstantNames[static_cast<uint32_t>(nameIndex)].c_str()) ==
							name) {
							return static_cast<int32_t>(nameIndex);
						}
					}
				} else if (shaderClass == ShaderClass::Pixel || shaderClass == ShaderClass::Compute) {
					for (size_t nameIndex = 0; nameIndex < imagespaceShader.psConstantNames.size(); ++nameIndex) {
						if (std::string_view(imagespaceShader.psConstantNames[static_cast<uint32_t>(nameIndex)].c_str()) == name) {
							return static_cast<int32_t>(nameIndex);
						}
					}
				}
			} else {
				static auto variableNames = GetVariableIndices();

				const auto& names = variableNames[static_cast<size_t>(shader.shaderType.get())]
												 [static_cast<size_t>(shaderClass)];
				auto it = names.find(name);
				if (it != names.cend()) {
					return it->second;
				}
			}
			return -1;
		}

		static std::string MergeDefinesString(std::array<D3D_SHADER_MACRO, kMaxShaderDefines>& defines, bool a_sort = false)
		{
			std::string result;
			// a.Name/b.Name are char*, so comparing them directly sorts by
			// address, not content -- non-deterministic across runs. Null
			// names (unused slots) always sort last.
			if (a_sort)
				std::sort(std::begin(defines), std::end(defines), [](const D3D_SHADER_MACRO& a, const D3D_SHADER_MACRO& b) {
					if (a.Name == nullptr || b.Name == nullptr)
						return a.Name != nullptr;
					return std::strcmp(a.Name, b.Name) < 0;
				});
			for (const auto& def : defines) {
				if (def.Name != nullptr) {
					result += def.Name;
					if (def.Definition != nullptr && !std::string_view(def.Definition).empty()) {
						result += "=";
						result += def.Definition;
					}
					result += ' ';
				} else {
					break;
				}
			}
			return result;
		}

		static void AddAttribute(uint64_t& desc, RE::BSGraphics::Vertex::Attribute attribute)
		{
			desc |= ((1ull << (44 + attribute)) | (1ull << (54 + attribute)) |
					 (0b1111ull << (4 * attribute + 4)));
		}

		template <size_t MaxOffsetsSize>
		static void ReflectConstantBuffers(ID3D11ShaderReflection& reflector,
			std::array<size_t, 3>& bufferSizes,
			std::array<uint8_t, MaxOffsetsSize>& constantOffsets,
			uint64_t& vertexDesc,
			ShaderClass shaderClass, uint32_t descriptor, const RE::BSShader& shader)
		{
			D3D11_SHADER_DESC desc;
			if (FAILED(reflector.GetDesc(&desc))) {
				logger::error("Failed to get shader descriptor for {} shader {}::{:X}",
					magic_enum::enum_name(shaderClass), magic_enum::enum_name(shader.shaderType.get()),
					descriptor);
				return;
			}

			if (shaderClass == ShaderClass::Vertex) {
				vertexDesc = 0b1111;
				bool hasTexcoord2 = false;
				bool hasTexcoord3 = false;
				for (uint32_t inputIndex = 0; inputIndex < desc.InputParameters; ++inputIndex) {
					D3D11_SIGNATURE_PARAMETER_DESC inputDesc;
					if (FAILED(reflector.GetInputParameterDesc(inputIndex, &inputDesc))) {
						logger::error(
							"Failed to get input parameter {} descriptor for {} shader {}::{:X}",
							inputIndex, magic_enum::enum_name(shaderClass),
							magic_enum::enum_name(shader.shaderType.get()),
							descriptor);
					} else {
						std::string_view semanticName = inputDesc.SemanticName;
						if (semanticName == "POSITION" && inputDesc.SemanticIndex == 0) {
							AddAttribute(vertexDesc, RE::BSGraphics::Vertex::VA_POSITION);
						} else if (semanticName == "TEXCOORD" &&
								   inputDesc.SemanticIndex == 0) {
							AddAttribute(vertexDesc, RE::BSGraphics::Vertex::VA_TEXCOORD0);
						} else if (semanticName == "TEXCOORD" && inputDesc.SemanticIndex == 1) {
							AddAttribute(vertexDesc, RE::BSGraphics::Vertex::VA_TEXCOORD1);
						} else if (semanticName == "NORMAL" &&
								   inputDesc.SemanticIndex == 0) {
							AddAttribute(vertexDesc, RE::BSGraphics::Vertex::VA_NORMAL);
						} else if (semanticName == "BINORMAL" && inputDesc.SemanticIndex == 0) {
							AddAttribute(vertexDesc, RE::BSGraphics::Vertex::VA_BINORMAL);
						} else if (semanticName == "COLOR" &&
								   inputDesc.SemanticIndex == 0) {
							AddAttribute(vertexDesc, RE::BSGraphics::Vertex::VA_COLOR);
						} else if (semanticName == "BLENDWEIGHT" && inputDesc.SemanticIndex == 0) {
							AddAttribute(vertexDesc, RE::BSGraphics::Vertex::VA_SKINNING);
						} else if (semanticName == "TEXCOORD" && inputDesc.SemanticIndex >= 4 &&
								   inputDesc.SemanticIndex <= 7) {
							AddAttribute(vertexDesc, RE::BSGraphics::Vertex::VA_INSTANCEDATA);
						} else if (semanticName == "TEXCOORD" &&
								   inputDesc.SemanticIndex == 2) {
							hasTexcoord2 = true;
						} else if (semanticName == "TEXCOORD" && inputDesc.SemanticIndex == 3) {
							hasTexcoord3 = true;
						}
					}
				}
				if (hasTexcoord2) {
					if (hasTexcoord3) {
						AddAttribute(vertexDesc, RE::BSGraphics::Vertex::VA_LANDDATA);
					} else {
						AddAttribute(vertexDesc, RE::BSGraphics::Vertex::VA_EYEDATA);
					}
				}
			}

			if (desc.ConstantBuffers <= 0) {
				return;
			}

			auto mapBufferConsts =
				[&](const char* bufferName, size_t& bufferSize) {
					auto bufferReflector = reflector.GetConstantBufferByName(bufferName);
					if (bufferReflector == nullptr) {
						logger::trace("Buffer {} not found for {} shader {}::{:X}",
							bufferName, magic_enum::enum_name(shaderClass),
							magic_enum::enum_name(shader.shaderType.get()),
							descriptor);
						return;
					}

					D3D11_SHADER_BUFFER_DESC bufferDesc;
					if (FAILED(bufferReflector->GetDesc(&bufferDesc))) {
						logger::trace("Failed to get buffer {} descriptor for {} shader {}::{:X}",
							bufferName, magic_enum::enum_name(shaderClass),
							magic_enum::enum_name(shader.shaderType.get()),
							descriptor);
						return;
					}

					for (uint32_t i = 0; i < bufferDesc.Variables; i++) {
						ID3D11ShaderReflectionVariable* var = bufferReflector->GetVariableByIndex(i);

						D3D11_SHADER_VARIABLE_DESC varDesc;
						if (FAILED(var->GetDesc(&varDesc))) {
							logger::trace("Failed to get variable descriptor for {} shader {}::{:X}",
								magic_enum::enum_name(shaderClass), magic_enum::enum_name(shader.shaderType.get()),
								descriptor);
							continue;
						}

						const auto variableIndex =
							GetVariableIndex(shaderClass, shader, varDesc.Name);
						const bool variableFound = variableIndex != -1;
						if (variableFound) {
							constantOffsets[variableIndex] = (uint8_t)(varDesc.StartOffset / 4);
						} else {
							logger::trace("Unknown variable name {} in {} shader {}::{:X}",
								varDesc.Name, magic_enum::enum_name(shaderClass),
								magic_enum::enum_name(shader.shaderType.get()),
								descriptor);
						}

						if (shader.shaderType == RE::BSShader::Type::ImageSpace) {
							D3D11_SHADER_TYPE_DESC varTypeDesc;
							var->GetType()->GetDesc(&varTypeDesc);
							if (varTypeDesc.Elements > 0) {
								if (!variableFound) {
									const std::string arrayName =
										std::format("{}[{}]", varDesc.Name, varTypeDesc.Elements);
									const auto variableArrayIndex =
										GetVariableIndex(shaderClass, shader, arrayName.c_str());
									if (variableArrayIndex != -1) {
										constantOffsets[variableArrayIndex] = static_cast<uint8_t>(varDesc.StartOffset / 4);
									} else {
										logger::debug("Unknown variable name {} in {} shader {}::{:X}",
											arrayName, magic_enum::enum_name(shaderClass),
											magic_enum::enum_name(shader.shaderType.get()), descriptor);
									}
								} else {
									const auto elementSize = varDesc.Size / varTypeDesc.Elements;
									for (uint32_t arrayIndex = 1; arrayIndex < varTypeDesc.Elements;
										++arrayIndex) {
										const std::string varName =
											std::format("{}[{}]", varDesc.Name, arrayIndex);
										const auto variableArrayElementIndex =
											GetVariableIndex(shaderClass, shader, varName.c_str());
										if (variableArrayElementIndex != -1) {
											constantOffsets[variableArrayElementIndex] =
												static_cast<uint8_t>((varDesc.StartOffset + elementSize * arrayIndex) / 4);
										} else {
											logger::debug(
												"Unknown variable name {} in {} shader {}::{:X}", varName,
												magic_enum::enum_name(shaderClass),
												magic_enum::enum_name(shader.shaderType.get()),
												descriptor);
										}
									}
								}
							}
						}
					}

					bufferSize = ((bufferDesc.Size + 15) & ~15) / 16;
				};

			mapBufferConsts("PerTechnique", bufferSizes[0]);
			mapBufferConsts("PerMaterial", bufferSizes[1]);
			mapBufferConsts("PerGeometry", bufferSizes[2]);
		}

		/** @brief Whether a compiled blob carries debug info, so a cached blob from the other compile mode is recompiled. */
		static bool HasDebugInfo(ID3DBlob* a_blob)
		{
			winrt::com_ptr<ID3DBlob> pdb;
			return SUCCEEDED(D3DGetBlobPart(a_blob->GetBufferPointer(), a_blob->GetBufferSize(), D3D_BLOB_PDB, 0, pdb.put()));
		}

		struct PixelVariant
		{
			Feature* feature;
			std::vector<std::string_view> defines;
		};

		static const auto& PixelVariants()
		{
			static const auto variants = [] {
				std::vector<PixelVariant> result;
				for (auto* feature : Feature::GetFeatureList()) {
					if (!feature->loaded)
						continue;
					auto names = feature->GetPixelOnlyShaderDefines();
					if (!names.empty())
						result.push_back({ feature, std::move(names) });
				}
				return result;
			}();
			return variants;
		}

		static void RestrictShaderDefines(ShaderClass shaderClass, std::span<D3D_SHADER_MACRO> defines)
		{
			if (shaderClass == ShaderClass::Pixel)
				return;
			for (const auto& variant : PixelVariants()) {
				if (!variant.feature->loaded)
					continue;
				for (const auto name : variant.defines) {
					const auto end = std::remove_if(defines.begin(), defines.end(), [name](const auto& macro) {
						return macro.Name && std::string_view(macro.Name) == name;
					});
					std::fill(end, defines.end(), D3D_SHADER_MACRO{});
				}
			}
		}

		std::wstring GetDiskPath(const RE::BSShader& shader, uint32_t descriptor, ShaderClass shaderClass)
		{
			const std::string_view name = shader.fxpFilename;
			// Both grass depth techniques share bytecode and must use the same disk entry.
			if (name == "RunGrass" &&
				(descriptor & 0b1111) == static_cast<uint32_t>(ShaderCache::GrassShaderTechniques::RenderDepthStencil)) {
				descriptor = (descriptor & ~0b1111u) | static_cast<uint32_t>(ShaderCache::GrassShaderTechniques::RenderDepth);
			}

			const auto suffixNarrow = Util::GetShaderDefinesSuffix(globals::state->GetDefinesString());
			std::wstring suffix(suffixNarrow.begin(), suffixNarrow.end());
			if (shaderClass == ShaderClass::Pixel) {
				for (const auto& variant : PixelVariants()) {
					if (!variant.feature->loaded)
						continue;
					const auto featureSuffix = variant.feature->GetPixelShaderCacheSuffix(shader.shaderType.get());
					if (!featureSuffix.empty())
						suffix += std::wstring(featureSuffix.begin(), featureSuffix.end());
				}
			}

			const std::wstring wname(name.begin(), name.end());
			switch (shaderClass) {
			case ShaderClass::Pixel:
				return std::format(L"Data/ShaderCache/{}/{:X}{}.pso", wname, descriptor, suffix);
			case ShaderClass::Vertex:
				return std::format(L"Data/ShaderCache/{}/{:X}{}.vso", wname, descriptor, suffix);
			case ShaderClass::Compute:
				return std::format(L"Data/ShaderCache/{}/{:X}{}.cso", wname, descriptor, suffix);
			case ShaderClass::Total:
				break;
			}
			return {};
		}

		/** @brief The shader map key for `defines`, the feature defines GetShaderDefines wrote. */
		static std::string MakeShaderKey(ShaderClass shaderClass, const RE::BSShader& shader, std::array<D3D_SHADER_MACRO, kMaxShaderDefines>& defines)
		{
			return fmt::format("{}:{}:{}", shader.fxpFilename, magic_enum::enum_name(shaderClass), MergeDefinesString(defines, true));
		}

		static std::string GetShaderString(ShaderClass shaderClass, const RE::BSShader& shader, uint32_t descriptor, bool hashkey, const FeatureDefines* exclude)
		{
			auto sourceShaderFile = shader.fxpFilename;
			std::array<D3D_SHADER_MACRO, kMaxShaderDefines> defines{};
			SIE::SShaderCache::GetShaderDefines(shader, descriptor, std::span{ defines });
			RestrictShaderDefines(shaderClass, defines);
			if (exclude) {
				for (auto& define : defines)
					if (define.Name && exclude->contains(define.Name))
						define = {};
			}
			std::string result;
			if (hashkey)  // generate hashkey so don't include descriptor
				result = MakeShaderKey(shaderClass, shader, defines);
			else
				result = fmt::format("{}:{}:{:X}:{}", sourceShaderFile, magic_enum::enum_name(shaderClass), descriptor, SIE::SShaderCache::MergeDefinesString(defines, true));
			return result;
		}

		std::string GetTypeFromShaderString(const std::string& a_key)
		{
			std::string type = "";
			std::string::size_type pos = a_key.find(':');
			if (pos != std::string::npos)
				type = a_key.substr(0, pos);
			if (type.starts_with("IS") || type == "ReflectionsRayTracing" || type == "LensFlareVisibility")
				type = "ImageSpace";  // fix type for image space shaders
			return type;
		}

		/// What preprocessing a task and joining an identical compile produced.
		struct SharedCompile
		{
			winrt::com_ptr<ID3DBlob> blob;                           ///< An existing blob for identical code.
			SharedCompileSource origin = SharedCompileSource::None;  ///< Where blob came from.
			std::optional<Util::CompileDedupe::Ticket> ticket;       ///< Set when this task must compile.
			std::optional<Util::ContentHash::Hash128> key;           ///< Content key of the preprocessed code.
			std::string source;                                      ///< The preprocessed code the key was built from; empty if preprocessing failed.
			bool compileFailed = false;                              ///< An identical compile already failed; skip compiling.
			std::shared_ptr<Util::CompileDedupe::Entry> inFlight;    ///< An identical compile is running; only without a_wait.
		};

		static std::string PreprocessSource(const std::string& source, const std::string& path, const D3D_SHADER_MACRO* defines, ID3DInclude& includes)
		{
			winrt::com_ptr<ID3DBlob> preprocessed;
			winrt::com_ptr<ID3DBlob> errors;
			if (FAILED(D3DPreprocess(source.data(), source.size(), path.c_str(), defines, &includes, preprocessed.put(), errors.put())) || !preprocessed)
				return {};
			std::string text(static_cast<const char*>(preprocessed->GetBufferPointer()), preprocessed->GetBufferSize());
			if (!text.empty() && text.back() == '\0')
				text.pop_back();
			return text;
		}

		static SharedCompile AcquireSharedCompile(ShaderClass a_class, const std::wstring& a_path, const std::string& a_pathString,
			const D3D_SHADER_MACRO* a_defines, uint32_t a_flags, TrackingIncludeHandler& a_includes, const std::wstring* a_reusableFrom,
			const D3D_SHADER_MACRO* previousDefines, bool a_wait)
		{
			SharedCompile result;
			std::ifstream sourceFile(a_path, std::ios::binary);
			const std::string source((std::istreambuf_iterator<char>(sourceFile)), std::istreambuf_iterator<char>());
			if (source.empty())
				return result;
			result.source = PreprocessSource(source, a_pathString, a_defines, a_includes);
			if (result.source.empty())
				return result;
			// Debug compiles keep #line in the key: stripping it would share debug info with another variant's source lines.
			const auto keyText = (a_flags & D3DCOMPILE_DEBUG) ? result.source : Util::CompileDedupe::StripLineDirectives(result.source);
			if (previousDefines && a_reusableFrom) {
				TrackingIncludeHandler previousIncludes(a_path);
				const auto previous = PreprocessSource(source, a_pathString, previousDefines, previousIncludes);
				if (!previous.empty() && Util::CompileDedupe::StripLineDirectives(previous) == keyText) {
					auto blob = ReadRecordedBlob(*a_reusableFrom, GetManifestKey(*a_reusableFrom), GetShaderCacheManifest());
					if (blob && !HasDebugInfo(blob.get())) {
						result.blob = std::move(blob);
						result.origin = SharedCompileSource::ActiveCache;
						return result;
					}
				}
			}
			result.key = Util::CompileDedupe::MakeKey({ keyText, "main", GetShaderProfile(a_class), a_flags, GetCompilerIdentity() });
			auto acquired = TaskSteps::Timed(TaskSteps::Step::SharedWait, [&] { return a_wait ? GetCompileDedupe().Acquire(*result.key) : GetCompileDedupe().TryAcquire(*result.key); });
			result.compileFailed = acquired.compileFailed;
			result.inFlight = std::move(acquired.inFlight);
			if (result.compileFailed || result.inFlight)
				return result;
			if (!acquired.blob) {
				if (a_reusableFrom) {
					if (auto reused = FindReusableBlob(*result.key, *a_reusableFrom, result.origin)) {
						acquired.ticket->Publish(reused->GetBufferPointer(), reused->GetBufferSize());
						result.blob = std::move(reused);
						return result;
					}
				}
				if (const auto* store = GetContentStore()) {
					if (auto stored = ReadStoredBlob(*store, *result.key)) {
						acquired.ticket->Publish(stored->GetBufferPointer(), stored->GetBufferSize());
						result.blob = std::move(stored);
						result.origin = SharedCompileSource::ContentStore;
						return result;
					}
				}
				result.ticket.emplace(std::move(*acquired.ticket));
				return result;
			}
			if (SUCCEEDED(D3DCreateBlob(acquired.blob->size(), result.blob.put()))) {
				std::memcpy(result.blob->GetBufferPointer(), acquired.blob->data(), acquired.blob->size());
				result.origin = SharedCompileSource::Dedupe;
			}
			return result;
		}

		/**
		 * @brief Compiles or retrieves a cached shader.
		 *
		 * Checks the in-memory shader cache, then the disk cache (if enabled and valid),
		 * and compiles from HLSL source if necessary. Records include dependencies for
		 * hot-reload invalidation.
		 *
		 * @param useDiskCache Whether to use disk cache for reading and writing compiled shaders.
		 * @param dependencyTracker Optional tracker for include dependency registration;
		 *                          enables cache invalidation when dependencies change.
		 * @param a_taskGeneration The enqueuing task's captured CompilationSet generation, for
		 *                         an async caller; std::nullopt for a synchronous caller.
		 *                         Forwarded to ClaimCompilation and AddCompletedShader so a
		 *                         result invalidated by an intervening Clear() is discarded
		 *                         instead of published.
		 *
		 * @param a_inFlight Receives an identical compile that is already running, instead of waiting for it;
		 *                   the caller then parks its task and releases the claim. Needs a_taskGeneration.
		 *
		 * @return Compiled shader blob, or nullptr if compilation failed or source file not found.
		 */
		static winrt::com_ptr<ID3DBlob> CompileShader(ShaderClass shaderClass, const RE::BSShader& shader, uint32_t descriptor, bool useDiskCache, ShaderFileDependencyTracker* dependencyTracker, std::optional<uint64_t> a_taskGeneration = std::nullopt, std::string* a_key = nullptr, InFlightCompile* a_inFlight = nullptr)
		{
			if (!SShaderCache::ResolveImageSpaceDescriptor(shader, descriptor)) {
				return nullptr;
			}

			auto& cache = ShaderCache::Instance();
			// A caller without a queued task frees no dispatch slot, which is what rechecks parked tasks.
			const SKSE::stl::scope_exit wakeParked([&]() noexcept { if (!a_taskGeneration) cache.WakeParkedTasks(); });
			// One define snapshot for the key and the manifest digest: feature defines can change at runtime.
			std::array<D3D_SHADER_MACRO, kMaxShaderDefines> keyDefines{};
			GetShaderDefines(shader, descriptor, std::span{ keyDefines });
			RestrictShaderDefines(shaderClass, keyDefines);
			auto key = MakeShaderKey(shaderClass, shader, keyDefines);
			if (a_key)
				*a_key = key;

			// Atomically check the shaderMap and either:
			//  - return the blob if already Completed (cache hit),
			//  - return nullptr if a previous attempt Failed,
			//  - wait if another thread is compiling (Pending),
			//  - claim the slot with Pending if nobody started yet.
			auto [claimResult, cachedBlob] = cache.ClaimCompilation(key, shader.shaderType.get(), a_taskGeneration);
			if (claimResult == ShaderCache::ClaimResult::CacheHit) {
				cache.IncCacheHitTasks();
				return cachedBlob;
			}
			if (claimResult == ShaderCache::ClaimResult::Failed) {
				return nullptr;
			}

			const auto type = shader.shaderType.get();

			// Read once: Developer Mode can toggle mid-compile
			const bool debugCompile = ShaderCache::IsDebugCompile();

			// check diskcache
			std::optional<TaskSteps::ScopedStep> cacheLoadStep(std::in_place, TaskSteps::Step::CacheLoad);
			auto diskPath = GetDiskPath(shader, descriptor, shaderClass);
			const auto path = GetShaderPath(GetShaderSourceName(shader));
			winrt::com_ptr<ID3DBlob> shaderBlob;
			std::shared_ptr<const FeatureDefines> equivalentCandidate;
			std::optional<Util::ContentHash::Hash128> sourceDigest;
			const auto computeSourceDigest = [&]() {
				if (const auto digest = GetShaderContentDigestTimed(path, std::filesystem::path(path).parent_path(), cache))
					sourceDigest = Util::ContentHash::CombineHashes(*digest, GetGlobalDefinesDigest(shaderClass, type,
																				 globals::state->enablePartialPrecision.load(std::memory_order_relaxed),
																				 globals::state->enableAvoidFlowControl.load(std::memory_order_relaxed)));
				return sourceDigest.has_value();
			};

			// A failed filesystem probe is a cache miss, not a failed compilation task.
			std::error_code diskCacheProbeError;
			if (useDiskCache && std::filesystem::exists(diskPath, diskCacheProbeError)) {
				// Determine whether the disk-cached shader is still valid.
				bool diskCacheOutdated = false;

				// Manifest-first: a recorded digest is authoritative, falling back
				// to the mtime checks below only when no digest is on record yet.
				bool decidedByDigest = false;
				// Manifest lookup is a cheap map Get; gate the expensive digest walk
				// (file read + full include-closure hash) on it actually finding
				// something to compare against, not the other way around -- a blob
				// with no recorded entry yet (e.g. a cache from before this manifest
				// existed) would otherwise pay that cost every boot, forever.
				if (const auto recorded = GetShaderCacheManifest().Get(GetManifestKey(diskPath))) {
					if (std::filesystem::exists(path)) {
						if (computeSourceDigest()) {
							decidedByDigest = true;
							const auto combined = Util::ContentHash::CombineHashes(*sourceDigest, GetPerShaderDefinesDigest(key));
							diskCacheOutdated = *recorded != combined.ToHex();
							if (diskCacheOutdated) {
								if (auto added = g_addedFeatureDefines.load(); added && !debugCompile && !GetShaderCacheManifest().GetContentKey(GetManifestKey(diskPath))) {
									const auto oldKey = GetShaderString(shaderClass, shader, descriptor, true, added.get());
									if (*recorded == Util::ContentHash::CombineHashes(*sourceDigest, GetPerShaderDefinesDigest(oldKey)).ToHex())
										equivalentCandidate = std::move(added);
								}
								logger::debug("Disk-cached shader {} outdated: content digest changed", SIE::SShaderCache::GetShaderString(shaderClass, shader, descriptor, true));
								cache.IncDigestMissTasks();
							} else {
								cache.IncDigestHitTasks();
							}
						} else if (!PixelVariants().empty()) {
							decidedByDigest = true;
							diskCacheOutdated = true;
						}
					}
				}

				if (!decidedByDigest && cache.RequiresDigestForReuse()) {
					diskCacheOutdated = true;
				} else if (!decidedByDigest && cache.UseFileWatcher()) {
					// File watcher tracks runtime changes in memory: compare disk-cache mtime against tracked source mtime.
					// An unreadable timestamp means freshness can't be verified; treat it as a miss.
					std::error_code ec;
					const auto diskCacheFileTime = std::filesystem::last_write_time(diskPath, ec);
					if (ec) {
						diskCacheOutdated = true;
						logger::debug("Failed to read disk cache mtime for {}: {}", Util::WStringToString(diskPath), ec.message());
					} else {
						auto diskCacheTime = std::chrono::clock_cast<std::chrono::system_clock>(diskCacheFileTime);
						diskCacheOutdated = cache.ShaderModifiedSince(shader.fxpFilename, diskCacheTime);
						if (diskCacheOutdated)
							logger::debug("Diskcached shader {} older than {}", SIE::SShaderCache::GetShaderString(shaderClass, shader, descriptor, true), std::format("{:%Y%m%d%H%M}", diskCacheTime));
					}
				} else if (!decidedByDigest && cache.IsSkipUnchangedShaders()) {
					// Compare disk cache mtime against max mtime over the entire include tree to handle shared include changes.
					std::error_code ec;
					const auto diskCacheTime = std::chrono::clock_cast<std::chrono::system_clock>(std::filesystem::last_write_time(diskPath, ec));
					if (ec) {
						// An unreadable timestamp means source-vs-cache freshness can't be verified; treat as a miss.
						diskCacheOutdated = true;
						logger::debug("Failed to read disk cache mtime for {}: {}", Util::WStringToString(diskPath), ec.message());
					} else {
						(void)std::filesystem::last_write_time(path, ec);
						if (ec) {
							diskCacheOutdated = true;
							logger::debug("Failed to read source mtime for {}: {}", Util::WStringToString(path), ec.message());
						} else if (GetMaxShaderMTime(path, std::filesystem::path(path).parent_path(), *g_shaderIncludeParseCache.Snapshot()) > diskCacheTime) {
							diskCacheOutdated = true;
							logger::debug("Disk-cached shader {} outdated: source is newer than cache", SIE::SShaderCache::GetShaderString(shaderClass, shader, descriptor, true));
						}
					}
				}

				if (diskCacheOutdated) {
					// Fall through to recompile from source.
				} else if (auto intactBlob = ReadIntactBlob(diskPath); !intactBlob) {
					logger::error("Failed to load {} shader {}::{:X}", magic_enum::enum_name(shaderClass), magic_enum::enum_name(type), descriptor);
				} else if (!GetShaderCacheManifest().IsBytecodeAsRecorded(GetManifestKey(diskPath), intactBlob->GetBufferPointer(), intactBlob->GetBufferSize())) {
					logger::info("Recompiling shader {}: cached bytes differ from the manifest record", SIE::SShaderCache::GetShaderString(shaderClass, shader, descriptor, true));
				} else if (HasDebugInfo(intactBlob.get()) != debugCompile) {
					logger::debug("Recompiling shader {}: cached copy was compiled {} debug info", SIE::SShaderCache::GetShaderString(shaderClass, shader, descriptor, true), debugCompile ? "without" : "with");
				} else {
					shaderBlob = std::move(intactBlob);
					logger::debug("Loaded shader from {}", Util::WStringToString(diskPath));
					TouchStoredBlob(GetManifestKey(diskPath));
					if (!cache.AddCompletedShader(shaderClass, shader, descriptor, shaderBlob, /*fromDisk=*/true, a_taskGeneration, key)) {
						// Stale generation or a concurrent Clear(path) eviction: see AddCompletedShader.
						return nullptr;
					}
					return shaderBlob;
				}
			}

			if (useDiskCache) {
				const auto relative = GetManifestKey(diskPath);
				const auto& pack = GetPrecompiledCache();
				if (const auto recorded = pack.Digest(relative); recorded && (sourceDigest || computeSourceDigest())) {
					if (*recorded == Util::ContentHash::CombineHashes(*sourceDigest, GetPerShaderDefinesDigest(key)).ToHex()) {
						auto blob = pack.Read(relative);
						if (blob && HasDebugInfo(blob.get()) == debugCompile) {
							if (!cache.AddCompletedShader(shaderClass, shader, descriptor, blob, true, a_taskGeneration, key))
								return nullptr;
							cache.RecordPrecompiledHit();
							return blob;
						}
					} else {
						cache.IncDigestMissTasks();
					}
				}
			}

			cacheLoadStep.reset();

			// prepare preprocessor defines
			std::array<D3D_SHADER_MACRO, kMaxShaderDefines> defines{};
			auto lastIndex = 0;
			if (shaderClass == ShaderClass::Vertex) {
				defines[lastIndex++] = { "VSHADER", nullptr };
			} else if (shaderClass == ShaderClass::Pixel) {
				defines[lastIndex++] = { "PSHADER", nullptr };
			} else if (shaderClass == ShaderClass::Compute) {
				defines[lastIndex++] = { "COMPUTESHADER", nullptr };
			}
			if (debugCompile) {
				defines[lastIndex++] = { "D3DCOMPILE_SKIP_OPTIMIZATION", nullptr };
				defines[lastIndex++] = { "D3DCOMPILE_DEBUG", nullptr };
			}
			if (globals::game::isVR)
				defines[lastIndex++] = { "VR", nullptr };
			auto shaderDefines = globals::state->GetDefines();
			if (!shaderDefines->empty()) {
				const size_t userDefineCount = std::min(shaderDefines->size(), kMaxUserShaderDefines);
				if (userDefineCount < shaderDefines->size()) {
					static std::once_flag warned;
					std::call_once(warned, [&] { logger::warn("Shader Defines lists {} entries; only the first {} are used", shaderDefines->size(), kMaxUserShaderDefines); });
				}
				for (size_t i = 0; i < userDefineCount; i++)
					defines[lastIndex++] = { shaderDefines->at(i).first.c_str(), shaderDefines->at(i).second.c_str() };
			}
			defines[lastIndex] = { nullptr, nullptr };  // do final entry
			GetShaderDefines(shader, descriptor, std::span{ defines }.subspan(lastIndex));
			RestrictShaderDefines(shaderClass, std::span{ defines }.subspan(lastIndex));
			// Feature defines can change at runtime (a feature's gate closing): a compile whose defines no longer
			// match its claimed key fails that key rather than storing bytecode under it. The define change clears
			// the cache, so the shader recompiles under its new key.
			{
				std::array<D3D_SHADER_MACRO, kMaxShaderDefines> featureDefines{};
				std::ranges::copy(std::span{ defines }.subspan(lastIndex), featureDefines.begin());
				if (MakeShaderKey(shaderClass, shader, featureDefines) != key) {
					logger::debug("Shader defines changed while compiling {}; dropping it", key);
					cache.AddCompletedShader(shaderClass, shader, descriptor, nullptr, false, a_taskGeneration, key);
					return nullptr;
				}
			}

			auto pathString = Util::WStringToString(path);
			if (!std::filesystem::exists(path)) {
				logger::error("Failed to compile {} shader {}::{:X}: {} does not exist", magic_enum::enum_name(shaderClass), magic_enum::enum_name(type), descriptor, pathString);
				cache.RecordCompileFailure(key, pathString, pathString + " does not exist");
				cache.AddCompletedShader(shaderClass, shader, descriptor, nullptr, false, a_taskGeneration, key);
				return nullptr;
			}
			// compile shaders â€” match Utils/D3D.cpp CompileShader flag policy (strictness, optional toggles, validation).
			winrt::com_ptr<ID3DBlob> errorBlob;
			static_assert(Util::ShaderCompileFlags::Flags::kDebug == D3DCOMPILE_DEBUG);
			static_assert(Util::ShaderCompileFlags::Flags::kSkipValidation == D3DCOMPILE_SKIP_VALIDATION);
			static_assert(Util::ShaderCompileFlags::Flags::kSkipOptimization == D3DCOMPILE_SKIP_OPTIMIZATION);
			static_assert(Util::ShaderCompileFlags::Flags::kPartialPrecision == D3DCOMPILE_PARTIAL_PRECISION);
			static_assert(Util::ShaderCompileFlags::Flags::kAvoidFlowControl == D3DCOMPILE_AVOID_FLOW_CONTROL);
			static_assert(Util::ShaderCompileFlags::Flags::kEnableStrictness == D3DCOMPILE_ENABLE_STRICTNESS);
			static_assert(Util::ShaderCompileFlags::Flags::kOptimizationLevel3 == D3DCOMPILE_OPTIMIZATION_LEVEL3);
			const bool partialPrecision = globals::state->enablePartialPrecision.load(std::memory_order_relaxed);
			const bool avoidFlowControl = globals::state->enableAvoidFlowControl.load(std::memory_order_relaxed);
			const bool effectPixel = shaderClass == ShaderClass::Pixel && type == RE::BSShader::Type::Effect;
			uint32_t flags = Util::ShaderCompileFlags::Resolve(
				shaderClass == ShaderClass::Pixel && type == RE::BSShader::Type::Lighting,
				effectPixel, debugCompile, partialPrecision, avoidFlowControl, useDiskCache);

			// Track includes
			TrackingIncludeHandler includeHandler(path);

			TrackingIncludeHandler preprocessHandler(path);
			std::optional<decltype(defines)> previousDefines;
			if (equivalentCandidate) {
				auto& previous = previousDefines.emplace(defines);
				auto unused = std::remove_if(previous.begin() + lastIndex, previous.end(), [&](const auto& define) {
					return define.Name && equivalentCandidate->contains(define.Name);
				});
				std::fill(unused, previous.end(), D3D_SHADER_MACRO{});
			}
			auto shared = TaskSteps::Timed(TaskSteps::Step::Preprocess, [&] {
				return AcquireSharedCompile(shaderClass, path, pathString, defines.data(), flags, preprocessHandler,
					useDiskCache ? &diskPath : nullptr, previousDefines ? previousDefines->data() : nullptr, !a_inFlight);
			});
			if (shared.inFlight) {
				*a_inFlight = { std::move(shared.inFlight), key };
				return nullptr;
			}
			shaderBlob = std::move(shared.blob);
			auto& dedupeTicket = shared.ticket;
			const auto& contentKey = shared.key;
			const bool dedupeHit = shaderBlob != nullptr;
			switch (shared.origin) {
			case SharedCompileSource::Dedupe:
				cache.IncContentDedupeTasks();
				break;
			case SharedCompileSource::ActiveCache:
				cache.IncActiveReuseTasks();
				break;
			case SharedCompileSource::PreviousCache:
				cache.IncPreviousReuseTasks();
				break;
			case SharedCompileSource::ContentStore:
				cache.IncContentStoreHitTasks();
				break;
			default:
				break;
			}

			// Compiling the preprocessed snapshot keeps the published bytecode matched to the key if the files change meanwhile.
			const bool fromSnapshot = !shared.source.empty();
			if (!dedupeHit && !shared.compileFailed) {
				cache.MarkCompilationPhaseStarted(type, a_taskGeneration);
				logger::debug("Compiling {} {}:{}:{:X} to {}", pathString, magic_enum::enum_name(type), magic_enum::enum_name(shaderClass), descriptor, MergeDefinesString(defines));
			}
			const auto compileStart = !dedupeHit && !shared.compileFailed && a_taskGeneration ? Util::GetQpcTicks() : 0;
			std::optional<TaskSteps::ScopedStep> compileStep(std::in_place, TaskSteps::Step::Compile);
			const HRESULT compileResult = shared.compileFailed ? E_FAIL :
			                              dedupeHit            ? S_OK :
			                              fromSnapshot         ? D3DCompile(shared.source.data(), shared.source.size(), pathString.c_str(), nullptr, nullptr, "main",
																	 GetShaderProfile(shaderClass), flags, 0, shaderBlob.put(), errorBlob.put()) :
			                                                     D3DCompileFromFile(path.c_str(), defines.data(), &includeHandler, "main",
																	 GetShaderProfile(shaderClass), flags, 0, shaderBlob.put(), errorBlob.put());
			compileStep.reset();
			if (compileStart && SUCCEEDED(compileResult)) {
				const double ms = Util::QpcElapsedUs(compileStart, Util::GetQpcTicks(), Util::GetQpcFrequency()) / 1000.0;
				cache.RecordCompileTime(ShaderCompilationTask::MakeId(shaderClass, type, descriptor), type, *a_taskGeneration, ms);
			}
			const auto& capturedIncludes = fromSnapshot ? preprocessHandler.includes : includeHandler.includes;
			// If the include handler captured any includes, register them so the watcher
			// can invalidate dependents even if this compilation fails. Do NOT clear
			// mappings when there are no captured includes to avoid removing prior
			// dependency information on transient failures.
			if (dependencyTracker && !capturedIncludes.empty()) {
				dependencyTracker->RegisterDependencies(Util::WStringToString(path), capturedIncludes);
			}

			if (FAILED(compileResult)) {
				std::string errorText;
				if (dedupeTicket)
					dedupeTicket->FailCompile();
				if (errorBlob != nullptr) {
					// ID3DBlob does not guarantee a NUL terminator; copy by GetBufferSize()
					// instead of trusting GetBufferPointer() as a C string.
					errorText.assign(static_cast<char*>(errorBlob->GetBufferPointer()), errorBlob->GetBufferSize());
					if (!errorText.empty() && errorText.back() == '\0')
						errorText.pop_back();
					logger::error("Failed to compile {} shader {}::{:X}:\n{}",
						magic_enum::enum_name(shaderClass), magic_enum::enum_name(type), descriptor, errorText);
				} else {
					logger::error("Failed to compile {} shader {}::{:X}",
						magic_enum::enum_name(shaderClass), magic_enum::enum_name(type), descriptor);
				}
				cache.RecordCompileFailure(key, pathString, errorText);

#ifdef TRACY_ENABLE
				{
					// Timeline annotation: a (re)compile failed. Pairs with the
					// MCP shadercache status (failedTasks) for build-agnostic
					// detection; this gives the exact frame for perf correlation.
					const auto tracyMsg = std::format("Shader compile FAILED: {} {} {:X}",
						magic_enum::enum_name(type), magic_enum::enum_name(shaderClass), descriptor);
					TracyMessageC(tracyMsg.c_str(), tracyMsg.size(), 0xFF4444);
				}
#endif

				cache.AddCompletedShader(shaderClass, shader, descriptor, nullptr, false, a_taskGeneration, key);
				return nullptr;
			}
			if (errorBlob) {
				logger::debug("Shader logs:\n{}", static_cast<char*>(errorBlob->GetBufferPointer()));
			}
			if (!dedupeHit)
				logger::debug("Compiled shader {}:{}:{:X}", magic_enum::enum_name(type), magic_enum::enum_name(shaderClass), descriptor);

#ifdef TRACY_ENABLE
			if (!dedupeHit) {
				// Timeline annotation: a shader (re)compiled successfully. During
				// a hot-reload this marks the exact frame the new shader went
				// live, so A/B perf windows split precisely on it.
				const auto tracyMsg = std::format("Shader compiled: {} {} {:X}",
					magic_enum::enum_name(type), magic_enum::enum_name(shaderClass), descriptor);
				TracyMessage(tracyMsg.c_str(), tracyMsg.size());
			}
#endif

			// strip debug info
			if (!debugCompile && !dedupeHit) {
				winrt::com_ptr<ID3DBlob> strippedShaderBlob;

				const uint32_t stripFlags = D3DCOMPILER_STRIP_DEBUG_INFO |
				                            D3DCOMPILER_STRIP_TEST_BLOBS |
				                            D3DCOMPILER_STRIP_PRIVATE_DATA;

				if (SUCCEEDED(D3DStripShader(shaderBlob->GetBufferPointer(), shaderBlob->GetBufferSize(), stripFlags, strippedShaderBlob.put())))
					shaderBlob = std::move(strippedShaderBlob);
			}

			if (dedupeTicket)
				dedupeTicket->Publish(shaderBlob->GetBufferPointer(), shaderBlob->GetBufferSize());

			// Before the stale check: the key hashes the exact source, so a blob that
			// finished across a Clear() is still valid and the next launch can reuse it.
			const bool storable = shared.origin == SharedCompileSource::None || shared.origin == SharedCompileSource::ActiveCache ||
			                      shared.origin == SharedCompileSource::PreviousCache;
			if (storable && contentKey)
				if (const auto* contentStore = GetContentStore())
					contentStore->Put(Util::ShaderContentStore::StoreKey(*contentKey), shaderBlob->GetBufferPointer(), shaderBlob->GetBufferSize());

			// Relinquish this task's Pending claim before skipping a stale disk-cache write.
			if (cache.IsGenerationStale(a_taskGeneration, shader.shaderType.get())) {
				cache.AddCompletedShader(shaderClass, shader, descriptor, nullptr, false, a_taskGeneration);
				return nullptr;
			}

			// save shader to disk
			if (useDiskCache && cache.IsDiskCacheActive()) {
				auto directoryPath = std::format("Data/ShaderCache/{}", shader.fxpFilename);
				if (!std::filesystem::is_directory(directoryPath)) {
					try {
						std::filesystem::create_directories(directoryPath);
					} catch (std::filesystem::filesystem_error const& ex) {
						// Concurrent compiles of one shader type race here; the folder existing afterwards is success.
						std::error_code statusError;
						if (!std::filesystem::is_directory(directoryPath, statusError) || statusError)
							logger::error("Failed to create folder: {}", ex.what());
					}
				}

				if (shared.origin != SharedCompileSource::ActiveCache && !WriteBlobAtomic(diskPath, shaderBlob.get())) {
					logger::error("Failed to save shader to {}", Util::WStringToString(diskPath));
				} else {
					if (shared.origin != SharedCompileSource::ActiveCache)
						logger::debug("Saved shader to {}", Util::WStringToString(diskPath));
					// Record the digest of what just got compiled; the manifest-first
					// check above reads this back to decide disk-cache validity.
					if (const auto digest = GetShaderContentDigestTimed(path, std::filesystem::path(path).parent_path(), cache)) {
						const auto combined = Util::ContentHash::CombineHashes(Util::ContentHash::CombineHashes(*digest, GetGlobalDefinesDigest(shaderClass, type, partialPrecision, avoidFlowControl)), GetPerShaderDefinesDigest(key));
						RecordDigestAndMaybeFlush(GetShaderCacheManifest(), GetManifestKey(diskPath), combined.ToHex(), shaderBlob.get());
					}
					if (contentKey)
						GetShaderCacheManifest().SetContentKey(GetManifestKey(diskPath), contentKey->ToHex());
				}
			}
			if (!cache.AddCompletedShader(shaderClass, shader, descriptor, shaderBlob, shared.origin == SharedCompileSource::ActiveCache, a_taskGeneration, key)) {
				// Stale generation or a concurrent Clear(path) eviction: see AddCompletedShader.
				return nullptr;
			}
			return shaderBlob;
		}

		VertexShaderPtr CreateVertexShader(ID3DBlob& shaderData,
			const RE::BSShader& shader, uint32_t descriptor)
		{
			const TaskSteps::ScopedStep reflectStep(TaskSteps::Step::Reflect);
			static const auto perTechniqueBuffersArray = RE::BSGraphics::Renderer::GetVertexShaderPerTechniqueBuffers();
			static const auto perMaterialBuffersArray = RE::BSGraphics::Renderer::GetVertexShaderPerMaterialBuffers();
			static const auto perGeometryBuffersArray = RE::BSGraphics::Renderer::GetVertexShaderPerGeometryBuffers();
			static const auto bufferData = RE::BSGraphics::Renderer::GetVertexShaderBufferData();

			auto rawPtr =
				new uint8_t[sizeof(RE::BSGraphics::VertexShader) + shaderData.GetBufferSize()];
			auto shaderPtr = new (rawPtr) RE::BSGraphics::VertexShader;
			memcpy(rawPtr + sizeof(RE::BSGraphics::VertexShader), shaderData.GetBufferPointer(),
				shaderData.GetBufferSize());
			VertexShaderPtr newShader{ shaderPtr };
			newShader->byteCodeSize = (uint32_t)shaderData.GetBufferSize();
			newShader->id = descriptor;
			newShader->vertexDesc = 0;

			winrt::com_ptr<ID3D11ShaderReflection> reflector;
			const auto reflectionResult = D3DReflect(shaderData.GetBufferPointer(), shaderData.GetBufferSize(),
				IID_PPV_ARGS(&reflector));
			if (FAILED(reflectionResult)) {
				logger::error("Failed to reflect vertex shader {}::{:X}", magic_enum::enum_name(shader.shaderType.get()),
					descriptor);
			} else {
				std::array<size_t, 3> bufferSizes = { 0, 0, 0 };
				std::fill(newShader->constantTable.begin(), newShader->constantTable.end(), static_cast<uint8_t>(0));
				ReflectConstantBuffers(*reflector.get(), bufferSizes, newShader->constantTable, newShader->vertexDesc,
					ShaderClass::Vertex, descriptor, shader);
				if (bufferSizes[0] != 0) {
					newShader->constantBuffers[0].buffer =
						perTechniqueBuffersArray[bufferSizes[0]];
				} else {
					newShader->constantBuffers[0].buffer = nullptr;
					newShader->constantBuffers[0].data = bufferData;
				}
				if (bufferSizes[1] != 0) {
					newShader->constantBuffers[1].buffer =
						perMaterialBuffersArray[bufferSizes[1]];
				} else {
					newShader->constantBuffers[1].buffer = nullptr;
					newShader->constantBuffers[1].data = bufferData;
				}
				if (bufferSizes[2] != 0) {
					newShader->constantBuffers[2].buffer =
						perGeometryBuffersArray[bufferSizes[2]];
				} else {
					newShader->constantBuffers[2].buffer = nullptr;
					newShader->constantBuffers[2].data = bufferData;
				}
			}

			return newShader;
		}

		std::unique_ptr<RE::BSGraphics::PixelShader> CreatePixelShader(ID3DBlob& shaderData,
			const RE::BSShader& shader, uint32_t descriptor)
		{
			const TaskSteps::ScopedStep reflectStep(TaskSteps::Step::Reflect);
			static const auto perTechniqueBuffersArray = RE::BSGraphics::Renderer::GetPixelShaderPerTechniqueBuffers();
			static const auto perMaterialBuffersArray = RE::BSGraphics::Renderer::GetPixelShaderPerMaterialBuffers();
			static const auto perGeometryBuffersArray = RE::BSGraphics::Renderer::GetPixelShaderPerGeometryBuffers();
			static const auto bufferData = RE::BSGraphics::Renderer::GetPixelShaderBufferData();

			auto newShader = std::make_unique<RE::BSGraphics::PixelShader>();
			newShader->id = descriptor;

			winrt::com_ptr<ID3D11ShaderReflection> reflector;
			const auto reflectionResult = D3DReflect(shaderData.GetBufferPointer(),
				shaderData.GetBufferSize(), IID_PPV_ARGS(&reflector));
			if (FAILED(reflectionResult)) {
				logger::error("Failed to reflect vertex shader {}::{:X}", magic_enum::enum_name(shader.shaderType.get()),
					descriptor);
			} else {
				std::array<size_t, 3> bufferSizes = { 0, 0, 0 };
				std::ranges::fill(newShader->constantTable, (uint8_t)0);
				uint64_t dummy;
				ReflectConstantBuffers(*reflector.get(), bufferSizes, newShader->constantTable,
					dummy,
					ShaderClass::Pixel, descriptor, shader);
				if (bufferSizes[0] != 0) {
					newShader->constantBuffers[0].buffer =
						perTechniqueBuffersArray[bufferSizes[0]];
				} else {
					newShader->constantBuffers[0].buffer = nullptr;
					newShader->constantBuffers[0].data = bufferData;
				}
				if (bufferSizes[1] != 0) {
					newShader->constantBuffers[1].buffer =
						perMaterialBuffersArray[bufferSizes[1]];
				} else {
					newShader->constantBuffers[1].buffer = nullptr;
					newShader->constantBuffers[1].data = bufferData;
				}
				if (bufferSizes[2] != 0) {
					newShader->constantBuffers[2].buffer =
						perGeometryBuffersArray[bufferSizes[2]];
				} else {
					newShader->constantBuffers[2].buffer = nullptr;
					newShader->constantBuffers[2].data = bufferData;
				}
			}

			return newShader;
		}

		std::unique_ptr<RE::BSGraphics::ComputeShader> CreateComputeShader([[maybe_unused]] ID3DBlob& shaderData,
			[[maybe_unused]] const RE::BSShader& shader, uint32_t descriptor)
		{
			auto newShader = std::make_unique<RE::BSGraphics::ComputeShader>();
			newShader->id = descriptor;
			return newShader;
		}

		static bool GetImagespaceShaderDescriptor(const RE::BSImagespaceShader& imagespaceShader, uint32_t& descriptor)
		{
			using enum RE::ImageSpaceManager::ImageSpaceEffectEnum;

			static const ankerl::unordered_dense::map<std::string_view, uint32_t> descriptors{
				// { "BSImagespaceShaderISBlur", RE::ImageSpaceManager::GetCurrentIndex(ISBlur) },
				// { "BSImagespaceShaderBlur3", RE::ImageSpaceManager::GetCurrentIndex(ISBlur3) },
				// { "BSImagespaceShaderBlur5", RE::ImageSpaceManager::GetCurrentIndex(ISBlur5) },
				// { "BSImagespaceShaderBlur7", RE::ImageSpaceManager::GetCurrentIndex(ISBlur7) },
				// { "BSImagespaceShaderBlur9", RE::ImageSpaceManager::GetCurrentIndex(ISBlur9) },
				// { "BSImagespaceShaderBlur11", RE::ImageSpaceManager::GetCurrentIndex(ISBlur11) },
				// { "BSImagespaceShaderBlur13", RE::ImageSpaceManager::GetCurrentIndex(ISBlur13) },
				// { "BSImagespaceShaderBlur15", RE::ImageSpaceManager::GetCurrentIndex(ISBlur15) },
				// { "BSImagespaceShaderBrightPassBlur3", RE::ImageSpaceManager::GetCurrentIndex(ISBrightPassBlur3) },
				// { "BSImagespaceShaderBrightPassBlur5", RE::ImageSpaceManager::GetCurrentIndex(ISBrightPassBlur5) },
				// { "BSImagespaceShaderBrightPassBlur7", RE::ImageSpaceManager::GetCurrentIndex(ISBrightPassBlur7) },
				// { "BSImagespaceShaderBrightPassBlur9", RE::ImageSpaceManager::GetCurrentIndex(ISBrightPassBlur9) },
				// { "BSImagespaceShaderBrightPassBlur11", RE::ImageSpaceManager::GetCurrentIndex(ISBrightPassBlur11) },
				// { "BSImagespaceShaderBrightPassBlur13", RE::ImageSpaceManager::GetCurrentIndex(ISBrightPassBlur13) },
				// { "BSImagespaceShaderBrightPassBlur15", RE::ImageSpaceManager::GetCurrentIndex(ISBrightPassBlur15) },
				// { "BSImagespaceShaderNonHDRBlur3", RE::ImageSpaceManager::GetCurrentIndex(ISNonHDRBlur3) },
				// { "BSImagespaceShaderNonHDRBlur5", RE::ImageSpaceManager::GetCurrentIndex(ISNonHDRBlur5) },
				// { "BSImagespaceShaderNonHDRBlur7", RE::ImageSpaceManager::GetCurrentIndex(ISNonHDRBlur7) },
				// { "BSImagespaceShaderNonHDRBlur9", RE::ImageSpaceManager::GetCurrentIndex(ISNonHDRBlur9) },
				// { "BSImagespaceShaderNonHDRBlur11", RE::ImageSpaceManager::GetCurrentIndex(ISNonHDRBlur11) },
				// { "BSImagespaceShaderNonHDRBlur13", RE::ImageSpaceManager::GetCurrentIndex(ISNonHDRBlur13) },
				// { "BSImagespaceShaderNonHDRBlur15", RE::ImageSpaceManager::GetCurrentIndex(ISNonHDRBlur15) },
				// { "BSImagespaceShaderISBasicCopy", RE::ImageSpaceManager::GetCurrentIndex(ISBasicCopy) },
				// { "BSImagespaceShaderISSimpleColor", RE::ImageSpaceManager::GetCurrentIndex(ISSimpleColor) },
				// { "BSImagespaceShaderApplyReflections", RE::ImageSpaceManager::GetCurrentIndex(ISApplyReflections) },
				// { "BSImagespaceShaderISExp", RE::ImageSpaceManager::GetCurrentIndex(ISExp) },
				// { "BSImagespaceShaderISDisplayDepth", RE::ImageSpaceManager::GetCurrentIndex(ISDisplayDepth) },
				// { "BSImagespaceShaderAlphaBlend", RE::ImageSpaceManager::GetCurrentIndex(ISAlphaBlend) },
				// { "BSImagespaceShaderWaterFlow", RE::ImageSpaceManager::GetCurrentIndex(ISWaterFlow) },
				{ "BSImagespaceShaderISWaterBlend", RE::ImageSpaceManager::GetCurrentIndex(ISWaterBlend) },
				// { "BSImagespaceShaderGreyScale", RE::ImageSpaceManager::GetCurrentIndex(ISCopyGrayScale) },
				// { "BSImagespaceShaderCopy", RE::ImageSpaceManager::GetCurrentIndex(ISCopy) },
				// { "BSImagespaceShaderCopyScaleBias", RE::ImageSpaceManager::GetCurrentIndex(ISCopyScaleBias) },
				// { "BSImagespaceShaderCopyCustomViewport",
				//  RE::ImageSpaceManager::GetCurrentIndex(ISCopyCustomViewport) },
				// { "BSImagespaceShaderCopyTextureMask", RE::ImageSpaceManager::GetCurrentIndex(ISCopyTextureMask) },
				// { "BSImagespaceShaderCopyDynamicFetchDisabled",
				//  RE::ImageSpaceManager::GetCurrentIndex(ISCopyDynamicFetchDisabled) },
				{ "BSImagespaceShaderISCompositeVolumetricLighting",
					RE::ImageSpaceManager::GetCurrentIndex(ISCompositeVolumetricLighting) },
				{ "BSImagespaceShaderISCompositeLensFlare",
					RE::ImageSpaceManager::GetCurrentIndex(ISCompositeLensFlare) },
				{ "BSImagespaceShaderISCompositeLensFlareVolumetricLighting",
					RE::ImageSpaceManager::GetCurrentIndex(ISCompositeLensFlareVolumetricLighting) },
				{ "BGSLensFlareVisibilityPass", RE::ImageSpaceManager::GetCurrentIndex(ISLensFlareVisibility) },
				// { "BSImagespaceShaderISDebugSnow", RE::ImageSpaceManager::GetCurrentIndex(ISDebugSnow) },
				{ "BSImagespaceShaderDepthOfField", RE::ImageSpaceManager::GetCurrentIndex(ISDepthOfField) },
				{ "BSImagespaceShaderDepthOfFieldFogged",
					RE::ImageSpaceManager::GetCurrentIndex(ISDepthOfFieldFogged) },
				{ "BSImagespaceShaderDepthOfFieldMaskedFogged",
					RE::ImageSpaceManager::GetCurrentIndex(ISDepthOfFieldMaskedFogged) },
				{ "BSImagespaceShaderDistantBlur", RE::ImageSpaceManager::GetCurrentIndex(ISDistantBlur) },
				{ "BSImagespaceShaderDistantBlurFogged",
					RE::ImageSpaceManager::GetCurrentIndex(ISDistantBlurFogged) },
				{ "BSImagespaceShaderDistantBlurMaskedFogged",
					RE::ImageSpaceManager::GetCurrentIndex(ISDistantBlurMaskedFogged) },
				{ "BSImagespaceShaderDoubleVision", RE::ImageSpaceManager::GetCurrentIndex(ISDoubleVision) },
				{ "BSImagespaceShaderISDownsample", RE::ImageSpaceManager::GetCurrentIndex(ISDownsample) },
				{ "BSImagespaceShaderISDownsampleIgnoreBrightest",
					RE::ImageSpaceManager::GetCurrentIndex(ISDownsampleIgnoreBrightest) },
				// { "BSImagespaceShaderISUpsampleDynamicResolution",
				// 	RE::ImageSpaceManager::GetCurrentIndex(ISUpsampleDynamicResolution) },
				{ "BSImageSpaceShaderVolumetricLighting",
					RE::ImageSpaceManager::GetCurrentIndex(ISVolumetricLighting) },
				{ "BSImagespaceShaderHDRDownSample4", RE::ImageSpaceManager::GetCurrentIndex(ISHDRDownSample4) },
				{ "BSImagespaceShaderHDRDownSample4LightAdapt",
					RE::ImageSpaceManager::GetCurrentIndex(ISHDRDownSample4LightAdapt) },
				{ "BSImagespaceShaderHDRDownSample4LumClamp",
					RE::ImageSpaceManager::GetCurrentIndex(ISHDRDownSample4LumClamp) },
				{ "BSImagespaceShaderHDRDownSample4RGB2Lum",
					RE::ImageSpaceManager::GetCurrentIndex(ISHDRDownSample4RGB2Lum) },
				{ "BSImagespaceShaderHDRDownSample16", RE::ImageSpaceManager::GetCurrentIndex(ISHDRDownSample16) },
				{ "BSImagespaceShaderHDRDownSample16LightAdapt",
					RE::ImageSpaceManager::GetCurrentIndex(ISHDRDownSample16LightAdapt) },
				{ "BSImagespaceShaderHDRDownSample16Lum",
					RE::ImageSpaceManager::GetCurrentIndex(ISHDRDownSample16Lum) },
				{ "BSImagespaceShaderHDRDownSample16LumClamp",
					RE::ImageSpaceManager::GetCurrentIndex(ISHDRDownSample16LumClamp) },
				{ "BSImagespaceShaderHDRTonemapBlendCinematic",
					RE::ImageSpaceManager::GetCurrentIndex(ISHDRTonemapBlendCinematic) },
				{ "BSImagespaceShaderHDRTonemapBlendCinematicFade",
					RE::ImageSpaceManager::GetCurrentIndex(ISHDRTonemapBlendCinematicFade) },
				// { "BSImagespaceShaderISIBLensFlares", RE::ImageSpaceManager::GetCurrentIndex(ISIBLensFlares) },

				// Those cause issue because of typo in shader name in vanilla code but at the same time they are not used by vanilla game.
				// { "BSImagespaceShaderISLightingComposite",
				//  RE::ImageSpaceManager::GetCurrentIndex(ISLightingComposite) },
				// { "BSImagespaceShaderISLightingCompositeMenu",
				//  RE::ImageSpaceManager::GetCurrentIndex(ISLightingCompositeMenu) },
				// { "BSImagespaceShaderISLightingCompositeNoDirectionalLight",
				//  RE::ImageSpaceManager::GetCurrentIndex(ISLightingCompositeNoDirectionalLight) },

				// { "BSImagespaceShaderLocalMap", RE::ImageSpaceManager::GetCurrentIndex(ISLocalMap) },
				// { "BSISWaterBlendHeightmaps", RE::ImageSpaceManager::GetCurrentIndex(ISWaterBlendHeightmaps) },
				// { "BSISWaterDisplacementClearSimulation",
				// 	RE::ImageSpaceManager::GetCurrentIndex(ISWaterDisplacementClearSimulation) },
				// { "BSISWaterDisplacementNormals",
				// 	RE::ImageSpaceManager::GetCurrentIndex(ISWaterDisplacementNormals) },
				// { "BSISWaterDisplacementRainRipple",
				// 	RE::ImageSpaceManager::GetCurrentIndex(ISWaterDisplacementRainRipple) },
				// { "BSISWaterDisplacementTexOffset",
				// 	RE::ImageSpaceManager::GetCurrentIndex(ISWaterDisplacementTexOffset) },
				// { "BSISWaterWadingHeightmap", RE::ImageSpaceManager::GetCurrentIndex(ISWaterWadingHeightmap) },
				// { "BSISWaterRainHeightmap", RE::ImageSpaceManager::GetCurrentIndex(ISWaterRainHeightmap) },
				// { "BSISWaterSmoothHeightmap", RE::ImageSpaceManager::GetCurrentIndex(ISWaterSmoothHeightmap) },
				// { "BSISWaterWadingHeightmap", RE::ImageSpaceManager::GetCurrentIndex(ISWaterWadingHeightmap) },
				// { "BSImagespaceShaderMap", RE::ImageSpaceManager::GetCurrentIndex(ISMap) },
				// { "BSImagespaceShaderMap", RE::ImageSpaceManager::GetCurrentIndex(ISMap) },
				{ "BSImagespaceShaderWorldMap", RE::ImageSpaceManager::GetCurrentIndex(ISWorldMap) },
				// { "BSImagespaceShaderWorldMapNoSkyBlur",
				// 	RE::ImageSpaceManager::GetCurrentIndex(ISWorldMapNoSkyBlur) },
				{ "BSImagespaceShaderISMinify", RE::ImageSpaceManager::GetCurrentIndex(ISMinify) },
				{ "BSImagespaceShaderISMinifyContrast", RE::ImageSpaceManager::GetCurrentIndex(ISMinifyContrast) },
				// { "BSImagespaceShaderNoiseNormalmap", RE::ImageSpaceManager::GetCurrentIndex(ISNoiseNormalmap) },
				// { "BSImagespaceShaderNoiseScrollAndBlend",
				// 	RE::ImageSpaceManager::GetCurrentIndex(ISNoiseScrollAndBlend) },
				{ "BSImagespaceShaderRadialBlur", RE::ImageSpaceManager::GetCurrentIndex(ISRadialBlur) },
				{ "BSImagespaceShaderRadialBlurHigh", RE::ImageSpaceManager::GetCurrentIndex(ISRadialBlurHigh) },
				{ "BSImagespaceShaderRadialBlurMedium", RE::ImageSpaceManager::GetCurrentIndex(ISRadialBlurMedium) },
				{ "BSImagespaceShaderRefraction", RE::ImageSpaceManager::GetCurrentIndex(ISRefraction) },
				{ "BSImagespaceShaderISSAOCompositeSAO", RE::ImageSpaceManager::GetCurrentIndex(ISSAOCompositeSAO) },
				{ "BSImagespaceShaderISSAOCompositeFog", RE::ImageSpaceManager::GetCurrentIndex(ISSAOCompositeFog) },
				{ "BSImagespaceShaderISSAOCompositeSAOFog", RE::ImageSpaceManager::GetCurrentIndex(ISSAOCompositeSAOFog) },
				{ "BSImagespaceShaderISSAOCameraZ", RE::ImageSpaceManager::GetCurrentIndex(ISSAOCameraZ) },
				// { "BSImagespaceShaderISSILComposite", RE::ImageSpaceManager::GetCurrentIndex(ISSILComposite) },
				// { "BSImagespaceShaderISSnowSSS", RE::ImageSpaceManager::GetCurrentIndex(ISSnowSSS) },
				// { "BSImagespaceShaderISSAOBlurH", RE::ImageSpaceManager::GetCurrentIndex(ISSAOBlurH) },
				// { "BSImagespaceShaderISSAOBlurV", RE::ImageSpaceManager::GetCurrentIndex(ISSAOBlurV) },
				// { "BSImagespaceShaderISUnderwaterMask", RE::ImageSpaceManager::GetCurrentIndex(ISUnderwaterMask) },
				{ "BSImagespaceShaderISApplyVolumetricLighting", RE::ImageSpaceManager::GetCurrentIndex(ISApplyVolumetricLighting) },
				{ "BSImagespaceShaderReflectionsRayTracing", RE::ImageSpaceManager::GetCurrentIndex(ISReflectionsRayTracing) },
				//{ "BSImagespaceShaderReflectionsDebugSpecMask", RE::ImageSpaceManager::GetCurrentIndex(ISReflectionsDebugSpecMask) },
				{ "BSImagespaceShaderISTemporalAA", RE::ImageSpaceManager::GetCurrentIndex(ISTemporalAA) },
				{ "BSImagespaceShaderVolumetricLightingRaymarchCS", 256 },
				{ "BSImagespaceShaderVolumetricLightingGenerateCS", 257 },
				{ "BSImagespaceShaderVolumetricLightingBlurHCS", RE::ImageSpaceManager::GetCurrentIndex(ISVolumetricLightingBlurHCS) },
				{ "BSImagespaceShaderVolumetricLightingBlurVCS", RE::ImageSpaceManager::GetCurrentIndex(ISVolumetricLightingBlurVCS) },

				// VR only shaders
				// Disable BSImagespaceShaderCopyDepthBuffer since we don't have it REed and it causes issues with cache and upscaling
				// https://github.com/community-shaders/skyrim-community-shaders/issues/1552
				// { "BSImagespaceShaderCopyDepthBuffer", RE::ImageSpaceManager::GetCurrentIndex(ISCopyDepthBuffer) },
				// { "BSImagespaceShaderCopyDepthBuffer_DR", RE::ImageSpaceManager::GetCurrentIndex(ISCopyDepthBuffer_DR) },
				// { "BSImagespaceShaderCopyDepthBufferTargetSize", RE::ImageSpaceManager::GetCurrentIndex(ISCopyDepthBufferTargetSize) },
				// BSImagespaceShaderGraphicsTextureFilterMode is intentionally omitted because VR index 111 is ISReflectionBlurHCS.
				{ "BSImagespaceShaderISDownsampleHierarchicalDepthBufferCS", RE::ImageSpaceManager::GetCurrentIndex(ISDownsampleHierarchicalDepthBufferCS) },
				{ "BSImagespaceShaderISDiffScaleDownsampleDepthBufferCS", RE::ImageSpaceManager::GetCurrentIndex(ISDiffScaleDownsampleDepthBufferCS) },
				{ "BSImagespaceShaderISFullScreenVR", RE::ImageSpaceManager::GetCurrentIndex(ISFullScreenVR) },
				{ "BSImagespaceShaderISTransformLvl7PreTest", RE::ImageSpaceManager::GetCurrentIndex(ISTransformLvl7PreTest) },
				{ "BSImagespaceShaderISLvl6PreTest", RE::ImageSpaceManager::GetCurrentIndex(ISLvl6PreTest) },
				{ "BSImagespaceShaderISLvl5PreTest", RE::ImageSpaceManager::GetCurrentIndex(ISLvl5PreTest) },
				{ "BSImagespaceShaderISLvl4PreTest", RE::ImageSpaceManager::GetCurrentIndex(ISLvl4PreTest) },
				{ "BSImagespaceShaderISLvl3PreTest", RE::ImageSpaceManager::GetCurrentIndex(ISLvl3PreTest) },
				{ "BSImagespaceShaderISLvl2PreTest", RE::ImageSpaceManager::GetCurrentIndex(ISLvl2PreTest) },
				{ "BSImagespaceShaderISLvl1PreTest", RE::ImageSpaceManager::GetCurrentIndex(ISLvl1PreTest) },
				{ "BSImagespaceShaderISLvl0PreTest", RE::ImageSpaceManager::GetCurrentIndex(ISLvl0PreTest) },
				{ "BSImagespaceShaderISSetupPreTest", RE::ImageSpaceManager::GetCurrentIndex(ISSetupPreTest) },
			};

			auto it = descriptors.find(imagespaceShader.name);
			if (it == descriptors.cend()) {
				return false;
			}
			static constexpr std::string_view reverseZOnly[] = { "BSImagespaceShaderWorldMap", "BSImagespaceShaderISSAOCameraZ" };
			auto& reverseZ = globals::features::reverseZ;
			if (!(reverseZ.loaded && reverseZ.HasShaderDefine(RE::BSShader::Type::ImageSpace)) && std::ranges::find(reverseZOnly, it->first) != std::end(reverseZOnly)) {
				return false;
			}
			descriptor = it->second;
			return true;
		}

		static bool ResolveImageSpaceDescriptor(const RE::BSShader& shader, uint32_t& descriptor)
		{
			if (shader.shaderType == RE::BSShader::Type::ImageSpace) {
				const auto& isShader = static_cast<const RE::BSImagespaceShader&>(shader);
				return GetImagespaceShaderDescriptor(isShader, descriptor);
			}
			return true;
		}
	}

	// Removes manifest entries (and blob files) whose source shader no longer
	// exists under Data/Shaders, e.g. removed/renamed by an upstream sync --
	// nothing else prunes these once a version bump can keep the cache.
	static void PruneOrphanedShaderCacheEntries()
	{
		auto& manifest = GetShaderCacheManifest();
		std::unordered_map<std::string, bool> shaderExists;  // shader name -> source .hlsl still on disk
		size_t removedBlobs = 0;
		const size_t removedEntries = manifest.PruneIf([&](const std::string& relativePath) {
			const auto sep = relativePath.find('/');
			if (sep == std::string::npos)
				return false;  // unrecognized key shape -- never delete on a shape we don't understand
			// Manifest.json is plain user-writable JSON; reject any key that could
			// escape Data/ShaderCache via a traversal segment before ever deleting.
			if (relativePath.find("..") != std::string::npos)
				return false;
			const auto standaloneSourceEnd = relativePath.find(".hlsl.", sep);
			const std::string source = standaloneSourceEnd != std::string::npos ?
			                               relativePath.substr(0, standaloneSourceEnd + std::string_view(".hlsl").size()) :
			                               relativePath.substr(0, sep) + ".hlsl";
			auto [it, inserted] = shaderExists.try_emplace(source, false);
			if (inserted)
				it->second = std::filesystem::exists(Util::PathHelpers::GetShadersPath() / source);
			if (it->second)
				return false;

			std::error_code ec;
			const std::wstring wRelative(relativePath.begin(), relativePath.end());
			std::filesystem::remove(std::filesystem::path(L"Data/ShaderCache") / wRelative, ec);
			if (!ec)
				++removedBlobs;
			return true;
		});
		if (removedEntries > 0) {
			logger::info("Pruned {} orphaned shader-cache entries ({} blob files) for shaders no longer on disk", removedEntries, removedBlobs);
			manifest.Save();
		}
	}

	std::vector<std::pair<const char*, const char*>> ShaderCache::GetTechniqueDefines(const RE::BSShader& shader, uint32_t descriptor)
	{
		std::array<D3D_SHADER_MACRO, kMaxShaderDefines> macros{};
		SShaderCache::GetShaderDefines(shader, descriptor, std::span{ macros });
		std::vector<std::pair<const char*, const char*>> defines;
		for (const auto& macro : macros) {
			if (!macro.Name)
				break;
			defines.emplace_back(macro.Name, macro.Definition);
		}
		return defines;
	}

	winrt::com_ptr<ID3D11GeometryShader> ShaderCache::CompileParaboloidClipShader(const RE::BSShader& shader, uint32_t vertexDescriptor)
	{
		using enum UtilityShaderFlags;
		// The paraboloid bit is shared with AdditionalAlphaMask, so only a shadow-map draw outside OpaqueEffect is paraboloid.
		constexpr auto paraboloidShadow = static_cast<uint32_t>(RenderShadowmap) | static_cast<uint32_t>(RenderShadowmapPb);
		if (shader.shaderType.get() != RE::BSShader::Type::Utility ||
			(vertexDescriptor & paraboloidShadow) != paraboloidShadow || (vertexDescriptor & static_cast<uint32_t>(OpaqueEffect)))
			return nullptr;
		auto defines = GetTechniqueDefines(shader, vertexDescriptor);
		winrt::com_ptr<ID3D11GeometryShader> geometryShader;
		const std::wstring path = SShaderCache::GetShaderPath(shader.fxpFilename);
		if (const auto blob = Util::CompileShaderBlob(path.c_str(), defines, "gs_5_0")) {
			if (FAILED(globals::d3d::device->CreateGeometryShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, geometryShader.put())))
				geometryShader = nullptr;
			else
				Util::SetResourceName(geometryShader.get(), "Utility::ParaboloidClip %X", vertexDescriptor);
		}
		if (!geometryShader) {
			static std::mutex warnedMutex;
			static std::unordered_set<uint32_t> warnedDescriptors;
			std::scoped_lock lock(warnedMutex);
			if (warnedDescriptors.insert(vertexDescriptor).second)
				logger::warn("[SCM] Paraboloid clip shader for Utility {:X} did not compile; that draw keeps the vertex shader's projection", vertexDescriptor);
		}
		return geometryShader;
	}

	winrt::com_ptr<ID3D11GeometryShader> ShaderCache::GetParaboloidClipShader(uint32_t vertexDescriptor)
	{
		std::scoped_lock lock(vertexShadersMutex);
		const auto it = paraboloidClipShaders.find(vertexDescriptor);
		return it != paraboloidClipShaders.end() ? it->second : nullptr;
	}

	RE::BSGraphics::VertexShader* ShaderCache::GetVertexShader(const RE::BSShader& shader,
		uint32_t descriptor, bool a_precompile)
	{
		if (a_precompile && backgroundCompilation)
			return nullptr;
		if (!SShaderCache::ResolveImageSpaceDescriptor(shader, descriptor)) {
			return nullptr;
		}

		auto state = globals::state;
		if (globals::game::isVR && strcmp(shader.fxpFilename, "OBBOcclusionTesting") == 0)
			// use vanilla shader
			return nullptr;

		if (!((ShaderCache::IsSupportedShader(shader) || (state->IsDeveloperMode() && state->IsShaderEnabled(shader))) && state->enableVShaders)) {
			return nullptr;
		}

		if (IsTrackingActiveShaders()) {
			TrackActiveShader(ShaderClass::Vertex, shader, descriptor);
		}

		if (state->IsDeveloperMode() && blockedKeyIndex != -1 && !blockedKey.empty()) {
			auto key = SIE::SShaderCache::GetShaderString(ShaderClass::Vertex, shader, descriptor, true);
			if (key == blockedKey) {
				if (std::find(blockedIDs.begin(), blockedIDs.end(), descriptor) == blockedIDs.end()) {
					blockedIDs.push_back(descriptor);
					logger::debug("Skipping blocked shader {:X}:{} total: {}", descriptor, blockedKey, blockedIDs.size());
				}
				return nullptr;
			}
		}

		const auto shaderType = static_cast<uint32_t>(shader.shaderType.underlying());
		thread_local Util::ShaderLookupCache<RE::BSGraphics::VertexShader> lookupCache;
		if (auto* cached = lookupCache.Find(shaderType, descriptor, shaderMapEpoch.load(std::memory_order_acquire)))
			return cached;

		{
			std::lock_guard lockGuard(vertexShadersMutex);
			auto& typeCache = vertexShaders[shaderType];
			auto it = typeCache.find(descriptor);
			if (it != typeCache.end()) {
				auto* found = it->second.get();
				lookupCache.Store(shaderType, descriptor, shaderMapEpoch.load(std::memory_order_relaxed), found);
				return found;
			}
		}

		if (IsAsync()) {
			compilationSet.Add({ ShaderClass::Vertex, shader, descriptor, a_precompile });
		} else {
			return MakeAndAddVertexShader(shader, descriptor);
		}

		return nullptr;
	}

	RE::BSGraphics::PixelShader* ShaderCache::GetPixelShader(const RE::BSShader& shader,
		uint32_t descriptor, bool a_precompile)
	{
		if (a_precompile && backgroundCompilation)
			return nullptr;
		auto state = globals::state;
		if (globals::game::isVR && strcmp(shader.fxpFilename, "OBBOcclusionTesting") == 0)
			// use vanilla shader
			return nullptr;

		if (!((ShaderCache::IsSupportedShader(shader) || (state->IsDeveloperMode() && state->IsShaderEnabled(shader))) && state->enablePShaders)) {
			return nullptr;
		}

		if (!SShaderCache::ResolveImageSpaceDescriptor(shader, descriptor)) {
			return nullptr;
		}

		if (IsTrackingActiveShaders()) {
			TrackActiveShader(ShaderClass::Pixel, shader, descriptor);
		}

		if (state->IsDeveloperMode() && blockedKeyIndex != -1 && !blockedKey.empty()) {
			auto key = SIE::SShaderCache::GetShaderString(ShaderClass::Pixel, shader, descriptor, true);
			if (key == blockedKey) {
				if (std::find(blockedIDs.begin(), blockedIDs.end(), descriptor) == blockedIDs.end()) {
					blockedIDs.push_back(descriptor);
					logger::debug("Skipping blocked shader {:X}:{} total: {}", descriptor, blockedKey, blockedIDs.size());
				}
				return nullptr;
			}
		}

		const auto shaderType = static_cast<uint32_t>(shader.shaderType.underlying());
		thread_local Util::ShaderLookupCache<RE::BSGraphics::PixelShader> lookupCache;
		if (auto* cached = lookupCache.Find(shaderType, descriptor, shaderMapEpoch.load(std::memory_order_acquire)))
			return cached;

		{
			std::lock_guard lockGuard(pixelShadersMutex);
			auto& typeCache = pixelShaders[shaderType];
			auto it = typeCache.find(descriptor);
			if (it != typeCache.end()) {
				auto* found = it->second.get();
				lookupCache.Store(shaderType, descriptor, shaderMapEpoch.load(std::memory_order_relaxed), found);
				return found;
			}
		}

		if (IsAsync()) {
			compilationSet.Add({ ShaderClass::Pixel, shader, descriptor, a_precompile });
		} else {
			return MakeAndAddPixelShader(shader, descriptor);
		}

		return nullptr;
	}

	bool ShaderCache::HasPixelShaders(RE::BSShader::Type type, std::span<const uint32_t> descriptors)
	{
		if (type <= RE::BSShader::Type::None || type >= RE::BSShader::Type::Total)
			return false;
		std::lock_guard lockGuard(pixelShadersMutex);
		const auto& typeCache = pixelShaders[static_cast<size_t>(type)];
		return std::ranges::all_of(descriptors, [&](uint32_t descriptor) {
			const auto it = typeCache.find(descriptor);
			return it != typeCache.end() && it->second && it->second->shader;
		});
	}

	RE::BSGraphics::ComputeShader* ShaderCache::GetComputeShader(const RE::BSShader& shader,
		uint32_t descriptor)
	{
		auto state = globals::state;
		if (!((ShaderCache::IsSupportedShader(shader) || (state->IsDeveloperMode() && state->IsShaderEnabled(shader))) && state->enableCShaders)) {
			return nullptr;
		}

		if (!SShaderCache::ResolveImageSpaceDescriptor(shader, descriptor)) {
			return nullptr;
		}

		if (IsTrackingActiveShaders()) {
			TrackActiveShader(ShaderClass::Compute, shader, descriptor);
		}

		if (state->IsDeveloperMode() && blockedKeyIndex != -1 && !blockedKey.empty()) {
			auto key = SIE::SShaderCache::GetShaderString(ShaderClass::Compute, shader, descriptor, true);
			if (key == blockedKey) {
				if (std::find(blockedIDs.begin(), blockedIDs.end(), descriptor) == blockedIDs.end()) {
					blockedIDs.push_back(descriptor);
					logger::debug("Skipping blocked shader {:X}:{} total: {}", descriptor, blockedKey, blockedIDs.size());
				}
				return nullptr;
			}
		}

		{
			std::lock_guard lockGuard(computeShadersMutex);
			auto& typeCache = computeShaders[static_cast<size_t>(shader.shaderType.underlying())];
			auto it = typeCache.find(descriptor);
			if (it != typeCache.end()) {
				return it->second.get();
			}
		}

		if (IsAsync()) {
			compilationSet.Add({ ShaderClass::Compute, shader, descriptor });
		} else {
			return MakeAndAddComputeShader(shader, descriptor);
		}

		return nullptr;
	}

	ShaderCache::~ShaderCache()
	{
		Clear();
		StopFileWatcher();
		// Signal management thread to stop dispatching; pool workers observe the same
		// stop token and will not pick up new tasks after current compilations finish.
		HANDLE managementHandle = managementJthread.native_handle();
		managementJthread.request_stop();
		// Purge unstarted tasks so we only wait for compilations already in flight.
		compilationPool.purge();
		if (!compilationPool.wait_for(std::chrono::milliseconds(1000))) {
			logger::warn("Shader compilations still running despite request to stop");
			if (WaitForSingleObject(managementHandle, 1000) != WAIT_OBJECT_0) {
				logger::warn("Management thread {} did not stop; terminating it", GetThreadId(managementHandle));
				TerminateThread(managementHandle, 0);
			}
		}
	}

	void ShaderCache::Clear()
	{
		compilationSet.BumpGeneration();
		auto* state = globals::state;
		if (globals::game::currentVertexShader && *globals::game::currentVertexShader == state->customVertexShader)
			*globals::game::currentVertexShader = nullptr;
		if (globals::game::currentPixelShader && *globals::game::currentPixelShader == state->customPixelShader)
			*globals::game::currentPixelShader = nullptr;
		state->customVertexShader = nullptr;
		state->customPixelShader = nullptr;
		{
			std::lock_guard lockGuardV(vertexShadersMutex);
			shaderMapEpoch.fetch_add(1, std::memory_order_release);
			for (auto& shaders : vertexShaders) {
				for (auto& [id, shader] : shaders) {
					shader->shader->Release();
				}
				shaders.clear();
			}
			paraboloidClipShaders.clear();
		}
		{
			std::lock_guard lockGuardP(pixelShadersMutex);
			shaderMapEpoch.fetch_add(1, std::memory_order_release);
			for (auto& shaders : pixelShaders) {
				for (auto& [id, shader] : shaders) {
					shader->shader->Release();
				}
				shaders.clear();
			}
		}
		{
			std::lock_guard lockGuardC(computeShadersMutex);
			for (auto& shaders : computeShaders) {
				for (auto& [id, shader] : shaders) {
					shader->shader->Release();
				}
				shaders.clear();
			}
		}
		{
			std::unique_lock lockM{ mapMutex };
			shaderMap.clear();
			// Applying a parked eviction after this clear would hit a since-recompiled
			// key and burn a spurious recompile.
			deferredEvictions.clear();
			deferredEvictionCount.store(0, std::memory_order_relaxed);
		}
		// A ClaimCompilation caller can be parked in mapCV.wait() on a key this just
		// erased; its own stale publish later returns silently (RejectedStale), so
		// without this notify nothing would ever wake it.
		mapCV.notify_all();
		{
			std::unique_lock lockH{ hlslMapMutex };
			hlslToShaderMap.clear();
		}
		ResetActiveShaderTracking();
		compilationSet.Clear(true);
		Util::ClearShaderCompileFailures();
		globals::deferred->ClearShaderCache();
		globals::hiZPyramid->ClearShaderCache();
		for (auto* feature : Feature::GetFeatureList()) {
			if (feature->loaded) {
				feature->ClearShaderCache();
			}
		}
	}

	bool ShaderCache::ShaderSourceDependsOn(const std::filesystem::path& source, const std::filesystem::path& changed)
	{
		const auto key = NormalizedPathKey(std::filesystem::absolute(changed));
		const auto absoluteSource = std::filesystem::absolute(source);
		if (NormalizedPathKey(absoluteSource) == key)
			return true;
		if (Util::ToLowerAscii(changed.extension().string()) != ".hlsli")
			return false;
		std::unordered_map<std::string, std::chrono::system_clock::time_point> dependencies;
		GetMaxShaderMTimeInternal(absoluteSource, Util::PathHelpers::GetShadersPath(), *g_shaderIncludeParseCache.Snapshot(), dependencies);
		return dependencies.contains(key);
	}

	void ShaderCache::RequestClear()
	{
		pendingClear.store(true, std::memory_order_relaxed);
	}

	void ShaderCache::ProcessPendingClear()
	{
		if (pendingClear.exchange(false, std::memory_order_relaxed)) {
			Clear();
		}
	}

	bool ShaderCache::Clear(const std::string& a_path)
	{
		ResetActiveShaderTracking();
		std::string lowerFilePath = Util::FixFilePath(a_path);
		// The clip shaders compile as standalone shaders, whose failures are not retried until this clears them.
		if (lowerFilePath.ends_with("utility.hlsl") || lowerFilePath.ends_with(".hlsli"))
			Util::ClearShaderCompileFailures();

		// Step 1: Lock hlslMapMutex to find and copy the relevant entries
		std::set<hlslRecord> entries;
		{
			std::unique_lock lockH{ hlslMapMutex };
			auto it = hlslToShaderMap.find(lowerFilePath);

			if (it == hlslToShaderMap.end()) {
				return false;
			}

			entries = it->second;  // Copy the entries
			hlslToShaderMap.erase(it);
		}

		// Step 2: Process the copied entries without holding hlslMapMutex. A Pending
		// entry gets parked (TryDeferEviction) instead of evicted immediately.
		for (auto& entry : entries) {
			if (!TryDeferEviction(entry))
				EvictShader(entry.key, entry.type, entry.descriptor, entry.shaderClass, entry.diskPath);
		}

		if (!entries.empty()) {
			logger::debug("Marked {} entries for recompile due to change to {}", entries.size(), a_path);
			compilationSet.Clear();
		}

		return true;
	}

	void ShaderCache::Clear(RE::BSShader::Type a_type)
	{
		compilationSet.BumpTypeEpoch(a_type);
		logger::debug("Clearing cache for {}", magic_enum::enum_name(a_type));
		ResetActiveShaderTracking();
		std::lock_guard lockGuardV(vertexShadersMutex);
		shaderMapEpoch.fetch_add(1, std::memory_order_release);
		{
			for (auto& [id, shader] : vertexShaders[static_cast<size_t>(a_type)]) {
				shader->shader->Release();
			}
			vertexShaders[static_cast<size_t>(a_type)].clear();
			if (a_type == RE::BSShader::Type::Utility)
				paraboloidClipShaders.clear();
		}
		std::lock_guard lockGuardP(pixelShadersMutex);
		shaderMapEpoch.fetch_add(1, std::memory_order_release);
		{
			for (auto& [id, shader] : pixelShaders[static_cast<size_t>(a_type)]) {
				shader->shader->Release();
			}
			pixelShaders[static_cast<size_t>(a_type)].clear();
		}
		std::lock_guard lockGuardC(computeShadersMutex);
		{
			for (auto& [id, shader] : computeShaders[static_cast<size_t>(a_type)]) {
				shader->shader->Release();
			}
			computeShaders[static_cast<size_t>(a_type)].clear();
		}
		ClearShaderMap(a_type);
		compilationSet.ClearType(a_type);
	}

	namespace
	{
		// Adapts ShaderCacheResult/shaderMap for Util::GenerationClaim's templated decision
		// logic, which both ClaimCompilation/AddCompletedShader and the standalone Catch2 unit
		// tests instantiate; see tests/cpp/test_generationclaim.cpp.
		struct ShaderCacheResultTraits
		{
			static bool IsPending(const ShaderCacheResult& a_entry) { return a_entry.status == ShaderCompilationTask::Status::Pending; }
			static bool IsCompleted(const ShaderCacheResult& a_entry) { return a_entry.status == ShaderCompilationTask::Status::Completed; }
			static bool HasPayload(const ShaderCacheResult& a_entry) { return a_entry.blob != nullptr; }
			static uint64_t GetGeneration(const ShaderCacheResult& a_entry) { return a_entry.generation; }
		};
	}

	bool ShaderCache::AddCompletedShader(ShaderClass shaderClass, const RE::BSShader& shader, uint32_t descriptor, winrt::com_ptr<ID3DBlob> a_blob, bool fromDisk, std::optional<uint64_t> a_taskGeneration, const std::string& a_key)
	{
		const auto key = a_key.empty() ? SIE::SShaderCache::GetShaderString(shaderClass, shader, descriptor, true) : a_key;
		const auto keyWithDescriptor = spdlog::should_log(spdlog::level::debug) ?
		                                   SIE::SShaderCache::GetShaderString(shaderClass, shader, descriptor, false) :
		                                   std::string{};
		// The map's blob is shared across threads; the caller's d3dcompiler blob stays with the caller.
		winrt::com_ptr<ID3DBlob> shared;
		if (a_blob)
			shared.attach(new SharedBlob(*a_blob));
		Util::GenerationClaim::PublishOutcome outcome;
		{
			std::unique_lock lockM{ mapMutex };
			const auto liveGeneration = compilationSet.LiveGeneration(shader.shaderType.get());
			outcome = Util::GenerationClaim::TryPublish<ShaderCacheResultTraits>(shaderMap, key, a_taskGeneration, liveGeneration, a_blob != nullptr,
				[&](uint64_t a_gen, bool a_success) {
					return ShaderCacheResult{ std::move(shared), a_success ? ShaderCompilationTask::Status::Completed : ShaderCompilationTask::Status::Failed, system_clock::now(), fromDisk, a_gen };
				});
			if (outcome == Util::GenerationClaim::PublishOutcome::Published) {
				logger::debug("Adding {} shader to map: {}", magic_enum::enum_name(a_blob ? ShaderCompilationTask::Status::Completed : ShaderCompilationTask::Status::Failed), keyWithDescriptor);
			} else {
				// A stale task must not publish; it would resurrect stale bytecode as a
				// future ClaimCompilation cache hit.
				if (outcome == Util::GenerationClaim::PublishOutcome::RejectedStaleCleanedPending) {
					// TryPublish reclaimed this task's own orphaned Pending marker so a
					// waiter isn't left blocked on a completion that will never arrive.
					mapCV.notify_all();
				}
				logger::debug("Discarding stale-generation shader (task gen {}, current {}): {}",
					*a_taskGeneration, liveGeneration, keyWithDescriptor);
			}
		}
		if (outcome != Util::GenerationClaim::PublishOutcome::Published) {
			return false;
		}
		mapCV.notify_all();  // wake threads waiting on a Pendingâ†’Completed/Failed transition
		const std::wstring path = SIE::SShaderCache::GetShaderPath(
			shader.shaderType == RE::BSShader::Type::ImageSpace ?
				static_cast<const RE::BSImagespaceShader&>(shader).originalShaderName :
				shader.fxpFilename);
		auto pathString = Util::WStringToString(path);
		// Always create or update an hlsl->shader record so failing compiles are
		// trackable and can be invalidated by the file watcher. This allows
		// Clear(path) to find failed shaders and mark them for recompilation.
		std::string lowerFilePath = Util::FixFilePath(pathString);
		{
			std::unique_lock lockH{ hlslMapMutex };
			auto it = hlslToShaderMap.find(lowerFilePath);
			hlslRecord newRecord{ key, shader.shaderType.get(), descriptor, shaderClass, SIE::SShaderCache::GetDiskPath(shader, descriptor, shaderClass) };

			if (it != hlslToShaderMap.end()) {
				auto& entries = it->second;

				// Find and remove existing record with the same key
				auto existingRecord = std::find_if(entries.begin(), entries.end(),
					[&](const hlslRecord& r) { return r.key == key; });

				if (existingRecord != entries.end()) {
					entries.erase(existingRecord);  // Remove the old record
				}

				// Insert the new or updated record
				entries.insert(newRecord);
			} else {
				// Create a new entry in hlslToShaderMap for this file path
				hlslToShaderMap.emplace(lowerFilePath, std::set<hlslRecord>{ newRecord });
			}
		}

		// This key's Pending claim (if any) just resolved above; apply any eviction
		// a concurrent Clear(path) parked against it while it was in flight.
		const bool evicted = ApplyDeferredEviction(key);

		return a_blob != nullptr && !evicted;
	}

	std::pair<ShaderCache::ClaimResult, winrt::com_ptr<ID3DBlob>> ShaderCache::ClaimCompilation(const std::string& key, RE::BSShader::Type a_type, std::optional<uint64_t> a_taskGeneration)
	{
		std::unique_lock lockM{ mapMutex };

		for (;;) {
			if (const auto failed = shaderMap.find(key); failed != shaderMap.end() && failed->second.status == ShaderCompilationTask::Status::Failed)
				return { ClaimResult::Failed, nullptr };
			using Util::GenerationClaim::ClaimOutcome;
			auto [outcome, it] = Util::GenerationClaim::TryClaim<ShaderCacheResultTraits>(shaderMap, key, a_taskGeneration,
				compilationSet.LiveGeneration(a_type),
				[](uint64_t a_gen) { return ShaderCacheResult{ nullptr, ShaderCompilationTask::Status::Pending, system_clock::now(), false, a_gen }; });
			if (outcome == ClaimOutcome::CacheHit) {
				logger::debug("Shader already compiled; using cache: {}", key);
				return { ClaimResult::CacheHit, it->second.blob };
			}
			if (outcome == ClaimOutcome::MustWait) {
				logger::debug("Shader compilation in progress, waiting: {}", key);
				TaskSteps::Timed(TaskSteps::Step::SharedWait, [&] { mapCV.wait(lockM); });
				continue;  // re-check after wakeup
			}
			return { ClaimResult::Claimed, nullptr };
		}
	}

	void ShaderCache::ResolvePendingFailure(const std::string& key)
	{
		bool changed = false;
		{
			std::unique_lock lockM{ mapMutex };
			auto it = shaderMap.find(key);
			if (it != shaderMap.end() && it->second.status == ShaderCompilationTask::Status::Pending) {
				it->second = ShaderCacheResult{ nullptr, ShaderCompilationTask::Status::Failed, system_clock::now() };
				changed = true;
			}
		}
		if (changed) {
			mapCV.notify_all();
			ApplyDeferredEviction(key);
		}
	}

	void ShaderCache::ReleaseClaim(const std::string& key, uint64_t a_taskGeneration)
	{
		bool released;
		{
			std::unique_lock lockM{ mapMutex };
			released = Util::GenerationClaim::TryRelease<ShaderCacheResultTraits>(shaderMap, key, a_taskGeneration);
		}
		if (released) {
			ApplyDeferredEviction(key);
			mapCV.notify_all();
		}
	}

	winrt::com_ptr<ID3DBlob> ShaderCache::GetCompletedShader(const std::string& a_key)
	{
		std::string type = SIE::SShaderCache::GetTypeFromShaderString(a_key);
		UpdateShaderModifiedTime(type);
		std::scoped_lock lockM{ mapMutex };
		if (!shaderMap.empty() && shaderMap.contains(a_key)) {
			if (ShaderModifiedSince(type, shaderMap.at(a_key).compileTime)) {
				logger::debug("Shader {} compiled {} before changes at {}",
					a_key,
					std::format("{:%H:%M:%S}", shaderMap.at(a_key).compileTime),
					std::format("{:%H:%M:%S}", GetModifiedShaderMapTime(type)));
				return nullptr;
			}
			auto status = shaderMap.at(a_key).status;
			if (status != ShaderCompilationTask::Status::Pending)
				return shaderMap.at(a_key).blob;
		}
		return nullptr;
	}

	winrt::com_ptr<ID3DBlob> ShaderCache::GetCompletedShader(ShaderClass shaderClass, const RE::BSShader& shader,
		uint32_t descriptor)
	{
		auto key = SIE::SShaderCache::GetShaderString(shaderClass, shader, descriptor, true);
		return GetCompletedShader(key);
	}

	winrt::com_ptr<ID3DBlob> ShaderCache::GetCompletedShader(const ShaderCompilationTask& a_task)
	{
		auto key = a_task.GetString();
		return GetCompletedShader(key);
	}

	bool ShaderCache::IsShaderLoadedFromDisk(const std::string& a_key)
	{
		std::scoped_lock lockM{ mapMutex };
		auto it = shaderMap.find(a_key);
		if (it != shaderMap.end())
			return it->second.loadedFromDisk;
		return false;
	}

	ShaderCompilationTask::Status ShaderCache::GetShaderStatus(const std::string& a_key)
	{
		std::scoped_lock lockM{ mapMutex };
		if (!shaderMap.empty() && shaderMap.contains(a_key)) {
			return shaderMap.at(a_key).status;
		}
		return ShaderCompilationTask::Status::Pending;
	}

	bool ShaderCache::IsShaderKeyAbsent(const std::string& a_key)
	{
		std::scoped_lock lockM{ mapMutex };
		return !shaderMap.contains(a_key);
	}

	std::string ShaderCache::GetShaderStatsString(bool a_timeOnly)
	{
		return compilationSet.GetStatsString(a_timeOnly, std::min<size_t>(GetCompilationThreadLimit(), compilationPool.get_thread_count()));
	}

	static std::optional<double> GetCompileMs(std::string_view a_key)
	{
		return Util::FeatureFlipImpact::CompileMs(Util::FeatureFlipImpact::ReleaseTable(), globals::game::isVR ? "VR" : "SE", a_key);
	}

	inline bool ShaderCache::IsShaderSourceAvailable(const RE::BSShader& shader)
	{
		const std::wstring path = SIE::SShaderCache::GetShaderPath(shader.fxpFilename);

		std::string strPath;
		std::transform(path.begin(), path.end(), std::back_inserter(strPath), [](wchar_t c) {
			return (char)c;
		});
		try {
			return std::filesystem::exists(path);
		} catch (const std::filesystem::filesystem_error& e) {
			logger::warn("Error accessing {} : {}", strPath, e.what());
			return false;
		}
	}

	bool ShaderCache::IsCompiling()
	{
		std::scoped_lock lock(standaloneMutex);
		return (compilationSet.totalTasks && compilationSet.completedTasks + compilationSet.failedTasks < compilationSet.totalTasks) ||
		       (standaloneGeneration == compilationSet.standaloneGeneration.load(std::memory_order_acquire) && standaloneCompletedTasks + standaloneFailedTasks < standaloneTotalTasks);
	}

	uint32_t ShaderCache::GetStandalonePending()
	{
		std::scoped_lock lock(standaloneMutex);
		if (standaloneGeneration != compilationSet.standaloneGeneration.load(std::memory_order_acquire))
			return 0;
		return static_cast<uint32_t>(standaloneTotalTasks - standaloneCompletedTasks - standaloneFailedTasks);
	}

	void ShaderCache::GetStandaloneProgress(uint64_t& a_completed, uint64_t& a_total)
	{
		std::scoped_lock lock(standaloneMutex);
		if (standaloneGeneration != compilationSet.standaloneGeneration.load(std::memory_order_acquire)) {
			a_completed = 0;
			a_total = 0;
			return;
		}
		a_completed = standaloneCompletedTasks;
		a_total = standaloneTotalTasks;
	}

	bool ShaderCache::IsGenerationStale(std::optional<uint64_t> a_taskGeneration) const
	{
		return a_taskGeneration && *a_taskGeneration != compilationSet.generation.load(std::memory_order_acquire);
	}

	bool ShaderCache::IsGenerationStale(std::optional<uint64_t> a_taskGeneration, RE::BSShader::Type a_type) const
	{
		return a_taskGeneration && *a_taskGeneration != compilationSet.LiveGeneration(a_type);
	}

	void ShaderCache::StopCompilation()
	{
		if (IsCompiling()) {
			logger::info("Stopping {} remaining shader compilation tasks", compilationSet.totalTasks - compilationSet.completedTasks - compilationSet.failedTasks);
		}
		ssource.request_stop();            // signals any legacy stop_token users
		managementJthread.request_stop();  // stops management thread + in-flight compilations
		compilationSet.Clear(true);
	}

	void ShaderCache::CancelCompilation()
	{
		const auto remaining = compilationSet.totalTasks - compilationSet.completedTasks - compilationSet.failedTasks;
		logger::info("Cancelling {} remaining shader compilation tasks (user-requested restore)", remaining);
		// Let dispatched jobs release their slots; standalone jobs must still deliver their results.
		// Cancelled matrix jobs drain as stale, and standalone disk writes reject the old generation.
		compilationSet.Clear();
	}

	bool ShaderCache::IsEnabled() const
	{
		return isEnabled;
	}

	void ShaderCache::SetEnabled(bool value)
	{
		isEnabled = value;
	}

	bool ShaderCache::IsAsync() const
	{
		return isAsync;
	}

	void ShaderCache::SetAsync(bool value)
	{
		isAsync = value;
	}

	bool ShaderCache::IsDump() const
	{
		return isDump;
	}

	void ShaderCache::SetDump(bool value)
	{
		isDump = value;
	}

	namespace
	{
		// Keep standalone stages together so feature cache invalidation removes all of them.
		std::wstring GetStandaloneCacheDir(const std::filesystem::path& sourcePath)
		{
			const auto rel = Util::StandaloneShaderCacheKey::SourcePath(sourcePath).parent_path().generic_wstring();
			return rel.empty() ? L"Data/ShaderCache" : std::format(L"Data/ShaderCache/{}", rel);
		}

		struct StandaloneCompileKey
		{
			std::vector<std::pair<std::string, std::optional<std::string>>> defines;
			uint32_t flags;
			Util::ContentHash::Hash128 compileDigest;
			std::wstring diskPath;
			std::string manifestKey;
		};

		std::optional<StandaloneCompileKey> BuildStandaloneCompileKey(
			const std::filesystem::path& srcPath,
			std::string_view entryPoint,
			const char* profile,
			const std::vector<std::pair<const char*, const char*>>& defines,
			bool useDiskCache)
		{
			const char* stageDefine;
			const wchar_t* cacheExt = L".cso";
			if (!_stricmp(profile, "ps_5_0") || !_stricmp(profile, "ps_4_0")) {
				stageDefine = "PSHADER";
				cacheExt = L".pso";
			} else if (!_stricmp(profile, "vs_5_0") || !_stricmp(profile, "vs_4_0")) {
				stageDefine = "VSHADER";
				cacheExt = L".vso";
			} else if (!_stricmp(profile, "gs_5_0")) {
				stageDefine = "GEOMETRYSHADER";
				cacheExt = L".gso";
			} else if (!_stricmp(profile, "hs_5_0")) {
				stageDefine = "HULLSHADER";
			} else if (!_stricmp(profile, "ds_5_0")) {
				stageDefine = "DOMAINSHADER";
			} else if (!_stricmp(profile, "cs_5_0") || !_stricmp(profile, "cs_4_0")) {
				stageDefine = "COMPUTESHADER";
			} else {
				return std::nullopt;
			}

			StandaloneCompileKey key{};
			auto& ownedDefines = key.defines;
			for (const auto& [name, value] : defines) {
				if (name && name[0])
					ownedDefines.emplace_back(name, value ? std::optional<std::string>{ value } : std::nullopt);
			}
			const bool debugCompile = ShaderCache::IsDebugCompile();
			const bool partialPrecision = globals::state && globals::state->enablePartialPrecision.load(std::memory_order_relaxed);
			const bool avoidFlowControl = globals::state && globals::state->enableAvoidFlowControl.load(std::memory_order_relaxed);
			// Standalone shaders name no engine shader type, so they keep the optimized policy their
			// recorded flag word (DEFAULT_STANDALONE_FLAGS) and the shipped cache were built with.
			uint32_t flags = Util::ShaderCompileFlags::Resolve(
				false, false, debugCompile, partialPrecision, avoidFlowControl, useDiskCache);
			if (globals::game::isVR)
				ownedDefines.emplace_back("VR", "");
			if (globals::features::reverseZ.IsActive())
				ownedDefines.emplace_back("REVERSE_Z", "");
			if (auto* state = globals::state) {
				if (debugCompile) {
					ownedDefines.emplace_back("D3DCOMPILE_SKIP_OPTIMIZATION", "");
					ownedDefines.emplace_back("D3DCOMPILE_DEBUG", "");
				}
				const auto stateDefines = state->GetDefines();
				for (const auto& [name, value] : *stateDefines)
					ownedDefines.emplace_back(name, value);
			}
			ownedDefines.emplace_back(stageDefine, "");
			ownedDefines.emplace_back("WINPC", "");
			ownedDefines.emplace_back("DX11", "");
			key.flags = flags;

			ownedDefines = Util::StandaloneShaderCacheKey::CanonicalDefines(ownedDefines);
			const auto source = Util::StandaloneShaderCacheKey::SourceName(srcPath);
			key.compileDigest = Util::StandaloneShaderCacheKey::MakeKey(source, entryPoint, profile, flags, ownedDefines);
			if (spdlog::should_log(spdlog::level::debug)) {
				json macros = json::array();
				for (const auto& [name, value] : ownedDefines)
					macros.push_back(json::array({ name, value ? json(*value) : json(nullptr) }));
				logger::debug("ShaderCacheInput {}", json{
														 { "kind", "standalone" }, { "runtime", globals::game::isVR ? "VR" : "SE" },
														 { "source", source }, { "entryPoint", entryPoint }, { "profile", profile }, { "flags", flags },
														 { "defines", macros } }
														 .dump());
			}
			const auto hash = key.compileDigest.ToHex();
			key.diskPath = std::format(L"{}/{}.{}.{}{}", GetStandaloneCacheDir(srcPath), srcPath.filename().wstring(),
				std::wstring(entryPoint.begin(), entryPoint.end()), std::wstring(hash.begin(), hash.end()), cacheExt);
			key.manifestKey = GetManifestKey(key.diskPath);
			return key;
		}

		std::optional<std::string> ComputeStandaloneDigest(const std::filesystem::path& srcPath, const Util::ContentHash::Hash128& compileDigest, ShaderCache& cache)
		{
			const auto contentDigest = GetShaderContentDigestTimed(srcPath, Util::PathHelpers::GetShadersPath(), cache);
			if (!contentDigest)
				return std::nullopt;
			return Util::ContentHash::CombineHashes(*contentDigest, compileDigest).ToHex();
		}

		winrt::com_ptr<ID3DBlob> ReadCachedStandaloneBlob(const std::wstring& diskPath, const std::string& manifestKey, const std::string& digest, ShaderCache& cache)
		{
			std::error_code ec;
			if (std::filesystem::exists(diskPath, ec)) {
				if (const auto recorded = GetShaderCacheManifest().Get(manifestKey)) {
					if (*recorded == digest) {
						cache.IncDigestHitTasks();
						auto blob = ReadIntactBlob(diskPath);
						if (blob && GetShaderCacheManifest().IsBytecodeAsRecorded(manifestKey, blob->GetBufferPointer(), blob->GetBufferSize())) {
							TouchStoredBlob(manifestKey);
							return blob;
						}
					} else {
						cache.IncDigestMissTasks();
					}
				}
			}
			const auto& pack = GetPrecompiledCache();
			if (const auto recorded = pack.Digest(manifestKey)) {
				if (*recorded == digest) {
					if (auto blob = pack.Read(manifestKey)) {
						cache.RecordPrecompiledHit();
						return blob;
					}
				} else {
					cache.IncDigestMissTasks();
				}
			}
			return nullptr;
		}

		std::vector<D3D_SHADER_MACRO> ToMacros(const std::vector<std::pair<std::string, std::optional<std::string>>>& defines)
		{
			std::vector<D3D_SHADER_MACRO> macros;
			for (const auto& [name, value] : defines)
				macros.push_back({ name.c_str(), value ? value->c_str() : nullptr });
			macros.push_back({ nullptr, nullptr });
			return macros;
		}

		/** @brief Preprocessed text of a standalone shader, empty when it cannot be read or preprocessed. */
		std::string PreprocessStandalone(const std::filesystem::path& srcPath, const D3D_SHADER_MACRO* macros)
		{
			std::ifstream file(srcPath, std::ios::binary);
			const std::string source((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
			// A separate handler: CustomInclude state from preprocessing must not leak into the compile.
			Util::CustomInclude include(srcPath);
			return source.empty() ? std::string{} : SShaderCache::PreprocessSource(source, Util::WStringToString(srcPath.wstring()), macros, include);
		}

		/** @brief Compiles a standalone shader, or restores it from the content store so it survives cache invalidation. */
		HRESULT CompileStandaloneSource(
			const std::filesystem::path& srcPath,
			const std::vector<std::pair<std::string, std::optional<std::string>>>& defines,
			const char* entryPoint,
			const char* profile,
			uint32_t flags,
			ShaderCache& cache,
			winrt::com_ptr<ID3DBlob>& blob,
			winrt::com_ptr<ID3DBlob>& errors,
			std::optional<Util::ContentHash::Hash128>& compileKey,
			auto&& onCompile)
		{
			Util::CustomInclude include(srcPath);
			const auto macros = ToMacros(defines);

			auto* store = GetContentStore();
			if (store) {
				const auto text = PreprocessStandalone(srcPath, macros.data());
				if (!text.empty()) {
					const auto keyText = (flags & D3DCOMPILE_DEBUG) ? text : Util::CompileDedupe::StripLineDirectives(text);
					compileKey = Util::CompileDedupe::MakeKey({ keyText, entryPoint, profile, flags, GetCompilerIdentity() });
					if (auto stored = ReadStoredBlob(*store, *compileKey)) {
						blob = std::move(stored);
						cache.IncContentStoreHitTasks();
						return S_OK;
					}
				}
			}

			onCompile();
			logger::debug("Compiling {} with {}", Util::WStringToString(srcPath.wstring()), Util::DefinesToString(macros));
			const HRESULT result = D3DCompileFromFile(srcPath.c_str(), macros.data(), &include, entryPoint, profile, flags, 0, blob.put(), errors.put());
			if (SUCCEEDED(result) && compileKey)
				store->Put(Util::ShaderContentStore::StoreKey(*compileKey), blob->GetBufferPointer(), blob->GetBufferSize());
			return result;
		}

		bool WriteStandaloneBlob(const std::wstring& diskPath, ID3DBlob* blob)
		{
			std::error_code ec;
			std::filesystem::create_directories(std::filesystem::path(diskPath).parent_path(), ec);
			if (WriteBlobAtomic(diskPath, blob))
				return true;
			logger::warn("Failed to save standalone shader to {}", Util::WStringToString(diskPath));
			return false;
		}
	}

	void ShaderCache::EnqueueStandaloneShaderCompile(
		std::wstring sourcePath,
		std::string entryPoint,
		std::vector<std::pair<const char*, const char*>> defines,
		StandaloneShaderClass shaderClass,
		StandaloneShaderReadyCallback onReady)
	{
		static constexpr std::array profiles{ "vs_5_0", "ps_5_0", "cs_5_0", "gs_5_0", "hs_5_0", "ds_5_0" };
		static_assert(profiles.size() == magic_enum::enum_count<StandaloneShaderClass>());
		const char* profile = profiles[std::to_underlying(shaderClass)];
		const std::filesystem::path srcPath{ sourcePath };
		const auto srcPathStr = Util::WStringToString(sourcePath);
		const bool useDiskCache = IsDiskCacheActive();
		const auto taskGeneration = compilationSet.standaloneGeneration.load(std::memory_order_acquire);
		const auto diskGeneration = compilationSet.generation.load(std::memory_order_acquire);
		auto compileKey = BuildStandaloneCompileKey(srcPath, entryPoint, profile, defines, useDiskCache);
		if (!compileKey)
			return;
		auto ownedDefines = std::move(compileKey->defines);
		const auto flags = compileKey->flags;
		const auto compileDigest = compileKey->compileDigest;
		const auto diskPath = std::move(compileKey->diskPath);
		const auto manifestKey = std::move(compileKey->manifestKey);
		const auto ciMs = GetCompileMs(manifestKey);
		LARGE_INTEGER enqueueTime{};
		uint64_t request;
		{
			std::scoped_lock lock(compilationSet.compilationMutex, standaloneMutex);
			if (taskGeneration != compilationSet.standaloneGeneration.load(std::memory_order_acquire))
				return;
			if (standaloneGeneration != taskGeneration) {
				standaloneGeneration = taskGeneration;
				standaloneTotalTasks = standaloneCompletedTasks = standaloneFailedTasks = 0;
				standaloneCompilations.clear();
				compilationSet.standalonePendingCount.store(0, std::memory_order_release);
			}
			request = ++standaloneTotalTasks;
			standaloneCompilations[manifestKey] = { request, ShaderCompilationTask::Status::Pending };
			QueryPerformanceCounter(&enqueueTime);
			compilationSet.TrackEnqueue(enqueueTime.QuadPart);
			compilationSet.estimate.standalone.emplace(request, Util::ShaderCompileEstimate::Job{ ciMs });
			compilationSet.standalonePendingCount.fetch_add(1, std::memory_order_release);
		}
		winrt::com_ptr<ID3D11Device> device;
		device.copy_from(globals::d3d::device);
		// Ranked ahead of every compile: the first pass only loads a cached blob or estimates the cost.
		compilationSet.EnqueueAux(INT_MAX, [this, srcPath, srcPathStr, entryPoint = std::move(entryPoint), ownedDefines = std::move(ownedDefines), profile, flags, useDiskCache, taskGeneration, diskGeneration, request, compileDigest, diskPath, manifestKey, enqueueTime, device = std::move(device), onReady = std::move(onReady), ranked = false, taskPriority = 0]() mutable -> std::optional<int> {
			if (taskGeneration != compilationSet.standaloneGeneration.load(std::memory_order_acquire))
				return std::nullopt;
			winrt::com_ptr<ID3D11DeviceChild> shader;
			winrt::com_ptr<ID3DBlob> bytecode;
			std::string error;
			const auto createShader = [&](const winrt::com_ptr<ID3DBlob>& blob) {
				const HRESULT result = Util::CreateShader(device.get(), blob.get(), profile, shader.put());
				if (FAILED(result)) {
					error = std::format("CreateShader failed: 0x{:08X}", static_cast<uint32_t>(result));
				} else {
					bytecode = blob;
					Util::SetResourceName(shader.get(), "%s::%s", srcPathStr.c_str(), entryPoint.c_str());
				}
			};
			try {
				if (!device || !std::filesystem::exists(srcPath)) {
					error = !device ? "Direct3D device unavailable" : "Shader source does not exist";
				} else {
					if (!ranked) {
						const auto digest = useDiskCache ? ComputeStandaloneDigest(srcPath, compileDigest, *this) : std::nullopt;
						if (digest) {
							if (const auto cached = ReadCachedStandaloneBlob(diskPath, manifestKey, *digest, *this)) {
								createShader(cached);
								if (shader)
									++compilationSet.diskHitTasks;
							}
						}
						if (!shader) {
							ranked = true;
							taskPriority = Util::ShaderCostEstimate::Priority(PreprocessStandalone(srcPath, ToMacros(ownedDefines).data()), entryPoint);
							if (taskGeneration != compilationSet.standaloneGeneration.load(std::memory_order_acquire))
								return std::nullopt;
							return taskPriority;
						}
					}
					if (!shader) {
						LARGE_INTEGER start{};
						QueryPerformanceCounter(&start);
						const double queueWaitMs = static_cast<double>(start.QuadPart - enqueueTime.QuadPart) * 1000.0 / compilationSet.frequency.QuadPart;
						// Taken next to the compile: the source can change while the task is queued.
						const auto digest = useDiskCache ? ComputeStandaloneDigest(srcPath, compileDigest, *this) : std::nullopt;
						winrt::com_ptr<ID3DBlob> shaderBlob;
						winrt::com_ptr<ID3DBlob> errorBlob;
						std::optional<Util::ContentHash::Hash128> compileKey;
						const HRESULT result = CompileStandaloneSource(srcPath, ownedDefines, entryPoint.c_str(), profile, flags, *this, shaderBlob, errorBlob, compileKey,
							[&] { compilationSet.MarkPhaseStarted(request, taskGeneration); });
						LARGE_INTEGER end{};
						QueryPerformanceCounter(&end);
						const double elapsedMs = static_cast<double>(end.QuadPart - start.QuadPart) * 1000.0 / compilationSet.frequency.QuadPart;
						std::error_code ec;
						const uintmax_t sourceBytes = std::filesystem::file_size(srcPath, ec);
						const std::string taskKey = std::format("{}:{}", srcPathStr, entryPoint);
						logger::debug("[ShaderTiming] {:.0f}ms | queue_wait={:.0f}ms | defines={} | src={}B | prio={} | tid={} | {}",
							elapsedMs, queueWaitMs, ownedDefines.size(), ec ? 0 : sourceBytes, taskPriority, GetCurrentThreadId(), taskKey);
						compilationSet.RecordStandaloneTaskTiming(taskGeneration, { taskKey, elapsedMs, queueWaitMs, taskPriority,
																					  static_cast<int>(ownedDefines.size()), ec ? 0 : sourceBytes, GetCurrentThreadId(), start.QuadPart });
						if (FAILED(result)) {
							error = errorBlob ? std::string{ static_cast<const char*>(errorBlob->GetBufferPointer()), errorBlob->GetBufferSize() } : std::format("D3DCompileFromFile failed: 0x{:08X}", static_cast<uint32_t>(result));
						} else {
							Util::LogShaderCompileWarnings(errorBlob.get(), srcPathStr);
							createShader(shaderBlob);
							if (shader && useDiskCache && IsDiskCacheActive()) {
								std::scoped_lock lock(compilationSet.compilationMutex);
								if (!IsGenerationStale(diskGeneration) && taskGeneration == compilationSet.standaloneGeneration.load(std::memory_order_acquire)) {
									if (WriteStandaloneBlob(diskPath, shaderBlob.get()) && digest) {
										RecordDigestAndMaybeFlush(GetShaderCacheManifest(), manifestKey, *digest, shaderBlob.get());
										if (compileKey)
											GetShaderCacheManifest().SetContentKey(manifestKey, compileKey->ToHex());
									}
								}
							}
						}
					}
				}
			} catch (const std::exception& e) {
				error = e.what();
			}
			if (taskGeneration != compilationSet.standaloneGeneration.load(std::memory_order_acquire))
				return std::nullopt;
			const bool succeeded = static_cast<bool>(shader);
			if (!succeeded) {
				logger::warn("Standalone {} shader compilation failed for {}:{}:\n{}", profile, srcPathStr, entryPoint, error);
				RecordCompileFailure(manifestKey, srcPathStr, error);
			}
			onReady(shader.detach(), bytecode.get());
			bool batchComplete;
			{
				std::scoped_lock lock(standaloneMutex);
				if (taskGeneration != compilationSet.standaloneGeneration.load(std::memory_order_acquire) || standaloneGeneration != taskGeneration)
					return std::nullopt;
				if (succeeded)
					++standaloneCompletedTasks;
				else
					++standaloneFailedTasks;
				if (const auto it = standaloneCompilations.find(manifestKey); it != standaloneCompilations.end() && it->second.request == request)
					it->second.status = succeeded ? ShaderCompilationTask::Status::Completed : ShaderCompilationTask::Status::Failed;
				batchComplete = standaloneCompletedTasks + standaloneFailedTasks == standaloneTotalTasks;
			}
			compilationSet.FinishStandaloneTask(taskGeneration, request);
			if (batchComplete && useDiskCache && IsDiskCacheActive()) {
				std::scoped_lock lock(compilationSet.compilationMutex);
				if (!IsGenerationStale(diskGeneration))
					GetShaderCacheManifest().Save();
			}
			return std::nullopt;
		});
	}

	winrt::com_ptr<ID3DBlob> ShaderCache::CompileStandaloneBlobCached(
		const wchar_t* filePath,
		const std::vector<std::pair<const char*, const char*>>& defines,
		const char* profile,
		const char* entryPoint)
	{
		const std::filesystem::path srcPath{ filePath };
		const std::string srcPathStr = Util::WStringToString(filePath);
		const bool useDiskCache = IsDiskCacheActive();
		const auto diskGeneration = compilationSet.generation.load(std::memory_order_acquire);
		auto key = BuildStandaloneCompileKey(srcPath, entryPoint, profile, defines, useDiskCache);
		if (!key)
			return nullptr;
		if (!std::filesystem::exists(srcPath)) {
			logger::error("Failed to compile shader; {} does not exist", srcPathStr);
			return nullptr;
		}

		const auto digest = useDiskCache ? ComputeStandaloneDigest(srcPath, key->compileDigest, *this) : std::nullopt;
		if (digest) {
			if (auto cached = ReadCachedStandaloneBlob(key->diskPath, key->manifestKey, *digest, *this))
				return cached;
		}

		winrt::com_ptr<ID3DBlob> shaderBlob;
		winrt::com_ptr<ID3DBlob> shaderErrors;
		std::optional<Util::ContentHash::Hash128> compileKey;
		bool compiledFromSource = false;
		const double compileStart = Util::GetNowSecs();
		const HRESULT compiled = CompileStandaloneSource(srcPath, key->defines, entryPoint, profile, key->flags, *this, shaderBlob, shaderErrors, compileKey, [&] { compiledFromSource = true; });
		if (compiledFromSource) {
			std::scoped_lock lock(startupCompilesMutex);
			if (!startupCompilesReported)
				startupCompiles.push_back({ std::format("{}:{}", srcPathStr, entryPoint), Util::GetNowSecs() - compileStart });
		}
		if (FAILED(compiled)) {
			logger::warn("Shader compilation failed:\n\n{}", shaderErrors ? std::string_view(static_cast<const char*>(shaderErrors->GetBufferPointer()), shaderErrors->GetBufferSize()) : std::string_view("Unknown error"));
			return nullptr;
		}
		Util::LogShaderCompileWarnings(shaderErrors.get(), srcPathStr);

		if (useDiskCache && digest && IsDiskCacheActive()) {
			std::scoped_lock lock(compilationSet.compilationMutex);
			if (!IsGenerationStale(diskGeneration) && WriteStandaloneBlob(key->diskPath, shaderBlob.get())) {
				auto& manifest = GetShaderCacheManifest();
				RecordBlobDigest(manifest, key->manifestKey, *digest, shaderBlob.get());
				if (compileKey)
					manifest.SetContentKey(key->manifestKey, compileKey->ToHex());
				manifest.Save();
			}
		}
		return shaderBlob;
	}

	void ShaderCache::ReportStartupCompiles()
	{
		if (startupCompilesReported.exchange(true))
			return;
		const auto compiles = GetStartupCompiles();
		if (compiles.empty())
			return;
		double seconds = 0.0;
		std::string shaders;
		for (const auto& compile : compiles) {
			seconds += compile.seconds;
			shaders += std::format("\n  {:.2f} s {}", compile.seconds, compile.shader);
		}
		logger::warn("{} shader compiles outside the queue held up the first frame for {:.1f} s:{}", compiles.size(), seconds, shaders);
	}

	std::vector<ShaderCache::StartupCompile> ShaderCache::GetStartupCompiles()
	{
		std::scoped_lock lock(startupCompilesMutex);
		auto compiles = startupCompiles;
		std::ranges::sort(compiles, std::ranges::greater{}, &StartupCompile::seconds);
		return compiles;
	}

	void ShaderCache::EnqueueComputeShaderCompile(
		std::wstring sourcePath,
		std::string entryPoint,
		std::vector<std::pair<const char*, const char*>> defines,
		ComputeShaderReadyCallback onReady)
	{
		EnqueueStandaloneShaderCompile(std::move(sourcePath), std::move(entryPoint), std::move(defines),
			StandaloneShaderClass::Compute,
			[onReady = std::move(onReady)](ID3D11DeviceChild* shader, ID3DBlob*) {
				onReady(static_cast<ID3D11ComputeShader*>(shader));
			});
	}

	void ShaderCache::ClearStandaloneComputeCache(std::wstring_view relativeDir)
	{
		// Same bar as PruneOrphanedShaderCacheEntries: never delete outside Data/ShaderCache.
		if (relativeDir.empty() || relativeDir.find(L"..") != std::wstring_view::npos ||
			std::filesystem::path(relativeDir).is_absolute()) {
			logger::error("Refusing to clear standalone shader cache for unsafe path {}",
				Util::WStringToString(std::wstring(relativeDir)));
			return;
		}

		std::error_code ec;
		std::filesystem::remove_all(std::filesystem::path(L"Data/ShaderCache") / relativeDir, ec);
		if (ec) {
			logger::warn("Failed to remove standalone shader cache dir {}: {}",
				Util::WStringToString(std::wstring(relativeDir)), ec.message());
		}

		// Trailing slash so this can't false-positive-match a differently-named
		// sibling directory (e.g. "PostProcessing/DoF" vs "PostProcessing/DoFExtra").
		const std::string prefix = Util::WStringToString(std::wstring(relativeDir)) + "/";
		GetPrecompiledCache().ExcludeDirectory(prefix);
		{
			std::scoped_lock lock(standaloneMutex);
			for (auto it = standaloneCompilations.begin(); it != standaloneCompilations.end();) {
				if (it->first.starts_with(prefix))
					it = standaloneCompilations.erase(it);
				else
					++it;
			}
		}
		GetShaderCacheManifest().PruneIf([&prefix](const std::string& key) { return key.starts_with(prefix); });
		GetShaderCacheManifest().Save();
	}

	bool ShaderCache::IsDiskCache() const
	{
		return isDiskCache.load(std::memory_order_relaxed);
	}

	void ShaderCache::SetDiskCache(bool value)
	{
		const bool wasEnabled = isDiskCache.exchange(value, std::memory_order_relaxed);
		if (value && !wasEnabled && menuLoaded)
			ValidateDiskCache();
	}

	bool ShaderCache::IsDebugCompile()
	{
		return globals::state->IsDeveloperMode() || RenderDoc::IsLoaded();
	}

	bool ShaderCache::IsSkipUnchangedShaders() const
	{
		return isSkipUnchangedShaders;
	}

	void ShaderCache::SetSkipUnchangedShaders(bool value)
	{
		isSkipUnchangedShaders = value;
	}

	int32_t ShaderCache::GetCompilationThreadLimit() const
	{
		static const auto logicalProcessors = static_cast<int32_t>(std::thread::hardware_concurrency());
		return Util::GetCompileThreadLimit(backgroundCompilation ? backgroundCompilationThreadCount : compilationThreadCount, logicalProcessors, !inputLoaded);
	}

	void ShaderCache::OnInputLoaded()
	{
		{
			std::scoped_lock lock{ compilationSet.compilationMutex };
			inputLoaded = true;
		}
		compilationSet.conditionVariable.notify_one();
		logger::debug("Input loaded, shader compile limit is now {}", GetCompilationThreadLimit());
	}

	void ShaderCache::SetBackgroundCompilation(bool value)
	{
		{
			// Serialize with WaitTake's predicate check and transition into wait.
			std::scoped_lock lock{ compilationSet.compilationMutex };
			backgroundCompilation = value;
			if (value) {
				for (auto it = compilationSet.availableTasks.begin(); it != compilationSet.availableTasks.end();) {
					if (!it->IsPrecompile()) {
						++it;
						continue;
					}
					--compilationSet.totalTasks;
					compilationSet.estimate.matrix.erase(it->GetId());
					it = compilationSet.availableTasks.erase(it);
				}
				if (compilationSet.totalTasks != 0 &&
					compilationSet.completedTasks + compilationSet.failedTasks >= compilationSet.totalTasks &&
					compilationSet.standalonePendingCount.load(std::memory_order_acquire) == 0 &&
					compilationSet.completionTime.load(std::memory_order_relaxed) == 0) {
					LARGE_INTEGER now;
					QueryPerformanceCounter(&now);
					compilationSet.completionTime.store(now.QuadPart, std::memory_order_relaxed);
				}
			}
		}
		compilationSet.conditionVariable.notify_one();
	}

	static const std::filesystem::path& DiskCachePath()
	{
		static const std::filesystem::path path{ L"Data/ShaderCache" };
		return path;
	}

	static const std::filesystem::path& PreviousDiskCachePath()
	{
		static const std::filesystem::path path{ L"Data/ShaderCache.Previous" };
		return path;
	}

	static const std::filesystem::path& SwapDiskCachePath()
	{
		static const std::filesystem::path path{ L"Data/ShaderCache.Swap" };
		return path;
	}

	/// Info.ini presence is the "this is a real cache" marker for both slots.
	static bool HasDiskCacheInfo(const std::filesystem::path& cachePath)
	{
		std::error_code ec;
		const bool exists = std::filesystem::exists(cachePath / L"Info.ini", ec);
		return exists && !ec;
	}

	static bool LoadDiskCacheInfo(const std::filesystem::path& cachePath, CSimpleIniA& ini)
	{
		ini.SetUnicode();
		return ini.LoadFile((cachePath / L"Info.ini").c_str()) >= 0;
	}

	static bool RemoveCachePath(const std::filesystem::path& path, std::string_view label)
	{
		std::error_code ec;
		std::filesystem::remove_all(path, ec);
		if (ec) {
			logger::error("Failed to remove {} shader cache path {}: {}", label, Util::WStringToString(path.wstring()), ec.message());
			return false;
		}
		return true;
	}

	static std::vector<Util::CacheInvalidation::FeatureState> GetCurrentFeatureStates()
	{
		std::vector<Util::CacheInvalidation::FeatureState> featureStates;
		for (auto* feature : Feature::GetFeatureList()) {
			// Only a non-empty failedLoadedMessage is a genuine load failure; !loaded
			// alone also covers ordinary and environment-gated disables.
			featureStates.push_back({ feature->GetShortName(), feature->GetDisplayName(), feature->loaded,
				feature->version, std::string(feature->GetShaderDefineName()),
				!feature->loaded && !feature->failedLoadedMessage.empty() });
		}
		return featureStates;
	}

	/// Compare a cache manifest (active or rollback slot) against the current runtime state.
	static std::vector<Util::CacheInvalidation::CacheMismatch> ClassifyCacheInfo(const CSimpleIniA& ini,
		const std::vector<Util::CacheInvalidation::FeatureState>& featureStates)
	{
		std::optional<std::string> cachedPluginVersion;
		if (auto pluginVersion = ini.GetValue("Cache", "PluginVersion"))
			cachedPluginVersion = pluginVersion;

		std::map<std::string, Util::CacheInvalidation::CacheIniEntry> cacheEntries;
		for (const auto& featureState : featureStates) {
			Util::CacheInvalidation::CacheIniEntry entry;
			entry.enabled = ini.GetBoolValue(featureState.shortName.c_str(), "Enabled", false);
			if (auto version = ini.GetValue(featureState.shortName.c_str(), "Version"))
				entry.version = version;
			cacheEntries[featureState.shortName] = entry;
		}
		return Util::CacheInvalidation::ClassifyMismatches(
			Plugin::VERSION.string(), cachedPluginVersion, featureStates, cacheEntries);
	}

	static std::vector<std::string> GetDefinesForMismatches(
		const std::vector<Util::CacheInvalidation::CacheMismatch>& mismatches,
		const std::vector<Util::CacheInvalidation::FeatureState>& featureStates,
		Util::CacheInvalidation::CacheMismatch::Kind kind)
	{
		std::vector<std::string> defines;
		for (const auto& mismatch : mismatches) {
			if (mismatch.kind != kind)
				continue;
			const auto stateIt = std::ranges::find_if(featureStates,
				[&](const Util::CacheInvalidation::FeatureState& featureState) {
					return featureState.shortName == mismatch.shortName;
				});
			if (stateIt != featureStates.end())
				defines.push_back(stateIt->define);
		}
		return defines;
	}

	using Util::CacheInvalidation::OnlyEnabledFlips;

	// Thin runtime wrapper: real logic in Utils/CacheInvalidation.h (unit-tested).
	static bool HasMissingOrFailedFeature(const std::vector<Util::CacheInvalidation::CacheMismatch>& mismatches)
	{
		return Util::CacheInvalidation::HasFailedFeature(mismatches);
	}

	// The rollback slot's on-disk presence is the one filesystem check this
	// can't do without ShaderCache's path helpers, so it's evaluated here and
	// passed in rather than the callee reaching for PreviousDiskCachePath() itself.
	static bool SetPreviousCacheRestoreCandidate(
		std::vector<Util::CacheInvalidation::CacheMismatch> mismatches,
		std::vector<Util::CacheInvalidation::CacheMismatch>& previousCacheMismatches)
	{
		bool available = false;
		return Util::CacheInvalidation::TrySetRestoreCandidate(std::move(mismatches),
			HasDiskCacheInfo(PreviousDiskCachePath()),
			available, previousCacheMismatches);
	}

	// Empty when the rollback slot is missing, unreadable or not restorable for the current setup.
	static std::vector<Util::CacheInvalidation::CacheMismatch> ReadPreviousRestoreCandidate()
	{
		if (!HasDiskCacheInfo(PreviousDiskCachePath()))
			return {};

		CSimpleIniA ini;
		if (!LoadDiskCacheInfo(PreviousDiskCachePath(), ini)) {
			logger::warn("Previous shader cache exists but its cache info could not be read");
			return {};
		}

		auto mismatches = ClassifyCacheInfo(ini, GetCurrentFeatureStates());
		if (mismatches.empty())
			return {};

		// Restore is only offered across pure toggle flips: a plugin/feature version
		// change makes the rollback blobs stale, and a missing feature can't re-enable.
		if (!OnlyEnabledFlips(mismatches)) {
			logger::info("Previous shader cache is not offered for restore because versions changed");
			return {};
		}
		if (HasMissingOrFailedFeature(mismatches)) {
			logger::info("Previous shader cache is not offered for restore because a cached feature is missing or failed to load");
			return {};
		}

		std::optional<std::string> previousCompileFlags;
		if (auto compileFlags = ini.GetValue("Cache", "CompileFlags"))
			previousCompileFlags = compileFlags;
		const auto previousFlagsCheck = Util::CacheInvalidation::CheckCompileFlags(previousCompileFlags, GetCurrentCompileFlagsTag());
		if (previousFlagsCheck == Util::CacheInvalidation::CompileFlagsCheck::Mismatch ||
			previousFlagsCheck == Util::CacheInvalidation::CompileFlagsCheck::Unestablished) {
			logger::info("Previous shader cache is not offered for restore because its compile flags differ or are unknown");
			return {};
		}
		return mismatches;
	}

	// Thin runtime wrapper: real logic in Utils/CacheInvalidation.h (unit-tested).
	// outDestructive is set when the active cache was left partially deleted --
	// the caller must wipe it outright rather than rotate it into the rollback slot.
	static bool PartialInvalidation(const std::vector<std::string>& defines, bool& outDestructive)
	{
		size_t deleted = 0, kept = 0;
		const bool ok = Util::CacheInvalidation::TryPartialInvalidation(
			DiskCachePath(), L"Data/Shaders", defines, &deleted, &kept, &outDestructive);
		if (ok)
			logger::info("Partial disk cache invalidation: deleted {} shader dirs, kept {}", deleted, kept);
		else if (outDestructive)
			logger::warn("Partial disk cache invalidation failed mid-delete: active cache is now inconsistent, wiping outright");
		else
			logger::warn("Partial disk cache invalidation unavailable, falling back to full wipe");
		return ok;
	}

	static bool RemoveActiveCachePath(bool a_keepContentStore)
	{
		if (!a_keepContentStore)
			return RemoveCachePath(DiskCachePath(), "active");
		std::error_code ec;
		if (!std::filesystem::exists(DiskCachePath(), ec))
			return true;
		if (!Util::CacheInvalidation::RemoveAllExceptContentStore(DiskCachePath(), ec)) {
			logger::error("Failed to remove active shader cache contents: {}", ec.message());
			return false;
		}
		return true;
	}

	void ShaderCache::DeleteActiveDiskCache()
	{
		std::scoped_lock lock{ compilationSet.compilationMutex };
		if (RemoveActiveCachePath(true))
			logger::info("Deleted active disk cache");
	}

	void ShaderCache::DeleteDiskCacheFiles(bool a_keepContentStore)
	{
		std::scoped_lock lock{ compilationSet.compilationMutex };
		const bool removedActive = RemoveActiveCachePath(a_keepContentStore);
		const bool removedPrevious = RemoveCachePath(PreviousDiskCachePath(), "previous");
		const bool removedSwap = RemoveCachePath(SwapDiskCachePath(), "temporary");
		if (removedActive && removedPrevious && removedSwap)
			logger::info("Deleted disk cache and rollback cache");
	}

	// Main-thread-only: also resets the boot-mismatch/rollback UI state, which the
	// menu reads unsynchronized (the file-watcher thread calls DeleteDiskCacheFiles()).
	void ShaderCache::DeleteDiskCache()
	{
		GetPrecompiledCache().ExcludeAll();
		DeleteDiskCacheFiles(false);

		{
			std::lock_guard lock{ mismatchesMutex };
			diskCacheHeld = false;
			featureSetChanged = false;
			featureSetRevertPending = false;
			featureSetCacheBackedUp = false;
			previousDiskCacheAvailable = false;
			cacheMismatches.clear();
			previousCacheMismatches.clear();
		}
		heldMismatchDefines.clear();
	}

	bool ShaderCache::BackupActiveDiskCache()
	{
		std::scoped_lock lock{ compilationSet.compilationMutex };
		if (!HasDiskCacheInfo(DiskCachePath())) {
			logger::warn("Cannot back up shader cache: active cache info is missing");
			return false;
		}

		std::string error;
		const bool backedUp = Util::CacheInvalidation::BackupCacheDirectory(
			DiskCachePath(), PreviousDiskCachePath(), SwapDiskCachePath(), &error);
		if (!backedUp)
			logger::warn("Failed to back up shader cache: {}", error);
		else
			logger::info("Saved previous shader cache for feature rollback");
		RefreshPreviousDiskCacheInfo();
		return backedUp;
	}

	void ShaderCache::RefreshPreviousDiskCacheInfo(std::optional<std::vector<CacheMismatch>> a_retained)
	{
		ResetPreviousManifest();
		auto mismatches = ReadPreviousRestoreCandidate();
		bool available = !mismatches.empty();
		if (!available && a_retained && SetPreviousCacheRestoreCandidate(std::move(*a_retained), mismatches)) {
			available = true;
			logger::info("Previous shader cache restore retained from feature-change backup");
		}

		std::lock_guard lock{ mismatchesMutex };
		previousCacheMismatches = std::move(mismatches);
		previousDiskCacheAvailable = available;
	}

	void ShaderCache::ValidateDiskCache()
	{
		if (!IsDiskCache())
			return;

		CSimpleIniA ini;
		ini.SetUnicode();
		const bool cacheInfoLoaded = ini.LoadFile((DiskCachePath() / L"Info.ini").c_str()) >= 0;
		requireDigestForReuse = ini.GetBoolValue("Cache", "RequireDigestForReuse", false);
		{
			std::lock_guard lock{ mismatchesMutex };
			cacheMismatches.clear();
			previousCacheMismatches.clear();
			diskCacheHeld = false;
			featureSetChanged = false;
			featureSetRevertPending = false;
			featureSetCacheBackedUp = false;
			previousDiskCacheAvailable = false;
		}
		heldMismatchDefines.clear();

		RefreshPreviousDiskCacheInfo();

		std::error_code ec;
		if (!cacheInfoLoaded && GetPrecompiledCache().Available() &&
			(!std::filesystem::exists(DiskCachePath(), ec) || std::filesystem::is_empty(DiskCachePath(), ec)) && !ec) {
			wrongRuntimeCache = Util::CacheInvalidation::CacheRuntime::Unknown;
			g_addedFeatureDefines.store(nullptr);
			WriteDiskCacheInfo();
			logger::info("Using disk cache with installed precompiled shaders");
			return;
		}

		{
			std::optional<std::string> recordedRuntime;
			if (auto runtime = ini.GetValue("Cache", "Runtime"))
				recordedRuntime = runtime;
			std::optional<bool> vrFeatureEnabled;
			if (ini.GetValue("VR", "Enabled"))
				vrFeatureEnabled = ini.GetBoolValue("VR", "Enabled", false);
			const auto cacheRuntime = cacheInfoLoaded ?
			                              Util::CacheInvalidation::DetectCacheRuntime(recordedRuntime, vrFeatureEnabled) :
			                              Util::CacheInvalidation::CacheRuntime::Unknown;
			const bool mismatch = Util::CacheInvalidation::IsCacheRuntimeMismatch(cacheRuntime, globals::game::isVR);
			wrongRuntimeCache = mismatch ? cacheRuntime : Util::CacheInvalidation::CacheRuntime::Unknown;
			if (mismatch)
				requireDigestForReuse = true;
			if (mismatch)
				logger::warn("Disk cache was built for {} but this is a {} install; its shaders cannot be reused and will recompile. Install the {} shader cache",
					cacheRuntime == Util::CacheInvalidation::CacheRuntime::VR ? "VR" : "SE/AE",
					globals::game::isVR ? "VR" : "SE/AE",
					globals::game::isVR ? "VR" : "SE/AE");
		}

		std::optional<std::string> cachedCompileFlags;
		if (auto compileFlags = ini.GetValue("Cache", "CompileFlags"))
			cachedCompileFlags = compileFlags;
		const auto currentCompileFlags = GetCurrentCompileFlagsTag();
		const auto compileFlagsCheck = Util::CacheInvalidation::CheckCompileFlags(cachedCompileFlags, currentCompileFlags);
		if (compileFlagsCheck == Util::CacheInvalidation::CompileFlagsCheck::Mismatch ||
			compileFlagsCheck == Util::CacheInvalidation::CompileFlagsCheck::Unestablished) {
			logger::info("Disk cache compile flags changed or unknown ({} -> {}); rebuilding", cachedCompileFlags.value_or("none"), currentCompileFlags);
			DeleteActiveDiskCache();
			return;
		}
		const bool adoptCompileFlags = compileFlagsCheck == Util::CacheInvalidation::CompileFlagsCheck::Adopt;

		std::optional<std::string> cachedPluginVersion;
		if (auto pluginVersion = ini.GetValue("Cache", "PluginVersion"))
			cachedPluginVersion = pluginVersion;

		std::vector<Util::CacheInvalidation::FeatureState> featureStates;
		std::map<std::string, Util::CacheInvalidation::CacheIniEntry> cacheEntries;
		// A prior settings save may have recorded, per feature, the enabled state
		// it was about to persist (MarkExpectedFeatureFlip). If a feature's actual
		// loaded state this boot matches what was recorded, its flip was already
		// confirmed by the user and doesn't need to hold for input below.
		std::map<std::string, bool> expectedEnabledMatches;
		auto addedDefines = std::make_shared<FeatureDefines>();
		for (auto* feature : Feature::GetFeatureList()) {
			const auto shortName = feature->GetShortName();
			featureStates.push_back({ shortName, feature->GetDisplayName(), feature->loaded,
				feature->version, std::string(feature->GetShaderDefineName()),
				!feature->loaded && !feature->failedLoadedMessage.empty() });
			Util::CacheInvalidation::CacheIniEntry entry;
			entry.enabled = ini.GetBoolValue(shortName.c_str(), "Enabled", false);
			if (feature->loaded && !entry.enabled && !feature->GetShaderDefineName().empty()) {
				addedDefines->emplace(feature->GetShaderDefineName());
				for (const auto& option : feature->GetShaderDefineOptions())
					addedDefines->emplace(option.first);
			}
			if (auto v = ini.GetValue(shortName.c_str(), "Version"))
				entry.version = v;
			cacheEntries[shortName] = entry;
			if (ini.GetValue(shortName.c_str(), "ExpectedEnabled"))
				expectedEnabledMatches[shortName] = ini.GetBoolValue(shortName.c_str(), "ExpectedEnabled", false) == feature->loaded;
		}

		{
			std::lock_guard lock{ mismatchesMutex };
			cacheMismatches = Util::CacheInvalidation::ClassifyMismatches(
				Plugin::VERSION.string(), cachedPluginVersion, featureStates, cacheEntries);
		}

		g_addedFeatureDefines.store(addedDefines->empty() ? nullptr : std::move(addedDefines));

		// Defines of mismatched features, for partial invalidation or the held accept path.
		heldMismatchDefines = GetDefinesForMismatches(cacheMismatches, featureStates, CacheMismatch::Kind::EnabledFlip);

		if (cacheMismatches.empty()) {
			if (adoptCompileFlags)
				WriteDiskCacheInfo();
			logger::info("Using disk cache");
			return;
		}

		for (const auto& mismatch : cacheMismatches)
			logger::info("Disk cache mismatch: {} - {}", mismatch.feature, mismatch.detail);

		// Version mismatches = expected update path (rebuild silently). A flip set
		// already confirmed via a settings save auto-resolves in place; otherwise
		// rotate the old cache into the rollback slot and build a fresh one.
		if (OnlyEnabledFlips(cacheMismatches)) {
			// A missing/failed feature is a broken install, not a chosen setup: hold the
			// cache untouched so a fixed install revalidates it with no recompile.
			if (HasMissingOrFailedFeature(cacheMismatches)) {
				{
					std::lock_guard lock{ mismatchesMutex };
					diskCacheHeld = true;
				}
				logger::warn("Disk cache HELD (not deleted): a previously cached feature is missing or failed to load; compiling memory-only this session");
				return;
			}

			// An unconfirmed flip needs a rollback snapshot before active blobs can be replaced.
			const bool allExpected = std::ranges::all_of(cacheMismatches, [&](const CacheMismatch& m) {
				auto it = expectedEnabledMatches.find(m.shortName);
				return it != expectedEnabledMatches.end() && it->second;
			});
			if (allExpected) {
				requireDigestForReuse = true;
				WriteDiskCacheInfo();  // also drops any now-consumed ExpectedEnabled markers
				heldMismatchDefines.clear();
				{
					std::lock_guard lock{ mismatchesMutex };
					cacheMismatches.clear();
				}
				logger::info("Disk cache mismatch matches a settings save from last session; auto-resolving");
				return;
			}

			if (BackupActiveDiskCache()) {
				requireDigestForReuse = true;
				bool previousRestoreAvailable;
				{
					std::lock_guard lock{ mismatchesMutex };
					featureSetChanged = true;
					featureSetCacheBackedUp = true;
					previousRestoreAvailable = SetPreviousCacheRestoreCandidate(cacheMismatches, previousCacheMismatches);
					if (previousRestoreAvailable)
						previousDiskCacheAvailable = true;
				}
				WriteDiskCacheInfo();
				if (previousRestoreAvailable) {
					logger::info("Feature set changed: revalidating disk cache; previous cache is available for restore");
				} else {
					logger::info("Feature set changed: revalidating disk cache; previous cache was saved but is not currently available for restore");
				}
			} else {
				// Backup failure falls back to the plain hold so the user keeps the
				// match or rebuild choice; never mutate a cache we could not save.
				{
					std::lock_guard lock{ mismatchesMutex };
					diskCacheHeld = true;
					featureSetCacheBackedUp = false;
				}
				logger::warn("Feature set changed but previous cache backup failed; preserving the active cache and compiling memory-only");
			}
			return;
		}

		// Blobs revalidate against their content digest, so version bumps and toggles recompile only what
		// changed; with no manifest nothing can be revalidated, so wipe.
		if (Util::CacheInvalidation::AreMismatchesDigestResolvable(cacheMismatches) && !GetShaderCacheManifest().Empty()) {
			logger::info("Plugin or feature versions changed; keeping disk cache and revalidating each shader by content digest");
			requireDigestForReuse = true;
			WriteDiskCacheInfo();
			PruneOrphanedShaderCacheEntries();
		} else {
			DeleteActiveDiskCache();
		}
	}

	void ShaderCache::CommitFeatureSetChange()
	{
		if (!featureSetChanged)
			return;

		const bool committedFeatureSetBackup = featureSetCacheBackedUp;
		std::vector<CacheMismatch> committedPreviousCacheMismatches;
		if (committedFeatureSetBackup) {
			std::lock_guard lock{ mismatchesMutex };
			committedPreviousCacheMismatches = cacheMismatches;
		}

		[[maybe_unused]] bool commitInvalidationDestructive = false;
		if (!featureSetCacheBackedUp && !PartialInvalidation(heldMismatchDefines, commitInvalidationDestructive))
			DeleteActiveDiskCache();

		heldMismatchDefines.clear();
		WriteDiskCacheInfo();
		{
			std::lock_guard lock{ mismatchesMutex };
			diskCacheHeld = false;
			featureSetChanged = false;
			featureSetRevertPending = false;
			featureSetCacheBackedUp = false;
			cacheMismatches.clear();
		}
		RefreshPreviousDiskCacheInfo(committedFeatureSetBackup ? std::optional{ std::move(committedPreviousCacheMismatches) } : std::nullopt);
		logger::info("Feature set change committed: disk cache rebuilt for the current feature set");
	}

	bool ShaderCache::RestorePreviousDiskCache()
	{
		const bool hadPreviousRestoreCandidate = previousDiskCacheAvailable;
		std::vector<CacheMismatch> retainedPreviousCacheMismatches;
		{
			std::lock_guard lock{ mismatchesMutex };
			retainedPreviousCacheMismatches = previousCacheMismatches;
		}

		RefreshPreviousDiskCacheInfo(hadPreviousRestoreCandidate ? std::optional{ std::move(retainedPreviousCacheMismatches) } : std::nullopt);
		if (!previousDiskCacheAvailable) {
			logger::warn("Cannot restore previous shader cache: no compatible previous cache is available");
			return false;
		}
		if (!globals::state) {
			logger::warn("Cannot restore previous shader cache: state is not available");
			return false;
		}

		CSimpleIniA previousInfo;
		if (!LoadDiskCacheInfo(PreviousDiskCachePath(), previousInfo)) {
			logger::warn("Cannot restore previous shader cache: previous cache info could not be read");
			return false;
		}

		CancelCompilation();

		{
			// Standalone jobs may finish in memory; generation checks block their disk writes.
			std::scoped_lock lock{ compilationSet.compilationMutex };
			if (compilationSet.completedTasks + compilationSet.failedTasks < compilationSet.totalTasks) {
				logger::warn("Cannot restore previous shader cache while shader compilation is still running");
				return false;
			}
			std::string error;
			std::string warning;
			if (!Util::CacheInvalidation::RestoreCacheDirectory(
					DiskCachePath(), PreviousDiskCachePath(), SwapDiskCachePath(), &error, &warning)) {
				logger::warn("Failed to restore previous shader cache: {}", error);
				return false;
			}
			if (!warning.empty())
				logger::warn("Previous shader cache restored, but {}", warning);
		}

		// Match boot toggles to the restored cache so the next boot revalidates clean.
		for (auto* feature : Feature::GetFeatureList()) {
			const auto shortName = feature->GetShortName();
			const bool enabledInPreviousCache = previousInfo.GetBoolValue(shortName.c_str(), "Enabled", false);
			// The cache records a feature that cannot start as off; turning its toggle off would keep it off once it can
			const bool canStart = feature->loaded ||
			                      (feature->installed && feature->conflictMessage.empty() && feature->failedLoadedMessage.empty() &&
									  !Feature::IsFeatureReplaced(shortName, Feature::ReplacementState::Requested));
			if (enabledInPreviousCache || canStart)
				globals::state->SetFeatureDisabled(shortName, !enabledInPreviousCache);
		}
		globals::state->Save();

		heldMismatchDefines.clear();
		{
			std::lock_guard lock{ mismatchesMutex };
			featureSetChanged = false;
			featureSetRevertPending = true;
			featureSetCacheBackedUp = false;
			diskCacheHeld = false;
			cacheMismatches.clear();
		}
		RefreshPreviousDiskCacheInfo();
		logger::info("Previous shader cache restored: restart to load it");
		return true;
	}

	bool ShaderCache::DiscardPreviousDiskCache()
	{
		// A pending commit re-offers the backup it just took, and a pending restore needs it.
		if (featureSetChanged || featureSetRevertPending || diskCacheHeld)
			return false;

		bool removed;
		{
			std::scoped_lock lock{ compilationSet.compilationMutex };
			// The swap slot goes first so its failure leaves the rollback copy intact.
			removed = RemoveCachePath(SwapDiskCachePath(), "temporary") && RemoveCachePath(PreviousDiskCachePath(), "previous");
		}
		RefreshPreviousDiskCacheInfo();
		if (!removed)
			return false;
		logger::info("Previous shader cache discarded: keeping the current cache");
		return true;
	}

	void ShaderCache::AcceptCacheRebuild()
	{
		if (!diskCacheHeld)
			return;

		[[maybe_unused]] bool acceptInvalidationDestructive = false;
		if (!PartialInvalidation(heldMismatchDefines, acceptInvalidationDestructive))
			DeleteActiveDiskCache();

		heldMismatchDefines.clear();
		WriteDiskCacheInfo();
		{
			std::lock_guard lock{ mismatchesMutex };
			diskCacheHeld = false;
			featureSetChanged = false;
			featureSetRevertPending = false;
			featureSetCacheBackedUp = false;
			cacheMismatches.clear();
		}
		RefreshPreviousDiskCacheInfo();
		Clear();
		logger::info("Cache rebuild accepted: rebuilding disk cache for the current feature set");
	}

	void ShaderCache::WriteDiskCacheInfo()
	{
		if (!IsDiskCacheActive())
			return;

		// Shares compilationMutex with DeleteDiskCacheFiles() so the file-watcher
		// thread can't delete this directory mid-write.
		std::scoped_lock lock{ compilationSet.compilationMutex };
		std::error_code ec;
		std::filesystem::create_directories(DiskCachePath(), ec);
		if (ec) {
			logger::error("Failed to create shader cache folder: {}", ec.message());
			return;
		}

		CSimpleIniA ini;
		ini.SetUnicode();
		ini.SetValue("Cache", "PluginVersion", Plugin::VERSION.string().c_str());
		ini.SetValue("Cache", "CompileFlags", GetCurrentCompileFlagsTag().c_str());
		ini.SetBoolValue("Cache", "RequireDigestForReuse", requireDigestForReuse);
		ini.SetValue("Cache", "Runtime", globals::game::isVR ? "VR" : "SE");
		globals::state->WriteDiskCacheInfo(ini);
		if (ini.SaveFile((DiskCachePath() / L"Info.ini").c_str()) < 0) {
			logger::error("Failed to save disk cache info; the cache will be revalidated from scratch next boot");
			return;
		}
		logger::info("Saved disk cache info (plugin version: {})", Plugin::VERSION.string());
	}

	void ShaderCache::MarkExpectedFeatureFlip()
	{
		CSimpleIniA ini;
		ini.SetUnicode();
		ini.LoadFile(L"Data\\ShaderCache\\Info.ini");
		bool changed = false;
		for (auto* feature : Feature::GetFeatureList()) {
			const auto shortName = feature->GetShortName();
			const bool cachedEnabled = ini.GetBoolValue(shortName.c_str(), "Enabled", false);
			const bool nextEnabled = !globals::state->IsFeatureDisabled(shortName) && !Feature::IsFeatureReplaced(shortName, Feature::ReplacementState::Requested);
			if (nextEnabled != cachedEnabled) {
				ini.SetBoolValue(shortName.c_str(), "ExpectedEnabled", nextEnabled);
				changed = true;
			} else if (ini.GetValue(shortName.c_str(), "ExpectedEnabled")) {
				ini.Delete(shortName.c_str(), "ExpectedEnabled");
				changed = true;
			}
		}
		if (changed)
			ini.SaveFile(L"Data\\ShaderCache\\Info.ini");
	}

	/// True when an env var is set to a truthy value ("1" or "true", case-insensitive).
	static bool IsEnvVarTruthy(const char* a_name)
	{
		char buffer[16] = {};
		const DWORD len = GetEnvironmentVariableA(a_name, buffer, sizeof(buffer));
		if (len == 0 || len >= sizeof(buffer))
			return false;
		const std::string value = Util::ToLowerAscii(std::string_view(buffer, len));
		return value == "1" || value == "true";
	}

	ShaderCache::ShaderCache()
	{
		// Env var is available at process start, so it works even when the saved
		// menu setting loads after the first compile would begin (headless/CI). It
		// ORs with BackgroundShaderCompilationOnBoot (applied later in Menu::Load).
		if (IsEnvVarTruthy("OPENSHADERS_BACKGROUND_COMPILE")) {
			backgroundCompilation = true;
			logger::info("OPENSHADERS_BACKGROUND_COMPILE set; starting shaders in background compilation mode");
		}

		dependencyTracker = std::make_unique<ShaderFileDependencyTracker>();
		logger::debug("ShaderCache initialized: {} startup threads, {} background threads, {} pool threads",
			(int)compilationThreadCount, (int)backgroundCompilationThreadCount, (int)compilationPool.get_thread_count());
		// Management thread runs on a dedicated jthread, not in the compilation pool,
		// so it doesn't consume a pool slot that could be used for shader compilation.
		managementJthread = std::jthread([this](std::stop_token stoken) {
			ManageCompilationSet(stoken);
		});
	}

	bool ShaderCache::UseFileWatcher() const
	{
		return useFileWatcher;
	}

	void ShaderCache::SetFileWatcher(bool value)
	{
		auto oldValue = useFileWatcher;
		useFileWatcher = value;
		if (useFileWatcher && !oldValue)
			StartFileWatcher();
		else if (!useFileWatcher && oldValue)
			StopFileWatcher();
	}

	void ShaderCache::StartFileWatcher()
	{
		logger::debug("Starting FileWatcher");
		if (!fileWatcher) {
			fileWatcher = new efsw::FileWatcher();
			listener = new UpdateListener(dependencyTracker.get());
			// Add a folder to watch, and get the efsw::WatchID
			// Reporting the files and directories changes to the instance of the listener
			watchID = fileWatcher->addWatch("Data\\Shaders", listener, true);
			// Start watching asynchronously the directories
			fileWatcher->watch();
			std::string pathStr = "";
			for (auto path : fileWatcher->directories()) {
				pathStr += std::format("{}; ", path);
			}
			logger::debug("ShaderCache watching for changes in {}", pathStr);
			// Capture listener by value so the thread does not race with StopFileWatcher()
			// nulling this->listener before the thread has had a chance to start.
			auto* capturedListener = listener;
			capturedListener->fileWatcherThread = std::jthread([capturedListener]() {
				capturedListener->processQueue();
			});
		} else {
			logger::debug("ShaderCache already enabled");
		}
	}

	void ShaderCache::StopFileWatcher()
	{
		logger::debug("Stopping FileWatcher");
		// Set flag first so processQueue()'s loop condition becomes false before we join.
		useFileWatcher = false;
		if (fileWatcher) {
			fileWatcher->removeWatch(watchID);
			delete fileWatcher;
			fileWatcher = nullptr;
		}
		if (listener) {
			delete listener;
			listener = nullptr;
		}
	}

	bool ShaderCache::UpdateShaderModifiedTime(const std::string& a_type, boolean a_forceUpdate)
	{
		if (!UseFileWatcher())
			return false;
		// Validate the shader type
		if (a_type.empty() || !magic_enum::enum_cast<RE::BSShader::Type>(a_type, magic_enum::case_insensitive).has_value()) {
			return false;  // Invalid type
		}

		std::lock_guard lockGuard(modifiedMapMutex);

		// Check for force update
		if (a_forceUpdate) {
			// Set an artificial timestamp far in the future (100 years)
			auto futureTime = std::chrono::system_clock::now() + std::chrono::hours(24 * 365 * 100);
			modifiedShaderMap.insert_or_assign(a_type, futureTime);
			return true;
		}

		// Otherwise, update with the actual file time
		std::filesystem::path filePath{ SIE::SShaderCache::GetShaderPath(a_type) };
		std::error_code ec;
		const auto writeTime = std::filesystem::last_write_time(filePath, ec);
		if (!ec) {
			auto fileTime = std::chrono::clock_cast<std::chrono::system_clock>(writeTime);

			// Update only if timestamp has changed
			if (!modifiedShaderMap.contains(a_type) || modifiedShaderMap.at(a_type) != fileTime) {
				modifiedShaderMap.insert_or_assign(a_type, fileTime);
				return true;
			}
		}
		return false;
	}

	bool ShaderCache::ShaderModifiedSince(const std::string& a_type, std::chrono::system_clock::time_point a_current)
	{
		if (!UseFileWatcher())
			return false;
		// Validate the shader type
		if (a_type.empty() || !magic_enum::enum_cast<RE::BSShader::Type>(a_type, magic_enum::case_insensitive).has_value()) {
			return false;  // Invalid type
		}

		std::lock_guard lockGuard(modifiedMapMutex);

		// Check if the shader type exists in the map and if its modification time is newer than a_current
		return !modifiedShaderMap.empty() && modifiedShaderMap.contains(a_type) && modifiedShaderMap.at(a_type) > a_current;
	}

	bool ShaderCache::IsStaleCompile(ShaderClass shaderClass, const RE::BSShader& shader, uint32_t descriptor, uint64_t generation, const std::string& compiledKey) const
	{
		// After a clear, a compile is stale only if its defines changed: one with unchanged defines is the shader the
		// next request would build, and its published blob already stops CompilationSet::Add from queueing another.
		return compilationSet.LiveGeneration(shader.shaderType.get()) != generation &&
		       compiledKey != SIE::SShaderCache::GetShaderString(shaderClass, shader, descriptor, true);
	}

	RE::BSGraphics::VertexShader* ShaderCache::MakeAndAddVertexShader(const RE::BSShader& shader,
		uint32_t descriptor, std::optional<uint64_t> a_taskGeneration, InFlightCompile* a_inFlight)
	{
		const auto generation = compilationSet.LiveGeneration(shader.shaderType.get());
		std::string compiledKey;
		if (const auto shaderBlob =
				SShaderCache::CompileShader(ShaderClass::Vertex, shader, descriptor, IsDiskCacheActive(), dependencyTracker.get(), a_taskGeneration, &compiledKey, a_inFlight)) {
			// Skip D3D resource creation for an invalidated task; it would only be
			// discarded by the locked recheck below anyway.
			if (IsTaskStale(a_taskGeneration, shader.shaderType.get())) {
				return nullptr;
			}

			auto device = globals::d3d::device;

			auto newShader = SShaderCache::CreateVertexShader(*shaderBlob, shader,
				descriptor);

			const auto result = TaskSteps::Timed(TaskSteps::Step::DriverCreate, [&] {
				return device->CreateVertexShader(shaderBlob->GetBufferPointer(),
					newShader->byteCodeSize, nullptr, Util::AsReal(&newShader->shader));
			});
			if (FAILED(result)) {
				logger::error("Failed to create vertex shader {}::{:X}",
					magic_enum::enum_name(shader.shaderType.get()), descriptor);
				if (newShader->shader != nullptr) {
					newShader->shader->Release();
				}
			} else {
				auto paraboloidClip = TaskSteps::Timed(TaskSteps::Step::Compile, [&] { return CompileParaboloidClipShader(shader, descriptor); });
				std::lock_guard lockGuard(vertexShadersMutex);
				// Clear() takes this same mutex to wipe vertexShaders, so a mismatch here means
				// inserting now would resurrect state Clear() already removed.
				if (IsTaskStale(a_taskGeneration, shader.shaderType.get())) {
					logger::debug("Discarding stale-generation vertex shader {}::{:X} (task gen {}, current {})",
						magic_enum::enum_name(shader.shaderType.get()), descriptor, *a_taskGeneration,
						compilationSet.LiveGeneration(shader.shaderType.get()));
					newShader->shader->Release();
					return nullptr;
				}
				if (IsStaleCompile(ShaderClass::Vertex, shader, descriptor, generation, compiledKey)) {
					newShader->shader->Release();
					return nullptr;
				}
				shaderMapEpoch.fetch_add(1, std::memory_order_release);
				auto& entry = vertexShaders[static_cast<size_t>(shader.shaderType.get())][descriptor];
				if (entry && entry->shader)
					entry->shader->Release();
				entry = std::move(newShader);
				if (shader.shaderType.get() == RE::BSShader::Type::Utility)
					paraboloidClipShaders.insert_or_assign(descriptor, std::move(paraboloidClip));
				return entry.get();
			}
		}
		return nullptr;
	}

	RE::BSGraphics::PixelShader* ShaderCache::MakeAndAddPixelShader(const RE::BSShader& shader,
		uint32_t descriptor, std::optional<uint64_t> a_taskGeneration, InFlightCompile* a_inFlight)
	{
		const auto generation = compilationSet.LiveGeneration(shader.shaderType.get());
		std::string compiledKey;
		if (const auto shaderBlob =
				SShaderCache::CompileShader(ShaderClass::Pixel, shader, descriptor, IsDiskCacheActive(), dependencyTracker.get(), a_taskGeneration, &compiledKey, a_inFlight)) {
			// Skip D3D resource creation for an invalidated task; it would only be
			// discarded by the locked recheck below anyway.
			if (IsTaskStale(a_taskGeneration, shader.shaderType.get())) {
				return nullptr;
			}

			auto device = globals::d3d::device;

			auto newShader = SShaderCache::CreatePixelShader(*shaderBlob, shader,
				descriptor);

			const auto result = TaskSteps::Timed(TaskSteps::Step::DriverCreate, [&] {
				return device->CreatePixelShader(shaderBlob->GetBufferPointer(),
					shaderBlob->GetBufferSize(), nullptr, Util::AsReal(&newShader->shader));
			});
			if (FAILED(result)) {
				logger::error("Failed to create pixel shader {}::{:X}",
					magic_enum::enum_name(shader.shaderType.get()),
					descriptor);
				if (newShader->shader != nullptr) {
					newShader->shader->Release();
				}
			} else {
				std::lock_guard lockGuard(pixelShadersMutex);
				// Clear() takes this same mutex to wipe pixelShaders, so a mismatch here means
				// inserting now would resurrect state Clear() already removed.
				if (IsTaskStale(a_taskGeneration, shader.shaderType.get())) {
					logger::debug("Discarding stale-generation pixel shader {}::{:X} (task gen {}, current {})",
						magic_enum::enum_name(shader.shaderType.get()), descriptor, *a_taskGeneration,
						compilationSet.LiveGeneration(shader.shaderType.get()));
					newShader->shader->Release();
					return nullptr;
				}
				if (IsStaleCompile(ShaderClass::Pixel, shader, descriptor, generation, compiledKey)) {
					newShader->shader->Release();
					return nullptr;
				}
				shaderMapEpoch.fetch_add(1, std::memory_order_release);
				auto& entry = pixelShaders[static_cast<size_t>(shader.shaderType.get())][descriptor];
				if (entry && entry->shader)
					entry->shader->Release();
				entry = std::move(newShader);
				return entry.get();
			}
		}
		return nullptr;
	}

	RE::BSGraphics::ComputeShader* ShaderCache::MakeAndAddComputeShader(const RE::BSShader& shader,
		uint32_t descriptor, std::optional<uint64_t> a_taskGeneration, InFlightCompile* a_inFlight)
	{
		const auto generation = compilationSet.LiveGeneration(shader.shaderType.get());
		std::string compiledKey;
		if (const auto shaderBlob =
				SShaderCache::CompileShader(ShaderClass::Compute, shader, descriptor, IsDiskCacheActive(), dependencyTracker.get(), a_taskGeneration, &compiledKey, a_inFlight)) {
			// Skip D3D resource creation for an invalidated task; it would only be
			// discarded by the locked recheck below anyway.
			if (IsTaskStale(a_taskGeneration, shader.shaderType.get())) {
				return nullptr;
			}

			auto device = globals::d3d::device;

			auto newShader = SShaderCache::CreateComputeShader(*shaderBlob, shader,
				descriptor);

			const auto result = TaskSteps::Timed(TaskSteps::Step::DriverCreate, [&] {
				return device->CreateComputeShader(shaderBlob->GetBufferPointer(),
					shaderBlob->GetBufferSize(), nullptr, Util::AsReal(&newShader->shader));
			});
			if (FAILED(result)) {
				logger::error("Failed to create pixel shader {}::{:X}",
					magic_enum::enum_name(shader.shaderType.get()),
					descriptor);
				if (newShader->shader != nullptr) {
					newShader->shader->Release();
				}
			} else {
				std::lock_guard lockGuard(computeShadersMutex);
				// Clear() takes this same mutex to wipe computeShaders, so a mismatch here means
				// inserting now would resurrect state Clear() already removed.
				if (IsTaskStale(a_taskGeneration, shader.shaderType.get())) {
					logger::debug("Discarding stale-generation compute shader {}::{:X} (task gen {}, current {})",
						magic_enum::enum_name(shader.shaderType.get()), descriptor, *a_taskGeneration,
						compilationSet.LiveGeneration(shader.shaderType.get()));
					newShader->shader->Release();
					return nullptr;
				}
				if (IsStaleCompile(ShaderClass::Compute, shader, descriptor, generation, compiledKey)) {
					newShader->shader->Release();
					return nullptr;
				}
				auto& entry = computeShaders[static_cast<size_t>(shader.shaderType.get())][descriptor];
				if (entry && entry->shader)
					entry->shader->Release();
				entry = std::move(newShader);
				return entry.get();
			}
		}
		return nullptr;
	}

	std::string ShaderCache::GetDefinesString(const RE::BSShader& shader, uint32_t descriptor)
	{
		std::array<D3D_SHADER_MACRO, kMaxShaderDefines> defines{};
		SIE::SShaderCache::GetShaderDefines(shader, descriptor, std::span{ defines });

		return SIE::SShaderCache::MergeDefinesString(defines, true);
	}

	uint64_t ShaderCache::GetCachedHitTasks()
	{
		return compilationSet.cacheHitTasks;
	}
	uint64_t ShaderCache::GetCompletedTasks()
	{
		std::scoped_lock lock(standaloneMutex);
		return compilationSet.completedTasks + (standaloneGeneration == compilationSet.standaloneGeneration.load(std::memory_order_acquire) ? standaloneCompletedTasks : 0);
	}
	uint64_t ShaderCache::GetFailedTasks()
	{
		std::scoped_lock lock(standaloneMutex);
		return compilationSet.failedTasks + (standaloneGeneration == compilationSet.standaloneGeneration.load(std::memory_order_acquire) ? standaloneFailedTasks : 0);
	}

	ShaderCache::TaskProgress ShaderCache::GetTaskProgress()
	{
		std::scoped_lock lock(compilationSet.compilationMutex, standaloneMutex);
		TaskProgress progress{
			compilationSet.completedTasks.load(std::memory_order_relaxed),
			compilationSet.failedTasks.load(std::memory_order_relaxed),
			compilationSet.totalTasks.load(std::memory_order_relaxed),
			compilationSet.batch
		};
		if (standaloneGeneration == compilationSet.standaloneGeneration.load(std::memory_order_acquire)) {
			progress.successful += standaloneCompletedTasks;
			progress.failed += standaloneFailedTasks;
			progress.total += standaloneTotalTasks;
		}
		return progress;
	}

	uint64_t ShaderCache::GetCurrentFailedCount()
	{
		std::scoped_lock lock(mapMutex, standaloneMutex);
		uint64_t count = 0;
		for (const auto& [key, result] : shaderMap) {
			if (result.status == ShaderCompilationTask::Status::Failed) {
				++count;
			}
		}
		if (standaloneGeneration == compilationSet.standaloneGeneration.load(std::memory_order_acquire)) {
			for (const auto& [key, result] : standaloneCompilations) {
				if (result.status == ShaderCompilationTask::Status::Failed)
					++count;
			}
		}
		return count;
	}

	void ShaderCache::RecordCompileFailure(std::string a_key, std::string a_path, std::string a_error)
	{
		// Compiler error text can run to several KB across multiple errors; cap it so one
		// pathological shader can't bloat every devbench inspect-shadercache response.
		constexpr size_t kMaxErrorLength = 2000;
		if (a_error.size() > kMaxErrorLength)
			a_error.resize(kMaxErrorLength);
		CompileFailure failure{
			.key = std::move(a_key),
			.path = std::move(a_path),
			.error = std::move(a_error),
			.epoch = static_cast<uint64_t>(std::time(nullptr)),
			.frame = globals::state ? globals::state->frameCountAtomic.load(std::memory_order_relaxed) : 0u,
		};
		std::lock_guard lock{ compileFailuresMutex };
		if (recentCompileFailures.size() >= kMaxRecentCompileFailures)
			recentCompileFailures.pop_front();
		recentCompileFailures.push_back(std::move(failure));
	}

	uint64_t ShaderCache::GetTotalTasks()
	{
		std::scoped_lock lock(standaloneMutex);
		return compilationSet.totalTasks + (standaloneGeneration == compilationSet.standaloneGeneration.load(std::memory_order_acquire) ? standaloneTotalTasks : 0);
	}
	uint64_t ShaderCache::GetDiskHitTasks()
	{
		return compilationSet.diskHitTasks;
	}
	uint64_t ShaderCache::GetDigestComputeCount()
	{
		return compilationSet.digestComputeCount;
	}
	int64_t ShaderCache::GetDigestComputeTimeUs()
	{
		return compilationSet.digestComputeTimeUs;
	}
	uint64_t ShaderCache::GetContentDedupeTasks()
	{
		return compilationSet.contentDedupeTasks;
	}
	void ShaderCache::IncContentDedupeTasks()
	{
		compilationSet.contentDedupeTasks++;
	}
	uint64_t ShaderCache::GetActiveReuseTasks()
	{
		return compilationSet.activeReuseTasks;
	}
	void ShaderCache::IncActiveReuseTasks()
	{
		compilationSet.activeReuseTasks++;
	}
	uint64_t ShaderCache::GetPreviousReuseTasks()
	{
		return compilationSet.previousReuseTasks;
	}
	void ShaderCache::IncPreviousReuseTasks()
	{
		compilationSet.previousReuseTasks++;
	}
	uint64_t ShaderCache::GetDigestHitTasks()
	{
		return compilationSet.digestHitTasks;
	}
	uint64_t ShaderCache::GetDigestMissTasks()
	{
		return compilationSet.digestMissTasks;
	}
	void ShaderCache::IncCacheHitTasks()
	{
		compilationSet.cacheHitTasks++;
	}
	void ShaderCache::MarkCompilationPhaseStarted(RE::BSShader::Type a_type, std::optional<uint64_t> a_taskGeneration)
	{
		compilationSet.MarkPhaseStarted(std::nullopt, a_taskGeneration, a_type);
	}
	void ShaderCache::RecordCompileTime(size_t a_id, RE::BSShader::Type a_type, uint64_t a_generation, double a_ms)
	{
		std::scoped_lock lock(compilationSet.compilationMutex);
		if (a_generation == compilationSet.LiveGeneration(a_type))
			compilationSet.estimate.Compiled(a_id, a_ms);
	}
	void ShaderCache::RecordDigestComputeTime(int64_t a_elapsedUs)
	{
		compilationSet.digestComputeCount++;
		compilationSet.digestComputeTimeUs += a_elapsedUs;
	}
	void ShaderCache::IncDigestHitTasks()
	{
		compilationSet.digestHitTasks++;
	}

	void ShaderCache::RecordPrecompiledHit()
	{
		IncDigestHitTasks();
		++compilationSet.precompiledHitTasks;
	}
	void ShaderCache::IncDigestMissTasks()
	{
		compilationSet.digestMissTasks++;
	}
	ShaderCache::ContentStoreUsage ShaderCache::GetContentStoreUsage()
	{
		const auto usage = Util::ShaderContentStore::MeasureUsage(ContentStorePath());
		return { ContentStoreDisplayPath(), usage.blobs, usage.bytes, ContentStoreMaxBytes() };
	}

	static std::atomic<bool> g_contentStoreUsageStale{ true };

	std::optional<ShaderCache::ContentStoreUsage> ShaderCache::GetCachedContentStoreUsage()
	{
		constexpr auto kRefreshInterval = std::chrono::seconds(5);
		static std::mutex mutex;
		static std::optional<ContentStoreUsage> usage;
		static std::future<ContentStoreUsage> pending;
		static std::chrono::steady_clock::time_point lastRefresh;
		std::scoped_lock lock(mutex);
		if (pending.valid() && pending.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
			usage = pending.get();
		const auto now = std::chrono::steady_clock::now();
		if (!pending.valid() && (g_contentStoreUsageStale.exchange(false) || now - lastRefresh >= kRefreshInterval)) {
			pending = std::async(std::launch::async, [this] { return GetContentStoreUsage(); });
			lastRefresh = now;
		}
		return usage;
	}

	void ShaderCache::ApplyContentStoreLimit()
	{
		auto* store = g_openedContentStore.load();
		if (!store)
			return;
		const auto maxBytes = ContentStoreMaxBytes();
		store->SetMaxBytes(maxBytes);
		g_contentStoreUsageStale = true;
		// Walking and deleting can take a while on a large store; the store outlives the plugin, so detach.
		std::thread([store, maxBytes] {
			store->Trim(maxBytes);
			g_contentStoreUsageStale = true;
		}).detach();
	}

	void ShaderCache::ClearContentStore()
	{
		std::error_code ec;
		// Through the opened store, so the delete does not overlap one of its trims.
		if (auto* store = g_openedContentStore.load())
			store->Clear(ec);
		else
			std::filesystem::remove_all(ContentStorePath(), ec);
		g_contentStoreUsageStale = true;
		if (ec)
			logger::warn("Failed to clear the persistent shader store: {}", ec.message());
	}

	void ShaderCache::IncContentStoreHitTasks()
	{
		compilationSet.contentStoreHitTasks++;
	}
	uint64_t ShaderCache::GetContentStoreHitTasks()
	{
		return compilationSet.contentStoreHitTasks;
	}

	bool ShaderCache::IsHideErrors()
	{
		return hideError;
	}

	int ShaderCache::GetHeavyTasksInFlight()
	{
		return static_cast<int>(compilationSet.heavyTasksInFlight.load(std::memory_order_relaxed));
	}

	uint64_t ShaderCache::GetSlowTasks()
	{
		const auto stats = GetTaskDurationStats();
		return stats.slow + stats.verySlow;
	}

	uint64_t ShaderCache::GetVerySlowTasks()
	{
		return GetTaskDurationStats().verySlow;
	}

	CompilationSet::TaskDurationStats ShaderCache::GetTaskDurationStats()
	{
		return compilationSet.GetTaskDurationStats();
	}

	CompilationSet::TaskDurationStats CompilationSet::GetTaskDurationStats() const
	{
		std::lock_guard lock(slowTasksMutex);
		return taskDurationGeneration == generation.load(std::memory_order_acquire) ? taskDurationStats : TaskDurationStats{};
	}

	void CompilationSet::RecordTaskTimingLocked(SlowTaskRecord a_record)
	{
		const auto batchGeneration = generation.load(std::memory_order_acquire);
		if (taskDurationGeneration != batchGeneration) {
			slowTaskRecords.clear();
			taskDurationStats = {};
			taskDurationGeneration = batchGeneration;
		}
		slowTaskRecords.push_back(std::move(a_record));
		const auto elapsedMs = slowTaskRecords.back().elapsedMs;
		if (elapsedMs >= TaskDurationStats::kVerySlowMs)
			++taskDurationStats.verySlow;
		else if (elapsedMs >= TaskDurationStats::kSlowMs)
			++taskDurationStats.slow;
		else
			++taskDurationStats.fast;
	}

	void CompilationSet::RecordTaskTiming(const ShaderCompilationTask& a_task, SlowTaskRecord a_record)
	{
		std::lock_guard lock(slowTasksMutex);
		if (a_task.GetGeneration() != LiveGeneration(a_task.GetType()))
			return;
		RecordTaskTimingLocked(std::move(a_record));
	}

	void CompilationSet::RecordStandaloneTaskTiming(uint64_t a_standaloneGeneration, SlowTaskRecord a_record)
	{
		std::lock_guard lock(slowTasksMutex);
		if (a_standaloneGeneration != standaloneGeneration.load(std::memory_order_acquire))
			return;
		RecordTaskTimingLocked(std::move(a_record));
	}

	bool CompilationSet::TryLatchCompletionLocked(LARGE_INTEGER a_now, CompletionSummary& a_out)
	{
		if (completionTime.load(std::memory_order_relaxed) != 0)
			return false;
		completionTime.store(a_now.QuadPart, std::memory_order_relaxed);
		a_out.shouldEmit = compilationPhaseStarted.load(std::memory_order_relaxed);
		if (a_out.shouldEmit) {
			a_out.durationMs = static_cast<double>(a_now.QuadPart - lastReset.QuadPart) * 1000.0 / frequency.QuadPart;
			a_out.completed = completedTasks.load(std::memory_order_relaxed);
			a_out.failed = failedTasks.load(std::memory_order_relaxed);
			a_out.total = totalTasks.load(std::memory_order_relaxed);
		}
		return true;
	}

	void CompilationSet::EmitCompletionSummary(const CompletionSummary& a_summary) const
	{
		if (!a_summary.shouldEmit)
			return;
		logger::info("Shader compilation completed: {}/{} tasks ({} failed) in {}",
			a_summary.completed, a_summary.total, a_summary.failed, GetHumanTime(a_summary.durationMs));
		logger::info("Compile dedupe: {} compiles shared, {} restored from the persistent store, {} MiB retained, {} blobs over the retention cap",
			contentDedupeTasks.load(), contentStoreHitTasks.load(), GetCompileDedupe().RetainedBytes() >> 20, GetCompileDedupe().DroppedBlobs());
		logger::info("Cache reuse: {} blobs kept from the active cache and {} from the previous cache because their code is unchanged",
			activeReuseTasks.load(), previousReuseTasks.load());
#ifdef DEVBENCH_BRIDGE_ENABLED
		if (auto* dvb = DevBenchAPI::GetDevBenchInterface001()) {
			const nlohmann::json payload{
				{ "completedTasks", a_summary.completed },
				{ "failedTasks", a_summary.failed },
				{ "totalTasks", a_summary.total },
				{ "durationMs", a_summary.durationMs },
			};
			const std::string dumped = payload.dump();
			dvb->EmitEvent("openshaders.shaderRecompiled", dumped.c_str());
		}
#endif
	}

	void CompilationSet::FinishStandaloneTask(uint64_t a_standaloneGeneration, uint64_t a_request)
	{
		CompletionSummary summary;
		{
			std::scoped_lock lock(compilationMutex);
			if (a_standaloneGeneration != standaloneGeneration.load(std::memory_order_acquire))
				return;
			estimate.standalone.erase(a_request);
			const uint64_t previous = standalonePendingCount.fetch_sub(1, std::memory_order_acq_rel);
			const uint64_t remaining = previous > 0 ? previous - 1 : 0;
			const bool matrixDone = totalTasks == 0 || completedTasks + failedTasks >= totalTasks;
			if (remaining == 0 && matrixDone && (totalTasks > 0 || compilationPhaseStarted.load(std::memory_order_relaxed))) {
				LARGE_INTEGER now;
				QueryPerformanceCounter(&now);
				TryLatchCompletionLocked(now, summary);
			}
		}
		EmitCompletionSummary(summary);
	}

	std::vector<CompilationSet::SlowTaskRecord> CompilationSet::GetTopSlowTasks(size_t n) const
	{
		std::lock_guard lock(slowTasksMutex);
		// Partial sort to get the N highest without fully sorting the whole vector.
		std::vector<SlowTaskRecord> result = slowTaskRecords;
		if (result.size() > n) {
			std::partial_sort(result.begin(), result.begin() + n, result.end(),
				[](const SlowTaskRecord& a, const SlowTaskRecord& b) { return a.elapsedMs > b.elapsedMs; });
			result.resize(n);
		} else {
			std::sort(result.begin(), result.end(),
				[](const SlowTaskRecord& a, const SlowTaskRecord& b) { return a.elapsedMs > b.elapsedMs; });
		}
		return result;
	}

	std::vector<CompilationSet::SlowTaskRecord> ShaderCache::GetTopSlowTasks(size_t n)
	{
		return compilationSet.GetTopSlowTasks(n);
	}

	std::vector<CompilationSet::SlowTaskRecord> CompilationSet::GetAllTaskRecords() const
	{
		std::lock_guard lock(slowTasksMutex);
		return slowTaskRecords;
	}

	std::vector<CompilationSet::SlowTaskRecord> ShaderCache::GetAllTaskRecords()
	{
		return compilationSet.GetAllTaskRecords();
	}

	std::optional<double> CompilationSet::TaskTimingSnapshot::GetCompletedMs(const SlowTaskRecord& a_record) const
	{
		if (qpcFrequency <= 0 || endQpc < resetQpc || a_record.startQpc < resetQpc || a_record.startQpc > endQpc ||
			!std::isfinite(a_record.elapsedMs) || a_record.elapsedMs < 0.0 ||
			a_record.elapsedMs > static_cast<double>(endQpc - a_record.startQpc) * 1000.0 / qpcFrequency) {
			return std::nullopt;
		}
		return static_cast<double>(a_record.startQpc - resetQpc) * 1000.0 / qpcFrequency + a_record.elapsedMs;
	}

	CompilationSet::TaskTimingSnapshot CompilationSet::GetTaskTimingSnapshot() const
	{
		std::scoped_lock lock(compilationMutex, slowTasksMutex);
		TaskTimingSnapshot snapshot;
		snapshot.resetQpc = lastReset.QuadPart;
		snapshot.endQpc = completionTime.load(std::memory_order_relaxed);
		snapshot.qpcFrequency = frequency.QuadPart;
		snapshot.completed = snapshot.endQpc != 0;
		if (!snapshot.completed) {
			LARGE_INTEGER now;
			QueryPerformanceCounter(&now);
			snapshot.endQpc = now.QuadPart;
		}
		if (taskDurationGeneration == generation.load(std::memory_order_acquire))
			snapshot.records = slowTaskRecords;
		return snapshot;
	}

	CompilationSet::TaskTimingSnapshot ShaderCache::GetTaskTimingSnapshot()
	{
		return compilationSet.GetTaskTimingSnapshot();
	}

	int64_t ShaderCache::GetLastResetQpc()
	{
		return compilationSet.GetLastResetQpc();
	}

	int64_t ShaderCache::GetQpcFrequency()
	{
		return compilationSet.GetQpcFrequency();
	}

	bool ShaderCache::ExportCompileTrace(const std::filesystem::path& a_path)
	{
		const auto records = compilationSet.GetAllTaskRecords();
		if (records.empty()) {
			logger::warn("ExportCompileTrace: no task records for the current build");
			return false;
		}

		const int64_t freq = compilationSet.GetQpcFrequency();
		// Anchor on the earliest drawn point (a task's queue_wait slice starts before
		// its startQpc), not lastReset -- a later phase can restart the clock without
		// clearing earlier records, which would otherwise draw at a negative ts.
		int64_t baselineQpc = records.front().startQpc;
		for (const auto& rec : records) {
			const int64_t queueWaitQpc = static_cast<int64_t>(rec.queueWaitMs * static_cast<double>(freq) / 1000.0);
			baselineQpc = std::min(baselineQpc, rec.startQpc - queueWaitQpc);
		}
		const auto qpcToUs = [freq, baselineQpc](int64_t qpc) {
			return static_cast<double>(qpc - baselineQpc) * 1'000'000.0 / static_cast<double>(freq);
		};

		nlohmann::json events = nlohmann::json::array();
		const uint32_t pid = GetCurrentProcessId();

		// One thread_name event per worker so Perfetto groups lanes readably.
		std::unordered_set<uint32_t> namedThreads;
		for (const auto& rec : records) {
			if (namedThreads.insert(rec.threadId).second) {
				events.push_back({ { "name", "thread_name" },
					{ "ph", "M" },
					{ "pid", pid },
					{ "tid", rec.threadId },
					{ "args", { { "name", "Shader Compile Worker" } } } });
			}
		}

		for (const auto& rec : records) {
			const double startUs = qpcToUs(rec.startQpc);
			nlohmann::json stepsMs;
			for (size_t i = 0; i < rec.steps.ms.size(); ++i)
				stepsMs[TaskSteps::kStepNames[i]] = rec.steps.ms[i];
			// Separate slice for the queue wait so it reads as scheduler starvation.
			if (rec.queueWaitMs > 0.0) {
				events.push_back({ { "name", "queue_wait" },
					{ "cat", "shader_compile" },
					{ "ph", "X" },
					{ "ts", startUs - rec.queueWaitMs * 1000.0 },
					{ "dur", rec.queueWaitMs * 1000.0 },
					{ "pid", pid },
					{ "tid", rec.threadId } });
			}
			events.push_back({ { "name", rec.key },
				{ "cat", "shader_compile" },
				{ "ph", "X" },
				{ "ts", startUs },
				{ "dur", rec.elapsedMs * 1000.0 },
				{ "pid", pid },
				{ "tid", rec.threadId },
				{ "args", { { "priority", rec.priority }, { "defineCount", rec.defineCount }, { "sourceSizeBytes", rec.sourceSizeBytes }, { "stepsMs", std::move(stepsMs) } } } });
		}

		const auto pathText = Util::PathHelpers::ToUtf8(a_path);
		try {
			std::filesystem::create_directories(a_path.parent_path());
			std::ofstream file(a_path);
			if (!file.is_open()) {
				logger::warn("ExportCompileTrace: failed to open {} for writing", pathText);
				return false;
			}
			file << events.dump(2);
			file.flush();
			if (!file.good()) {
				logger::warn("ExportCompileTrace: write to {} failed (disk full or I/O error)", pathText);
				return false;
			}
		} catch (const std::exception& e) {
			logger::warn("ExportCompileTrace: failed writing {}: {}", pathText, e.what());
			return false;
		}

		logger::info("ExportCompileTrace: wrote {} task records to {}", records.size(), pathText);
		return true;
	}

	std::optional<CompilationSet::ParallelismStats> CompilationSet::GetParallelismStats() const
	{
		const auto timings = GetTaskTimingSnapshot();
		if (!timings.completed || timings.records.empty() || timings.endQpc <= timings.resetQpc)
			return std::nullopt;

		ParallelismStats stats;
		stats.sampleCount = timings.records.size();
		for (const auto& rec : timings.records) {
			// A phase clock can restart while earlier timing records remain in this generation.
			if (!timings.GetCompletedMs(rec)) {
				return std::nullopt;
			}
			stats.workMs += rec.elapsedMs;
			stats.spanMs = std::max(stats.spanMs, rec.elapsedMs);
			stats.avgQueueWaitMs += rec.queueWaitMs;
			stats.maxQueueWaitMs = std::max(stats.maxQueueWaitMs, rec.queueWaitMs);
		}
		stats.avgQueueWaitMs /= static_cast<double>(stats.sampleCount);

		stats.makespanMs = static_cast<double>(timings.endQpc - timings.resetQpc) * 1000.0 / timings.qpcFrequency;

		if (stats.spanMs > 0.0) {
			stats.avgParallelism = stats.workMs / stats.spanMs;
		}
		if (stats.makespanMs > 0.0) {
			stats.infiniteCoreEfficiency = stats.spanMs / stats.makespanMs;
			stats.infiniteCoreGapPercent = std::max(0.0, 100.0 * (1.0 - stats.infiniteCoreEfficiency));
		}

		return stats;
	}

	std::optional<CompilationSet::ParallelismStats> ShaderCache::GetParallelismStats()
	{
		return compilationSet.GetParallelismStats();
	}

	void ShaderCache::ClearShaderMap(RE::BSShader::Type a_type)
	{
		std::string_view shaderTypeStr = magic_enum::enum_name(a_type);

		{
			std::unique_lock lockM{ SIE::ShaderCache::mapMutex };
			logger::debug("Clearing shaderMap of {}", shaderTypeStr);
			for (auto it = shaderMap.begin(); it != shaderMap.end();) {
				auto typeInKey = SIE::SShaderCache::GetTypeFromShaderString(it->first);
				if (typeInKey == shaderTypeStr) {
					it = shaderMap.erase(it);
				} else {
					++it;
				}
			}
		}
		// See ShaderCache::Clear(): a waiter parked on an erased key has nothing else
		// left to wake it once its own stale publish returns silently.
		mapCV.notify_all();
	}

	void ShaderCache::InsertModifiedShaderMap(const std::string& a_shader, std::chrono::time_point<std::chrono::system_clock> a_time)
	{
		std::lock_guard lockGuard(modifiedMapMutex);
		modifiedShaderMap.insert_or_assign(a_shader, a_time);
	}

	std::chrono::time_point<std::chrono::system_clock> ShaderCache::GetModifiedShaderMapTime(const std::string& a_shader)
	{
		std::lock_guard lockGuard(modifiedMapMutex);
		return modifiedShaderMap.at(a_shader);
	}

	void ShaderCache::ToggleErrorMessages()
	{
		hideError = !hideError;
	}

	void ShaderCache::IterateShaderBlock(bool a_forward)
	{
		// Try to use active shaders list if available in developer mode
		if (globals::state->IsDeveloperMode()) {
			std::lock_guard lockActive(activeShadersMutex);
			if (!activeShaders.empty()) {
				// Build sorted list of active shader keys
				std::vector<std::string> keys;
				keys.reserve(activeShaders.size());
				for (const auto& [key, _] : activeShaders) {
					keys.push_back(key);
				}
				std::sort(keys.begin(), keys.end());

				// Find current position or start
				int currentIdx = -1;
				if (!blockedKey.empty()) {
					auto it = std::find(keys.begin(), keys.end(), blockedKey);
					if (it != keys.end()) {
						currentIdx = static_cast<int>(std::distance(keys.begin(), it));
					}
				}

				// Calculate next index
				int targetIdx = 0;
				if (currentIdx >= 0) {
					targetIdx = a_forward ? (currentIdx + 1) % static_cast<int>(keys.size()) : (currentIdx - 1 + static_cast<int>(keys.size())) % static_cast<int>(keys.size());
				} else {
					targetIdx = a_forward ? 0 : static_cast<int>(keys.size()) - 1;
				}

				blockedKey = keys[targetIdx];
				blockedKeyIndex = -2;  // Set to -2 for dev selections to distinguish from shaderMap indices
				blockedIDs.clear();
				logger::debug("Blocking active shader ({}/{}) {}", targetIdx + 1, keys.size(), blockedKey);
				return;
			}
		}

		// Fallback to original behavior with full shader map
		std::scoped_lock lockM{ mapMutex };
		size_t targetIndex = a_forward ? 0 : shaderMap.size() - 1;                              // default start or last element
		if (blockedKeyIndex >= 0 && shaderMap.size() > static_cast<size_t>(blockedKeyIndex)) {  // grab next element
			targetIndex = static_cast<size_t>(blockedKeyIndex + (a_forward ? 1 : -1)) % shaderMap.size();
		}
		size_t index = 0;
		for (auto& [key, value] : shaderMap) {
			if (index++ == targetIndex) {
				blockedKey = key;
				blockedKeyIndex = -1;
				blockedIDs.clear();
				logger::debug("Blocking shader ({}/{}) {}", blockedKeyIndex + 1, shaderMap.size(), blockedKey);
				return;
			}
		}
	}

	void ShaderCache::DisableShaderBlocking()
	{
		blockedKey = "";
		blockedKeyIndex = -1;
		blockedIDs.clear();
		logger::debug("Stopped blocking shaders");
	}

	void ShaderCache::TrackActiveShader(ShaderClass shaderClass, const RE::BSShader& shader, uint32_t descriptor)
	{
		if (!IsTrackingActiveShaders())
			return;

		std::lock_guard lock(activeShadersMutex);

		if (const auto definesVersion = globals::state->GetDefinesVersion(); definesVersion != activeShaderKeysDefinesVersion) {
			activeShaderKeys.clear();
			activeShaderKeysDefinesVersion = definesVersion;
		}

		const auto taskId = ShaderCompilationTask::MakeId(shaderClass, shader.shaderType.get(), descriptor);
		auto keyIt = activeShaderKeys.find(taskId);
		if (keyIt == activeShaderKeys.end())
			keyIt = activeShaderKeys.emplace(taskId, SIE::SShaderCache::GetShaderString(shaderClass, shader, descriptor, true)).first;
		const auto& key = keyIt->second;

		const auto initializeInfo = [&](ActiveShaderInfo& info) {
			info.key = key;
			info.shaderType = shader.shaderType.get();
			info.shaderClass = shaderClass;
			info.descriptor = descriptor;
			info.diskPath = SIE::SShaderCache::GetDiskPath(shader, descriptor, shaderClass);
		};

		if (globals::state->IsDeveloperMode()) {
			auto& info = activeShaders[key];
			if (info.key.empty()) {
				initializeInfo(info);
			}
			info.isActive = true;
			info.drawCalls++;
			info.lastUsed = std::chrono::steady_clock::now();
		}

		// Render thread only: BSShader::LoadShaders drives Get*Shader in bulk off-thread
		// (Hooks.cpp BSShader_LoadShaders, TruePBR::GenerateShaderPermutations). Ingesting that
		// would balloon a scene-scoped capture into a near-full clear.
		if (activeShaderCaptureFramesRemaining.load(std::memory_order_relaxed) > 0 &&
			std::this_thread::get_id() == activeShaderCaptureThread.load(std::memory_order_relaxed)) {
			auto [captured, wasAdded] = capturedShaders.try_emplace(taskId);
			if (wasAdded) {
				initializeInfo(captured->second);
			}
		}
	}

	void ShaderCache::ResetActiveShaderTracking()
	{
		std::lock_guard lock(activeShadersMutex);
		activeShaderKeys.clear();
		activeShaders.clear();
	}

	void ShaderCache::ResetFrameShaderTracking()
	{
		if (!globals::state->IsDeveloperMode())
			return;

		std::lock_guard lock(activeShadersMutex);

		// Mark all shaders as inactive for this frame
		// Keep shaders that were used recently (within last 60 frames / ~1 second at 60fps)
		auto now = std::chrono::steady_clock::now();
		auto timeout = std::chrono::seconds(1);

		for (auto it = activeShaders.begin(); it != activeShaders.end();) {
			auto& info = it->second;
			info.isActive = false;
			info.drawCalls = 0;

			// Remove shaders that haven't been used recently
			if (now - info.lastUsed > timeout) {
				it = activeShaders.erase(it);
			} else {
				++it;
			}
		}
	}

	std::vector<ShaderCache::ActiveShaderInfo> ShaderCache::GetActiveShaders() const
	{
		std::lock_guard lock(activeShadersMutex);
		std::vector<ActiveShaderInfo> result;
		result.reserve(activeShaders.size());

		for (const auto& [key, info] : activeShaders) {
			result.push_back(info);
		}

		return result;
	}

	void ShaderCache::ManageCompilationSet(std::stop_token stoken)
	{
		managementThread = GetCurrentThread();
		SetThreadPriority(managementThread, THREAD_PRIORITY_BELOW_NORMAL);
		while (!stoken.stop_requested()) {
			auto next = compilationSet.TryTakeNext(*this, stoken);
			if (!next.has_value()) {
				if (stoken.stop_requested())
					break;  // exit because thread told to end
				continue;   // spurious wake or lost a race; re-check
			}
			std::visit([this, stoken](auto&& work) {
				using T = std::decay_t<decltype(work)>;
				if constexpr (std::is_same_v<T, ShaderCompilationTask>) {
					compilationPool.detach_task([this, stoken, t = work] { ProcessCompilationSet(stoken, t); });
				} else {
					compilationPool.detach_task([this, work = std::move(work)]() mutable {
						const SKSE::stl::scope_exit releaseSlot([this]() noexcept { compilationSet.ReleaseDispatchSlot(); });
						// The loading screen waits for the longest compiles, and at low priority those take about twice as long.
						const bool loadingScreenWaits = !backgroundCompilation && !globals::state->startupMenuInitializationComplete.load(std::memory_order_acquire);
						SetThreadPriority(GetCurrentThread(), loadingScreenWaits ? THREAD_PRIORITY_NORMAL : THREAD_PRIORITY_BELOW_NORMAL);
						if (const auto priority = work())
							compilationSet.EnqueueAux(*priority, std::move(work));
					});
				}
			},
				std::move(*next));
		}
	}

	void ShaderCache::ProcessCompilationSet(std::stop_token stoken, SIE::ShaderCompilationTask task)
	{
		const SKSE::stl::scope_exit releaseSlot([this]() noexcept { compilationSet.ReleaseDispatchSlot(); });

		if (stoken.stop_requested() || IsGenerationStale(task.GetGeneration(), task.GetType())) {
			return;
		}

		const auto taskKey = task.GetString();

		// Run all shader compilation work at below-normal priority.
		SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

		LARGE_INTEGER start, end, freq;
		QueryPerformanceFrequency(&freq);
		QueryPerformanceCounter(&start);
		const double queueWaitMs = task.GetEnqueuedQpc() > 0 ?
		                               static_cast<double>(start.QuadPart - task.GetEnqueuedQpc()) * 1000.0 / freq.QuadPart :
		                               0.0;

		TaskSteps::Recorder steps;
		const auto getElapsedMs = [&] {
			QueryPerformanceCounter(&end);
			return static_cast<double>(end.QuadPart - start.QuadPart) * 1000.0 / freq.QuadPart;
		};
		const auto warnIfStalled = [&](double a_elapsedMs) {
			const auto times = steps.GetTimes();
			const double stalledMs = a_elapsedMs - times[TaskSteps::Step::Compile] - times[TaskSteps::Step::SharedWait];
			if (stalledMs < CompilationSet::TaskDurationStats::kVerySlowMs)
				return false;
			logger::warn("[ShaderTiming] Stalled outside the compiler for {:.0f}ms | {} | tid={} | {}",
				stalledMs, times.ToString(), GetCurrentThreadId(), taskKey);
			return true;
		};
		try {
			if (auto inFlight = task.Perform(); inFlight.entry) {
				warnIfStalled(getElapsedMs());
				compilationSet.Park(task, std::move(inFlight.entry));
				ReleaseClaim(inFlight.claimedKey, task.GetGeneration());
				return;
			}
		} catch (const std::exception& e) {
			logger::error("Unhandled exception compiling shader task {}: {}", taskKey, e.what());
			ResolvePendingFailure(taskKey);
		} catch (...) {
			logger::error("Unhandled non-standard exception compiling shader task {}", taskKey);
			ResolvePendingFailure(taskKey);
		}

		const double elapsedMs = getElapsedMs();
		// Use saturating math: without a lock, Clear() can zero totalTasks while completedTasks
		// still reads high briefly, which would otherwise underflow uint64_t (logs as ~2^64-1).
		const uint64_t total = compilationSet.totalTasks.load(std::memory_order_relaxed);
		const uint64_t done = compilationSet.completedTasks.load(std::memory_order_relaxed) +
		                      compilationSet.failedTasks.load(std::memory_order_relaxed);
		// This task has already finished running, but Complete(task) has not yet updated the counters.
		// Include the current task in the local progress snapshot so the logged remaining count is accurate.
		const uint64_t doneIncludingCurrent = (done < total) ? (done + 1) : total;
		const uint64_t remaining = (total > doneIncludingCurrent) ? (total - doneIncludingCurrent) : 0;

		// Proxy for permutation complexity: descriptor low 32 bits from GetId(); popcount = active defines.
		// Shader file size provides a secondary signal for source complexity.
		const auto descriptorComplexity = std::popcount(static_cast<uint32_t>(task.GetId()));
		uintmax_t sourceBytes = 0;
		{
			std::error_code ec;
			sourceBytes = std::filesystem::file_size(task.GetSourcePath(), ec);
			if (ec) {
				sourceBytes = 0;
			}
		}

		// Debug: full per-task record for post-mortem straggler analysis.
		const auto stepText = steps.GetTimes().ToString();
		logger::debug("[ShaderTiming] {:.0f}ms | queue_wait={:.0f}ms | {} | remaining={} | defines={} | src={}B | prio={} | tid={} | {}",
			elapsedMs, queueWaitMs, stepText, remaining, descriptorComplexity, sourceBytes,
			task.GetPriority(), GetCurrentThreadId(), taskKey);

		// Recorded for post-mortem analysis, the developer UI, and trace export.
		compilationSet.RecordTaskTiming(task, { taskKey, elapsedMs, queueWaitMs, task.GetPriority(),
												  static_cast<int>(descriptorComplexity), sourceBytes, GetCurrentThreadId(), start.QuadPart, steps.GetTimes() });

		const bool stalled = warnIfStalled(elapsedMs);
		if (!stalled && elapsedMs >= CompilationSet::TaskDurationStats::kVerySlowMs) {
			logger::debug("[ShaderTiming] Very slow {:.0f}ms | queue_wait={:.0f}ms | remaining={} | defines={} | src={}B | prio={} | {}",
				elapsedMs, queueWaitMs, remaining, descriptorComplexity, sourceBytes, task.GetPriority(), taskKey);
		} else if (!stalled && elapsedMs >= CompilationSet::TaskDurationStats::kSlowMs) {
			logger::debug("[ShaderTiming] Slow {:.0f}ms | queue_wait={:.0f}ms | remaining={} | defines={} | src={}B | prio={} | {}",
				elapsedMs, queueWaitMs, remaining, descriptorComplexity, sourceBytes, task.GetPriority(), taskKey);
		}

		if (stoken.stop_requested()) {
			return;
		}

		compilationSet.Complete(task);
	}

	ShaderCompilationTask::ShaderCompilationTask(ShaderClass aShaderClass,
		const RE::BSShader& aShader,
		uint32_t aDescriptor, bool a_precompile) :
		shaderClass(aShaderClass),
		shader(aShader), descriptor(aDescriptor),
		cachedPriority(ComputePriority(aShaderClass, aShader, aDescriptor)),
		precompile(a_precompile)
	{}

	void ShaderCompilationTask::LogCacheInput() const
	{
		auto resolvedDescriptor = descriptor;
		if (spdlog::should_log(spdlog::level::debug) && SShaderCache::ResolveImageSpaceDescriptor(shader, resolvedDescriptor)) {
			logger::debug("ShaderCacheInput {}", json{
													 { "kind", "engine" }, { "runtime", globals::game::isVR ? "VR" : "SE" },
													 { "source", Util::StandaloneShaderCacheKey::SourceName(GetSourcePath()) },
													 { "shader", std::string(shader.fxpFilename) }, { "type", magic_enum::enum_name(shader.shaderType.get()) },
													 { "descriptor", resolvedDescriptor }, { "stage", magic_enum::enum_name(shaderClass) },
													 { "key", SShaderCache::GetShaderString(shaderClass, shader, resolvedDescriptor, true) },
													 { "path", GetManifestKey(SShaderCache::GetDiskPath(shader, resolvedDescriptor, shaderClass)) } }
													 .dump());
		}
	}

	InFlightCompile ShaderCompilationTask::Perform() const
	{
		ZoneScoped;
#ifdef TRACY_ENABLE
		if (TracyIsConnected) {
			const auto taskString = GetString();
			ZoneText(taskString.c_str(), taskString.size());
		}
#endif

		InFlightCompile inFlight;
		if (shaderClass == ShaderClass::Vertex) {
			ShaderCache::Instance().MakeAndAddVertexShader(shader, descriptor, GetGeneration(), &inFlight);
		} else if (shaderClass == ShaderClass::Pixel) {
			ShaderCache::Instance().MakeAndAddPixelShader(shader, descriptor, GetGeneration(), &inFlight);
		} else if (shaderClass == ShaderClass::Compute) {
			ShaderCache::Instance().MakeAndAddComputeShader(shader, descriptor, GetGeneration(), &inFlight);
		}
		return inFlight;
	}

	size_t ShaderCompilationTask::GetId() const
	{
		return MakeId(shaderClass, shader.shaderType.get(), descriptor);
	}

	std::string ShaderCompilationTask::GetTimingKey() const
	{
		return fmt::format("{}:{}:{:X}", magic_enum::enum_name(GetType()), magic_enum::enum_name(shaderClass), descriptor);
	}

	size_t ShaderCompilationTask::MakeId(ShaderClass shaderClass, RE::BSShader::Type shaderType, uint32_t descriptor)
	{
		return descriptor + (static_cast<size_t>(shaderType) << 32) +
		       (static_cast<size_t>(shaderClass) << 60);
	}

	std::string ShaderCompilationTask::GetString() const
	{
		return SIE::SShaderCache::GetShaderString(shaderClass, shader, descriptor, true);
	}

	std::wstring ShaderCompilationTask::GetSourcePath() const
	{
		return SIE::SShaderCache::GetShaderPath(SIE::SShaderCache::GetShaderSourceName(shader));
	}

	bool ShaderCompilationTask::operator==(const ShaderCompilationTask& other) const
	{
		return GetId() == other.GetId();
	}

	int ShaderCompilationTask::ComputePriority(ShaderClass shaderClass, const RE::BSShader& shader, uint32_t descriptor)
	{
		int priority = 0;
		const auto type = shader.shaderType.get();

		// Base priority by shader type â€” Lighting is consistently the slowest
		// (123KB source, 12s+ compile), followed by Effect (~31KB, up to 12s).
		switch (type) {
		case RE::BSShader::Type::Lighting:
			priority += 1000;
			break;
		case RE::BSShader::Type::Effect:
			priority += 500;
			break;
		case RE::BSShader::Type::Water:
			priority += 300;
			break;
		default:
			break;
		}

		// Pixel shaders compile significantly slower than vertex shaders
		if (shaderClass == ShaderClass::Pixel)
			priority += 200;

		// More active descriptor bits â†’ more #defines â†’ more code paths for the compiler
		priority += std::popcount(descriptor) * 30;

		// Known heavy Lighting techniques and flags from straggler analysis
		if (type == RE::BSShader::Type::Lighting) {
			const auto technique = ShaderCache::GetLightingTechnique(descriptor);

			// LANDSCAPE techniques (MTLand, MTLandLODBlend) are among the heaviest
			// due to multi-texture blending codegen â€” regularly 60-130s compile times
			if (technique == ShaderCache::LightingShaderTechniques::MTLand ||
				technique == ShaderCache::LightingShaderTechniques::MTLandLODBlend)
				priority += 500;
			if (technique == ShaderCache::LightingShaderTechniques::Parallax ||
				technique == ShaderCache::LightingShaderTechniques::ParallaxOcc)
				priority += 300;
			if (technique == ShaderCache::LightingShaderTechniques::Eye)
				priority += 200;
			if (technique == ShaderCache::LightingShaderTechniques::MultilayerParallax)
				priority += 200;

			// TRUE_PBR and ANISO_LIGHTING are the dominant cost drivers,
			// especially in combination with LANDSCAPE (115-130s observed)
			if (descriptor & static_cast<uint32_t>(ShaderCache::LightingShaderFlags::TruePbr))
				priority += 500;
			if (descriptor & static_cast<uint32_t>(ShaderCache::LightingShaderFlags::AnisoLighting))
				priority += 300;
			// Deferred adds extra codegen overhead
			if (descriptor & static_cast<uint32_t>(ShaderCache::LightingShaderFlags::Deferred))
				priority += 200;

			// LANDSCAPE + TRUE_PBR combination triggers extreme register pressure
			// (6x unrolled texture layers * PBR params = 30+ textures, 180s+ compile)
			if ((technique == ShaderCache::LightingShaderTechniques::MTLand ||
					technique == ShaderCache::LightingShaderTechniques::MTLandLODBlend) &&
				(descriptor & static_cast<uint32_t>(ShaderCache::LightingShaderFlags::TruePbr)))
				priority += 500;
		}

		return priority;
	}

	std::optional<std::variant<ShaderCompilationTask, CompilationSet::AuxWork>> CompilationSet::TryTakeNext(ShaderCache& shaderCache, std::stop_token stoken)
	{
		std::unique_lock lock(compilationMutex);
		if (!conditionVariable.wait(
				lock, stoken,
				[this, &shaderCache]() { return (!availableTasks.empty() || !demandedTasks.empty() || !pendingAuxTasks.empty() || parkedTasks.HasSettled()) &&
			                                    // Count matrix and auxiliary tasks; ReleaseDispatchSlot()
			                                    // decrements under this mutex before notifying the waiter.
			                                    static_cast<int32_t>(dispatchedTasksInFlight.load(std::memory_order_relaxed)) <
			                                        shaderCache.GetCompilationThreadLimit(); })) {
			/*Woke up because of a stop request. */
			return std::nullopt;
		}
		// Session clock is now managed by CompilationSet::Add(); this branch is kept
		// as a safety net but will not trigger because totalTasks is incremented
		// before the conditionVariable notification.
		if (!shaderCache.IsCompiling()) {
			QueryPerformanceCounter(&lastReset);
			lastResetQpc.store(lastReset.QuadPart, std::memory_order_relaxed);
			lastCalculation = lastReset;
		}

		// A parked task only has to fetch the finished bytecode, so it goes before every compile.
		if (auto task = parkedTasks.TakeSettled()) {
			if (auto it = estimate.matrix.find(task->GetId()); it != estimate.matrix.end())
				it->second.startQpc = Util::GetQpcTicks();
			dispatchedTasksInFlight.fetch_add(1, std::memory_order_relaxed);
			return std::variant<ShaderCompilationTask, AuxWork>(std::in_place_index<0>, *task);
		}

		// Matrix and standalone work share one priority order; demanded matrix shaders go before both.
		const bool takeAux = !pendingAuxTasks.empty() && demandedTasks.empty() &&
		                     (availableTasks.empty() || pendingAuxTasks.begin()->first > availableTasks.rbegin()->GetPriority());
		if (!takeAux && (!availableTasks.empty() || !demandedTasks.empty())) {
			// Startup policy: keep dispatching the hardest queued work first.
			// This preserves the existing priority score while preventing light tasks
			// from bypassing queued heavy shaders and stretching the tail.
			// Shaders the game is already drawing with go first, or they stay black behind the heavy tail.
			auto& queue = demandedTasks.empty() ? availableTasks : demandedTasks;
			auto bestIt = std::prev(queue.end());
			ShaderCompilationTask task = *bestIt;
			queue.erase(bestIt);

			if (task.GetPriority() >= kHeavyPriorityThreshold) {
				heavyTasksInFlight.fetch_add(1, std::memory_order_relaxed);
			}

			tasksInProgress.insert(task);
			if (auto it = estimate.matrix.find(task.GetId()); it != estimate.matrix.end())
				it->second.startQpc = Util::GetQpcTicks();
			dispatchedTasksInFlight.fetch_add(1, std::memory_order_relaxed);
			return std::variant<ShaderCompilationTask, AuxWork>(std::in_place_index<0>, task);
		}

		if (takeAux) {
			auto work = std::move(pendingAuxTasks.extract(pendingAuxTasks.begin()).mapped());
			dispatchedTasksInFlight.fetch_add(1, std::memory_order_relaxed);
			return std::variant<ShaderCompilationTask, AuxWork>(std::in_place_index<1>, std::move(work));
		}

		return std::nullopt;
	}

	void CompilationSet::Park(const ShaderCompilationTask& task, std::shared_ptr<Util::CompileDedupe::Entry> a_inFlight)
	{
		std::scoped_lock lock(compilationMutex);
		if (task.GetGeneration() != LiveGeneration(task.GetType()))
			return;
		// Forget() dropped it while it ran: the next request queues and counts the shader again.
		const auto running = tasksInProgress.find(task);
		if (running == tasksInProgress.end() || running->GetEnqueuedQpc() != task.GetEnqueuedQpc()) {
			DropUnfinishedLocked(task);
			return;
		}
		if (auto it = estimate.matrix.find(task.GetId()); it != estimate.matrix.end())
			it->second.startQpc = 0;
		parkedTasks.Park(task, std::move(a_inFlight));
	}

	void CompilationSet::DropUnfinishedLocked(const ShaderCompilationTask& task)
	{
		totalTasks--;
		if (task.GetPriority() < kHeavyPriorityThreshold)
			return;
		auto current = heavyTasksInFlight.load(std::memory_order_relaxed);
		while (current > 0 && !heavyTasksInFlight.compare_exchange_weak(current, current - 1, std::memory_order_relaxed)) {
		}
	}

	void CompilationSet::WakeParked()
	{
		{
			// Unlocked, this could race TryTakeNext()'s predicate check and lose the notify.
			std::scoped_lock lock(compilationMutex);
		}
		conditionVariable.notify_one();
	}

	void CompilationSet::ReleaseDispatchSlot()
	{
		{
			// Unlocked, this could race TryTakeNext()'s predicate check and lose the notify.
			std::scoped_lock lock(compilationMutex);
			dispatchedTasksInFlight.fetch_sub(1, std::memory_order_relaxed);
		}
		conditionVariable.notify_one();
	}

	void CompilationSet::EnqueueAux(int priority, AuxWork work)
	{
		{
			std::scoped_lock lock(compilationMutex);
			pendingAuxTasks.emplace(priority, std::move(work));
		}
		conditionVariable.notify_one();
	}

	void CompilationSet::Add(const ShaderCompilationTask& task)
	{
		std::unique_lock lock(compilationMutex);
		if (task.IsPrecompile() && globals::shaderCache->backgroundCompilation)
			return;
		auto inProgressIt = tasksInProgress.find(task);
		auto processedIt = processedTasks.find(task);
		// Shared bytecode still needs a runtime shader object for each descriptor.
		if (inProgressIt == tasksInProgress.end() && processedIt == processedTasks.end() && !demandedTasks.contains(task)) {
			LARGE_INTEGER now;
			QueryPerformanceCounter(&now);
			auto queuedTask = task;
			queuedTask.SetEnqueuedQpc(now.QuadPart);
			queuedTask.SetGeneration(LiveGeneration(task.GetType()));
			bool wasAdded;
			if (!task.IsPrecompile() && globals::shaderCache->backgroundCompilation) {
				if (auto queued = availableTasks.extract(queuedTask)) {
					queued.value().RequireForRendering();
					demandedTasks.insert(std::move(queued));
					wasAdded = false;
				} else {
					wasAdded = demandedTasks.insert(queuedTask).second;
				}
			} else {
				auto [queuedIt, inserted] = availableTasks.insert(queuedTask);
				wasAdded = inserted;
				if (!wasAdded && !task.IsPrecompile() && queuedIt->IsPrecompile()) {
					auto node = availableTasks.extract(queuedIt);
					node.value().RequireForRendering();
					availableTasks.insert(std::move(node));
				}
			}
			if (wasAdded) {
				// Increment counters inside the lock so that TryTakeNext, which reads
				// IsCompiling() after waking up, sees the updated totalTasks and
				// does NOT incorrectly treat the new work as a "fresh start" and
				// reset the session clock via its !IsCompiling() branch.
				// Only the very first task starts the clock here -- a later "new
				// session" needs to know whether this task is a disk-cache hit or
				// a real compile, which isn't known yet at enqueue time; see
				// MarkPhaseStarted() and Forget(), which do know.
				if (totalTasks.load(std::memory_order_relaxed) == 0) {
					QueryPerformanceCounter(&lastReset);
					lastResetQpc.store(lastReset.QuadPart, std::memory_order_relaxed);
					lastCalculation = lastReset;
				}

				TrackEnqueue(now.QuadPart);
				totalTasks++;
				estimate.matrix.emplace(task.GetId(), Util::ShaderCompileEstimate::Job{ GetCompileMs(task.GetTimingKey()), 0, queuedTask.GetEnqueuedQpc() });
			}
			lock.unlock();
			if (wasAdded) {
				conditionVariable.notify_one();
				task.LogCacheInput();
			}
		}
	}

	/**
	 * @brief Marks a shader compilation task as complete and updates compilation state.
	 *
	 * Updates task completion counters, tracks compilation timing and cache behavior,
	 * detects batch-level completion, and emits notifications and events when the
	 * entire compilation session finishes.
	 *
	 * @param task The compilation task that has completed.
	 */
	void CompilationSet::Complete(const ShaderCompilationTask& task)
	{
		auto& cache = ShaderCache::Instance();
		auto key = task.GetString();
		auto shaderBlob = cache.GetCompletedShader(key);

		bool batchComplete = false;
		CompletionSummary summary;

		// Determine whether this task was resolved from the disk cache or actually compiled.
		bool wasDiskHit = cache.IsShaderLoadedFromDisk(key);

		// Perform all completion operations under one mutex acquisition
		{
			std::scoped_lock lock(compilationMutex);

			// This task was enqueued under a batch that a later Clear() already invalidated
			// (e.g. a detached worker finishing after a cache clear/hot reload). Its counters
			// belong to a session that no longer exists; ignore it entirely rather than
			// corrupting the new batch's totals or firing a completion log/event for it.
			if (task.GetGeneration() != LiveGeneration(task.GetType())) {
				return;
			}
			// A Clear(path) evicted this exact key between AddCompletedShader's publish and
			// here. Forget() already ran for it; inserting into processedTasks now would
			// permanently block its re-enqueue.
			if (cache.IsShaderKeyAbsent(key)) {
				return;
			}

			// Update task counters
			if (shaderBlob) {
				logger::debug("Compiling Task succeeded: {}", key);
				completedTasks++;
			} else {
				logger::debug("Compiling Task failed: {}", key);
				failedTasks++;
			}
			if (wasDiskHit)
				diskHitTasks++;

			// Track heavy task completion for P-core concurrency limiting
			if (task.GetPriority() >= kHeavyPriorityThreshold) {
				auto current = heavyTasksInFlight.load(std::memory_order_relaxed);
				while (current > 0 &&
					   !heavyTasksInFlight.compare_exchange_weak(current, current - 1,
						   std::memory_order_relaxed,
						   std::memory_order_relaxed)) {
				}
			}

			// Update timing
			LARGE_INTEGER now;
			QueryPerformanceCounter(&now);
			totalTime.QuadPart += now.QuadPart - lastCalculation.QuadPart;
			lastCalculation = now;

			// Check if compilation is complete and set completion time if needed. Gated on
			// compilationPhaseStarted (a batch-level flag, not this task's own wasDiskHit) so
			// a mixed batch that happens to finish ON a disk-hit task still logs, while a
			// disk-cache-only batch -- which never did real work -- stays silent.
			batchComplete = completedTasks + failedTasks >= totalTasks;
			if (batchComplete && standalonePendingCount.load(std::memory_order_acquire) == 0)
				TryLatchCompletionLocked(now, summary);

			// Update task tracking
			processedTasks.insert(task);
			estimate.Complete(task.GetId(), task.GetEnqueuedQpc(), shaderBlob != nullptr);
			tasksInProgress.erase(task);
		}

		// Log outside the lock. Info level so a user log alone separates a boot queue
		// still draining from a genuinely new mid-play permutation; a pure disk-cache
		// boot emits neither line.
		EmitCompletionSummary(summary);
		if (batchComplete) {
			GetCompileDedupe().Clear();

			// Unconditional final flush: the per-shader writes during the batch were
			// debounced (RecordDigestAndMaybeFlush), so guarantee the manifest is
			// durable on disk the moment the batch actually finishes, not left
			// waiting on the next batch to cross the flush threshold.
			if (ShaderCache::Instance().IsDiskCacheActive())
				GetShaderCacheManifest().Save();
		}

		conditionVariable.notify_one();
	}

	void CompilationSet::MarkPhaseStarted(std::optional<uint64_t> a_request, std::optional<uint64_t> a_generation, RE::BSShader::Type a_type)
	{
		bool shouldLog = false;
		uint64_t queuedAtPhaseStart = 0;
		{
			std::scoped_lock lock(compilationMutex);

			if (a_generation) {
				if (*a_generation != (a_request ? standaloneGeneration.load(std::memory_order_acquire) : LiveGeneration(a_type)))
					return;
				batch.MarkCompile(a_request.has_value());
			}

			// A real compile starting after a prior completion is an unambiguous
			// new-session signal (disk hits never reach this call) -- restart the
			// clock and un-freeze completion tracking.
			if (completionTime.load(std::memory_order_relaxed) != 0) {
				QueryPerformanceCounter(&lastReset);
				lastResetQpc.store(lastReset.QuadPart, std::memory_order_relaxed);
				lastCalculation = lastReset;
				completionTime.store(0, std::memory_order_relaxed);
				compilationPhaseStarted.store(false, std::memory_order_relaxed);
				estimate.ResetCalibration();
			}

			if (!compilationPhaseStarted.load(std::memory_order_relaxed)) {
				compilationPhaseStarted.store(true, std::memory_order_release);
				shouldLog = true;
				queuedAtPhaseStart = totalTasks.load(std::memory_order_relaxed);
			}
			if (a_request) {
				if (auto it = estimate.standalone.find(*a_request); it != estimate.standalone.end())
					it->second.startQpc = Util::GetQpcTicks();
			}
		}

		if (shouldLog) {
			logger::info("Shader compilation started ({} tasks queued)", queuedAtPhaseStart);
		}
	}

	void CompilationSet::Clear(bool a_includeStandalone)
	{
		std::scoped_lock lock(compilationMutex);
		availableTasks.clear();
		demandedTasks.clear();
		estimate.matrix.clear();
		estimate.ResetCalibration();
		if (a_includeStandalone) {
			estimate.standalone.clear();
			standaloneGeneration.fetch_add(1, std::memory_order_release);
			standalonePendingCount.store(0, std::memory_order_release);
			pendingAuxTasks.clear();
		}
		tasksInProgress.clear();
		parkedTasks.Clear();
		processedTasks.clear();
		totalTasks = 0;
		completedTasks = 0;
		failedTasks = 0;
		cacheHitTasks = 0;
		diskHitTasks = 0;
		digestComputeCount = 0;
		digestComputeTimeUs = 0;
		digestHitTasks = 0;
		precompiledHitTasks = 0;
		digestMissTasks = 0;
		contentStoreHitTasks = 0;
		contentDedupeTasks = 0;
		activeReuseTasks = 0;
		previousReuseTasks = 0;
		GetCompileDedupe().Clear();
		compilationPhaseStarted = false;
		generation.fetch_add(1, std::memory_order_relaxed);
		heavyTasksInFlight = 0;
		QueryPerformanceCounter(&lastReset);
		lastResetQpc.store(lastReset.QuadPart, std::memory_order_relaxed);
		QueryPerformanceCounter(&lastCalculation);
		completionTime = 0;  // Reset completion time
		totalTime = {};
		{
			std::lock_guard slowLock(slowTasksMutex);
			slowTaskRecords.clear();
			taskDurationStats = {};
			taskDurationGeneration = generation.load(std::memory_order_relaxed);
		}
	}

	void CompilationSet::ClearType(RE::BSShader::Type a_type)
	{
		std::scoped_lock lock(compilationMutex);
		const auto live = LiveGeneration(a_type);
		const auto stale = [&](const ShaderCompilationTask& task) {
			return task.GetType() == a_type && task.GetGeneration() != live;
		};
		std::erase_if(processedTasks, stale);
		parkedTasks.EraseIf(stale);
		for (auto* tasks : { &availableTasks, &demandedTasks, &tasksInProgress }) {
			for (auto it = tasks->begin(); it != tasks->end();) {
				if (!stale(*it)) {
					++it;
					continue;
				}
				// Never completes now; left in the totals, IsCompiling() would stay true.
				if (tasks == &tasksInProgress)
					DropUnfinishedLocked(*it);
				else
					totalTasks--;
				estimate.matrix.erase(it->GetId());
				it = tasks->erase(it);
			}
		}
	}

	std::string CompilationSet::GetHumanTime(double a_totalMs)
	{
		return Util::FormatDuration(a_totalMs);
	}

	std::string CompilationSet::GetStatsString(bool a_timeOnly, size_t a_workers)
	{
		std::scoped_lock lock(compilationMutex);
		// Calculate elapsed time since compilation started
		LARGE_INTEGER currentTime;
		QueryPerformanceCounter(&currentTime);

		// Cache-only batches leave the previous compilation's completion time intact.
		const bool pending = MatrixPending() || standalonePendingCount.load(std::memory_order_relaxed) != 0;
		const auto endTime = completionTime.load(std::memory_order_relaxed);
		const double totalMs = pending ? batch.ElapsedMs(currentTime.QuadPart, frequency.QuadPart) :
		                                 Util::QpcElapsedUs(lastReset.QuadPart, endTime ? endTime : currentTime.QuadPart, frequency.QuadPart) / 1000.0;

		auto timing = GetHumanTime(totalMs);
		if (pending && batch.compiling) {
			const double remainingMs = estimate.RemainingMs(currentTime.QuadPart, frequency.QuadPart, a_workers);
			if (remainingMs >= 1000.0)
				timing = I18n::GetSingleton()->Format("overlay.compile_remaining",
					{ { "elapsed", timing }, { "remaining", GetHumanTime(remainingMs) } }, "{elapsed} (about {remaining} left)");
		}
		if (a_timeOnly)
			return timing;

		return fmt::format("{}/{} (successful/total)\tfailed: {}\tdeduplicated: {}\tdisk cache: {}\tdigest hits: {}\tdigest misses: {}\tdigest time: {:.1f}ms ({} calls)\n{}: {}",
			(std::uint64_t)completedTasks,
			(std::uint64_t)totalTasks,
			(std::uint64_t)failedTasks,
			(std::uint64_t)cacheHitTasks,
			(std::uint64_t)diskHitTasks,
			(std::uint64_t)digestHitTasks,
			(std::uint64_t)digestMissTasks,
			(double)digestComputeTimeUs / 1000.0,
			(std::uint64_t)digestComputeCount,
			T("menu.advanced.column_elapsed", "Elapsed"),
			timing);
	}

	UpdateListener::UpdateListener(ShaderFileDependencyTracker* deps_) :
		deps(deps_) {}

	void UpdateListener::UpdateCache(const std::filesystem::path& filePath, SIE::ShaderCache* cache, bool& clearCache, bool& fileDone)
	{
		fileDone = true;
		// Skip directories
		std::error_code fsError;
		if (std::filesystem::is_directory(filePath, fsError) || fsError) {
			return;
		}
		// Extract file components
		const std::string extension = filePath.extension().string();
		const std::string shaderTypeString = filePath.stem().string();
		std::chrono::time_point<std::chrono::system_clock> modifiedTime{};
		auto shaderType = magic_enum::enum_cast<RE::BSShader::Type>(shaderTypeString, magic_enum::case_insensitive);
		// Check if the file exists and get its modified time
		const auto writeTime = std::filesystem::last_write_time(filePath, fsError);
		if (fsError)
			return;
		modifiedTime = std::chrono::clock_cast<std::chrono::system_clock>(writeTime);

		// Ensure the file is not a directory and is a valid shader file (.hlsl)
		const std::string lowerExtension = Util::ToLowerAscii(extension);
		if (lowerExtension == ".hlsl" || lowerExtension == ".hlsli") {
			for (auto* feature : Feature::GetFeatureList())
				if (feature->loaded)
					feature->OnShaderSourceChanged(filePath);
		}
		if (lowerExtension == ".hlsl") {
			// Update cache with the modified shader
			cache->InsertModifiedShaderMap(shaderTypeString, modifiedTime);

			// Attempt to mark the shader for recompilation
			bool foundPath = cache->Clear(filePath.string());

			if (!foundPath) {
				// File was not found in the the map so check its shader type
				const std::string parentDirName = Util::ToLowerAscii(filePath.parent_path().filename().string());

				// Check if the parent directory name matches "shaders" in a case-insensitive way
				if (lowerExtension == ".hlsl" && parentDirName == "shaders" && shaderType.has_value()) {
					cache->Clear(shaderType.value());
				} else {
					// If it's not specifically handled, clear all cache
					clearCache = true;
				}
			}
		}
		// Handle include file changes (.hlsli) by invalidating dependents
		else if (lowerExtension == ".hlsli") {
			// Normalize to absolute canonical path to match how dependencies are tracked
			std::error_code ec;
			auto canonicalPath = std::filesystem::weakly_canonical(filePath, ec);
			std::string pathStr = (ec ? filePath.string() : canonicalPath.string());
			// On Windows, normalize to lowercase to match TrackingIncludeHandler
#ifdef _WIN32
			pathStr = Util::ToLowerAscii(pathStr);
#endif
			// Invalidate all .hlsl files that depend on this .hlsli
			auto dependents = deps->GetDependents(pathStr);
			for (const auto& hlsl : dependents) {
				cache->Clear(hlsl);
			}
		}
		// Indicate that file processing is not yet complete
		fileDone = false;
	}

	void UpdateListener::processQueue()
	{
		SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
		std::unique_lock lock(actionMutex, std::defer_lock);
		auto cache = globals::shaderCache;
		while (cache->UseFileWatcher()) {
			lock.lock();
			if (!queue.empty()) {
				const auto addsInclude = [](const fileAction& event) {
					return (event.action == efsw::Actions::Add || event.action == efsw::Actions::Moved) && Util::IEndsWith(event.filename, ".hlsli");
				};
				if (std::ranges::any_of(queue, addsInclude))
					g_shaderIncludeParseCache.IncludeAdded();
				// Feature shaders are not dependency-tracked, so any edit may fix a failed compile.
				Util::ClearShaderCompileFailures();
				bool clearCache = false;
				for (fileAction fAction : queue) {
					// This thread has no outer handler, so a path the filesystem or a narrow conversion
					// rejects must not escape: skip that file and keep watching.
					try {
						const std::filesystem::path filePath = std::filesystem::path(std::format("{}\\{}", fAction.dir, fAction.filename));
						const std::string pathText = Util::PathToUtf8(filePath);
						bool fileDone = false;
						switch (fAction.action) {
						case efsw::Actions::Add:
							logger::debug("Detected Added path {}", pathText);
							UpdateCache(filePath, cache, clearCache, fileDone);
							break;
						case efsw::Actions::Delete:
							logger::debug("Detected Deleted path {}", pathText);
							break;
						case efsw::Actions::Modified:
							{
								std::error_code fsError;
								if (!std::filesystem::is_directory(filePath, fsError)) {
									logger::debug("Detected Changed path {}", pathText);
								}
							}
							UpdateCache(filePath, cache, clearCache, fileDone);
							break;
						case efsw::Actions::Moved:
							logger::debug("Detected Moved path {}", pathText);
							if (addsInclude(fAction) || Util::IEndsWith(fAction.filename, ".hlsl"))
								UpdateCache(filePath, cache, clearCache, fileDone);
							break;
						default:
							logger::error("Filewatcher received invalid action {}", magic_enum::enum_name(fAction.action));
						}
					} catch (const std::exception& e) {
						logger::warn("Filewatcher skipped a change in {}: {}", fAction.dir, e.what());
					}
				}
				if (clearCache) {
					// DeleteDiskCache() also resets boot-mismatch/rollback UI state that
					// the menu reads unsynchronized on the main thread; this watcher
					// thread only needs the on-disk directories gone.
					cache->DeleteDiskCacheFiles(true);
					// Clear() resets every feature's LazyShader instances without
					// synchronizing with the render thread's concurrent use of the raw
					// pointer -- defer it to the render thread instead of calling it
					// directly from this watcher thread.
					cache->RequestClear();
				}
				queue.clear();
			}
			lock.unlock();
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
		}
		queue.clear();
	}

	void UpdateListener::handleFileAction(efsw::WatchID watchid, const std::string& dir, const std::string& filename, efsw::Action action, std::string oldFilename)
	{
		std::lock_guard lock(actionMutex);
		if (queue.empty() || queue.back().action != action ||
			queue.back().filename != filename || queue.back().dir != dir ||
			queue.back().oldFilename != oldFilename || queue.back().watchID != watchid) {
			// only add if not a duplicate; esfw is very spammy
			queue.push_back({ watchid, dir, filename, action, oldFilename });
		}
	}
}
