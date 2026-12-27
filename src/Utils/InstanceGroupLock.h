#pragma once

#include <mutex>
#include <thread>

namespace Util
{
	/** @brief Protects the engine's multistream instance groups while copying their records. */
	class InstanceGroupLock
	{
	public:
		InstanceGroupLock() :
			InstanceGroupLock(std::try_to_lock)
		{
			while (!owns) {
				std::this_thread::yield();
				owns = _InterlockedCompareExchange(word, 1, 0) == 0;
			}
		}

		/** @brief Optional consumers can defer capture instead of waiting for streamed grass. */
		explicit InstanceGroupLock(std::try_to_lock_t)
		{
			static REL::Relocation<volatile long*> address{ REL::VariantID(524610, 411250, 0x317C990) };
			word = address.get();
			owns = _InterlockedCompareExchange(word, 1, 0) == 0;
		}

		~InstanceGroupLock()
		{
			if (owns)
				_InterlockedExchange(word, 0);
		}
		InstanceGroupLock(const InstanceGroupLock&) = delete;
		InstanceGroupLock& operator=(const InstanceGroupLock&) = delete;
		explicit operator bool() const noexcept { return owns; }

	private:
		volatile long* word;
		bool owns;
	};
}
