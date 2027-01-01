#include "AsyncShaderSet.h"

#include "ShaderCache.h"

namespace Util
{
	void AsyncShaderSet::Submit(std::wstring a_path, std::string a_entry, Defines a_defines, Stage a_stage, Finish a_finish)
	{
		static_assert(static_cast<int>(Stage::Domain) == static_cast<int>(SIE::ShaderCache::StandaloneShaderClass::Domain));
		globals::shaderCache->EnqueueStandaloneShaderCompile(std::move(a_path), std::move(a_entry), std::move(a_defines),
			static_cast<SIE::ShaderCache::StandaloneShaderClass>(a_stage), std::move(a_finish));
	}

	uint64_t AsyncShaderSet::FailureGeneration()
	{
		return GetShaderCompileFailureGeneration();
	}

	uint64_t AsyncShaderSet::QueueGeneration()
	{
		return globals::shaderCache->GetStandaloneGeneration();
	}
}
