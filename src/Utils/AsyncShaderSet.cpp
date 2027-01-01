#include "AsyncShaderSet.h"

#include <cassert>

namespace Util
{
	void AsyncShaderSet::Enqueue(std::wstring a_path, std::string a_entry, Defines a_defines, Stage a_stage, Assign a_assign)
	{
		++outstanding;
		uint32_t generation;
		{
			std::scoped_lock lock(shared->mutex);
			generation = shared->generation;
		}
		Submit(std::move(a_path), std::move(a_entry), std::move(a_defines), a_stage,
			[shared = shared, generation, assign = std::move(a_assign)](ID3D11DeviceChild* a_shader, ID3DBlob* a_bytecode) mutable {
				winrt::com_ptr<ID3D11DeviceChild> shader;
				shader.attach(a_shader);
				std::scoped_lock lock(shared->mutex);
				if (shared->generation != generation)
					return;
				winrt::com_ptr<ID3DBlob> bytecode;
				bytecode.copy_from(a_bytecode);
				shared->finished.push_back({ std::move(assign), std::move(shader), std::move(bytecode) });
			});
	}

	void AsyncShaderSet::MarkQueued()
	{
		failureGeneration = FailureGeneration();
		queueGeneration = QueueGeneration();
		queued = true;
		failed = false;
	}

	bool AsyncShaderSet::RetryFailed() const
	{
		return failed && !Pending() && failureGeneration != FailureGeneration();
	}

	bool AsyncShaderSet::LostToClear()
	{
		if (!Pending() || queueGeneration == QueueGeneration())
			return false;
		Cancel();
		return true;
	}

	void AsyncShaderSet::Publish()
	{
		if (!outstanding)
			return;
		std::vector<Finished> finished;
		{
			std::scoped_lock lock(shared->mutex);
			finished.swap(shared->finished);
		}
		assert(finished.size() <= outstanding);
		outstanding -= static_cast<uint32_t>(finished.size());
		for (auto& [assign, shader, bytecode] : finished) {
			if (shader)
				assign(shader.detach(), bytecode);
			else
				failed = true;
		}
	}

	void AsyncShaderSet::Cancel()
	{
		std::scoped_lock lock(shared->mutex);
		++shared->generation;
		shared->finished.clear();
		outstanding = 0;
		queued = false;
	}
}
