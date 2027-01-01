#pragma once

#include "Utils/AsyncShaderSet.h"

#include <utility>
#include <vector>
#include <winrt/base.h>

namespace Util
{
	void SetResourceName(ID3D11DeviceChild* Resource, const char* Format, ...);

	/**
	 * @brief One standalone shader, queued on the shader cache's pool at its first Get().
	 *
	 * It is null until the compile finishes, and after a failed one until a source edit or Reset().
	 * Callers skip their pass meanwhile, and check Pending() before they report a failure.
	 * Call Get() from SetupResources so the shader is ready before the first frame needs it, and
	 * Reset() from the owning feature's ClearShaderCache().
	 * A finished shader arrives only in Get() or Publish(), both render thread. When several places in
	 * a frame must agree on whether it is ready, call those once in Feature::Reset and read get() elsewhere.
	 */
	template <typename ShaderT>
	class LazyShader
	{
	public:
		LazyShader() = default;
		LazyShader(const LazyShader&) = delete;
		LazyShader& operator=(const LazyShader&) = delete;

		/**
		 * @brief Returns the shader, queueing its compile on the first call.
		 * @param a_target Profile, read by tools/validate-runtime-shaders.py; the compile takes the stage from ShaderT.
		 * @param a_name Debug name for RenderDoc; the source path and entry point when null. Must outlive the compile.
		 */
		ShaderT* Get(const wchar_t* a_path, const std::vector<std::pair<const char*, const char*>>& a_defines, [[maybe_unused]] const char* a_target, const char* a_entry = "main", const char* a_name = nullptr)
		{
			if (!shader) {
				name = a_name;
				queue.Update([&](AsyncShaderSet& a_set) { a_set.Add<ShaderT>(shader, a_path, a_defines, a_entry); });
				SetName();
			}
			return shader.get();
		}

		/** @brief Drops the shader and any compile in flight; the next Get() queues it again. */
		void Reset()
		{
			queue.Cancel();
			shader = nullptr;
		}

		/** @brief Takes over a finished shader without queueing one. */
		void Publish()
		{
			queue.Publish();
			SetName();
		}

		/** @brief True until Get() or Publish() has taken over the queued compile's result. */
		bool Pending() const { return queue.Pending(); }

		/** @brief Returns the shader if it has arrived. */
		ShaderT* get() const { return shader.get(); }

		/** @brief True once the shader has arrived. */
		explicit operator bool() const { return get() != nullptr; }

	private:
		void SetName()
		{
			if (shader && name)
				Util::SetResourceName(shader.get(), std::exchange(name, nullptr));
		}

		winrt::com_ptr<ShaderT> shader;
		AsyncShaderSet queue;
		const char* name = nullptr;
	};
}
