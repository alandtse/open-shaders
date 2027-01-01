#pragma once

#include <cstdint>
#include <d3d11.h>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>
#include <winrt/base.h>

namespace Util
{
	/**
	 * @brief Shaders compiled on the shader cache's pool and handed to their targets on the owner's thread.
	 * Only Add and Publish write the targets, so the owner reads them without locking. Use it for every shader a
	 * feature compiles: a blocking compile in SetupResources freezes the game before its first frame.
	 */
	class AsyncShaderSet
	{
	public:
		using Defines = std::vector<std::pair<const char*, const char*>>;

		/**
		 * @brief Clears a_target and queues its compile; the shader lands at the first Publish after it finishes.
		 * @tparam T Shader interface, always spelled out: tools/validate-runtime-shaders.py reads the stage from the call.
		 * @param a_defines Name/value pairs that must outlive the compile (string literals do).
		 * @param a_bytecode Receives the bytecode together with the shader, for creating input layouts.
		 */
		template <class T>
		void Add(winrt::com_ptr<std::type_identity_t<T>>& a_target, std::wstring a_path, Defines a_defines = {}, std::string a_entry = "main",
			winrt::com_ptr<ID3DBlob>* a_bytecode = nullptr)
		{
			a_target = nullptr;
			if (a_bytecode)
				*a_bytecode = nullptr;
			Enqueue(std::move(a_path), std::move(a_entry), std::move(a_defines), StageOf<T>(),
				[&a_target, a_bytecode](ID3D11DeviceChild* a_shader, const winrt::com_ptr<ID3DBlob>& a_blob) {
					a_target.attach(static_cast<T*>(a_shader));
					if (a_bytecode)
						*a_bytecode = a_blob;
				});
		}

		/**
		 * @brief Publishes, and queues the whole set when it is new, was cancelled, lost its compiles to a shader cache clear, or a source edit may fix a failure.
		 * Call it from SetupResources, so compiling starts at once, and every frame until the shaders are ready.
		 * @param a_queue Receives this set and calls Add for every shader.
		 */
		template <class Queue>
		void Update(Queue&& a_queue)
		{
			Publish();
			if (queued && !RetryFailed() && !LostToClear())
				return;
			MarkQueued();
			a_queue(*this);
		}

		/** @brief Hands every finished shader to its target. */
		void Publish();

		/** @brief True while a queued compile has not been published. */
		bool Pending() const { return outstanding != 0; }

		/** @brief Forgets every queued compile; results still in flight are released on arrival. */
		void Cancel();

	private:
		/** @brief Order matches SIE::ShaderCache::StandaloneShaderClass. */
		enum class Stage
		{
			Vertex,
			Pixel,
			Compute,
			Geometry,
			Hull,
			Domain
		};

		template <class T>
		static constexpr Stage StageOf()
		{
			if constexpr (std::is_same_v<T, ID3D11VertexShader>)
				return Stage::Vertex;
			else if constexpr (std::is_same_v<T, ID3D11PixelShader>)
				return Stage::Pixel;
			else if constexpr (std::is_same_v<T, ID3D11GeometryShader>)
				return Stage::Geometry;
			else if constexpr (std::is_same_v<T, ID3D11HullShader>)
				return Stage::Hull;
			else if constexpr (std::is_same_v<T, ID3D11DomainShader>)
				return Stage::Domain;
			else {
				static_assert(std::is_same_v<T, ID3D11ComputeShader>, "Not a D3D11 shader interface");
				return Stage::Compute;
			}
		}

		using Assign = std::function<void(ID3D11DeviceChild*, const winrt::com_ptr<ID3DBlob>&)>;

		struct Finished
		{
			Assign assign;
			winrt::com_ptr<ID3D11DeviceChild> shader;  ///< Null when the compile failed.
			winrt::com_ptr<ID3DBlob> bytecode;
		};

		/** @brief State the pool's callbacks reach, kept alive by them past the set's lifetime. */
		struct Shared
		{
			std::mutex mutex;
			uint32_t generation = 0;
			std::vector<Finished> finished;
		};

		using Finish = std::function<void(ID3D11DeviceChild*, ID3DBlob*)>;

		/** @brief Hands a compile to the shader cache. Defined with the two generations in AsyncShaderSubmit.cpp, which unit tests replace. */
		static void Submit(std::wstring a_path, std::string a_entry, Defines a_defines, Stage a_stage, Finish a_finish);
		static uint64_t FailureGeneration();
		/** @brief Changes when a cache clear drops every queued compile without a callback. */
		static uint64_t QueueGeneration();

		void Enqueue(std::wstring a_path, std::string a_entry, Defines a_defines, Stage a_stage, Assign a_assign);
		void MarkQueued();
		bool RetryFailed() const;
		bool LostToClear();

		std::shared_ptr<Shared> shared = std::make_shared<Shared>();
		uint32_t outstanding = 0;
		uint64_t failureGeneration = 0;  ///< FailureGeneration() when Update last queued.
		uint64_t queueGeneration = 0;    ///< QueueGeneration() when Update last queued.
		bool queued = false;
		bool failed = false;
	};
}
