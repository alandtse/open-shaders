#include "IlluminationTextures.h"

#include "DX12TaskScheduler.h"
#include "IlluminationMip.h"
#include "RE/B/BSResourceNiBinaryStream.h"
#include "Utils/StringUtils.h"
#include "Utils/TracyZones.h"
#include "VideoMemoryBudget.h"

#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>

namespace DX12
{
	namespace
	{
		constexpr size_t kMaxEntries = 8192;
		constexpr size_t kBatchSize = 16;

		bool SeekMip(RE::BSResource::Stream& stream, uint64_t cursor, uint64_t offset)
		{
			using namespace RE::BSResource;
			uint64_t position = 0;
			const auto status = stream.DoSeek(offset, SeekMode::kSet, position);
			if (status != ErrorCode::kUnsupported)
				return status == ErrorCode::kNone && position == offset;
			constexpr size_t kSequentialLimit = 128 * DX12Native::VideoMemoryBudget::kMiB;
			constexpr size_t kChunkBytes = 16 * 1024;
			if (offset > kSequentialLimit || offset < cursor)
				return false;
			std::array<uint8_t, kChunkBytes> discard;
			while (cursor < offset) {
				uint64_t count = 0;
				const auto step = std::min<uint64_t>(offset - cursor, discard.size());
				if (stream.DoRead(discard.data(), step, count) != ErrorCode::kNone || count != step)
					return false;
				cursor += count;
			}
			return true;
		}

		bool ReadMaterial(std::string_view path, IlluminationTexture& output)
		{
			ZoneScopedN("RaytracedIllumination::ReadMaterial");
			IlluminationCrop crop;
			if (!crop.Parse(path))
				return false;
			const std::string name(path);
			std::optional<RE::BSResourceNiBinaryStream> file(std::in_place, name);
			if (!file->good() || !file->stream)
				return false;
			using namespace RE::BSResource;
			uint64_t cursor = 0;
			const auto read = [&](size_t offset, std::span<uint8_t> bytes) {
				if (cursor != offset && !SeekMip(*file->stream, cursor, offset)) {
					// A single-mip grass texture can require one rewind after probing its last texel row.
					if (offset >= cursor || !crop.grassThreshold)
						return false;
					file.emplace(name);
					if (!file->good() || !file->stream || !SeekMip(*file->stream, 0, offset))
						return false;
				}
				uint64_t count = 0;
				if (file->stream->DoRead(bytes.data(), bytes.size(), count) != ErrorCode::kNone || count != bytes.size())
					return false;
				cursor = offset + count;
				return true;
			};
			return ReadIlluminationMip(file->stream->totalSize, read, output, crop);
		}
	}

	struct IlluminationTextures::State : std::enable_shared_from_this<State>
	{
		std::mutex mutex;
		std::unordered_map<std::string, std::shared_ptr<const IlluminationTexture>> entries;
		std::deque<std::string> pending, responses, completed;
		const std::shared_ptr<const IlluminationTexture> unavailable = std::make_shared<IlluminationTexture>();
		bool scheduled = false, failed = false;

		void ScheduleLocked(const std::shared_ptr<TaskScheduler>& scheduler)
		{
			if ((pending.empty() && responses.empty()) || scheduled || failed)
				return;
			const auto work = [weak = weak_from_this(), pool = std::weak_ptr(scheduler)] {
				if (auto self = weak.lock())
					self->Run(pool);
			};
			scheduled = scheduler && scheduler->TrySubmit(TaskLane::SceneDecode, work);
		}

		void Run(const std::weak_ptr<TaskScheduler>& pool)
		{
			try {
				for (size_t i = 0; i < kBatchSize; ++i) {
					std::string path;
					{
						std::scoped_lock lock(mutex);
						// Visibility and glass need coverage before optional surface detail.
						auto& queue = pending.empty() ? responses : pending;
						if (queue.empty())
							break;
						path = std::move(queue.front());
						queue.pop_front();
					}
					auto image = std::make_shared<IlluminationTexture>();
					const bool valid = ReadMaterial(path, *image);
					std::scoped_lock lock(mutex);
					entries.at(path) = valid ? std::move(image) : unavailable;
					completed.push_back(std::move(path));
				}
				std::scoped_lock lock(mutex);
				scheduled = false;
				ScheduleLocked(pool.lock());
			} catch (...) {
				std::scoped_lock lock(mutex);
				failed = true;
				logger::error("[Raytraced Illumination] Material texture worker failed. Using fallback materials until reset.");
			}
		}
	};

	IlluminationTextures::IlluminationTextures() :
		state(std::make_shared<State>())
	{}

	std::shared_ptr<const IlluminationTexture> IlluminationTextures::Request(std::string_view path)
	{
		const auto full = path;
		IlluminationCrop crop;
		if (!crop.Parse(path) || path.empty() || path.size() >= MAX_PATH)
			return state->unavailable;
		auto key = Util::NormalizeTexturePath(path);
		if (!Util::IsValidTexturePath(key))
			return state->unavailable;
		key.append(full.substr(path.size()));
		std::scoped_lock lock(state->mutex);
		if (state->failed)
			return state->unavailable;
		if (const auto found = state->entries.find(key); found != state->entries.end()) {
			if (!found->second && !state->scheduled)
				state->ScheduleLocked(GetTaskScheduler());
			return found->second;
		}
		if (state->entries.size() >= kMaxEntries) {
			if (state->completed.empty())
				return {};
			state->entries.erase(state->completed.front());
			state->completed.pop_front();
		}
		state->entries.emplace(key, nullptr);
		(crop.response ? state->responses : state->pending).push_back(std::move(key));
		if (!state->scheduled)
			state->ScheduleLocked(GetTaskScheduler());
		return {};
	}
}
