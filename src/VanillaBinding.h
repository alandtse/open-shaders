#pragma once

namespace RE
{
	class BSRenderPass;
}

namespace VanillaBinding
{
	/** Which of the shared constant buffers BindSharedConstantBuffers binds. */
	enum class SharedBuffers
	{
		All,       ///< PS b4-b6 (Permutation, SharedData, FeatureData) and CS b5-b6.
		DataOnly,  ///< PS and CS b5-b6 only, for passes that own PS b4 (Post Processing's Composite).
	};

	/** @brief Binds the shared constant buffers at the slots the shaders declare them on. */
	void BindSharedConstantBuffers(SharedBuffers a_buffers = SharedBuffers::All);
	/** @brief Binds current scene depth for custom pixel shaders. */
	void BindSceneDepth();
	/** @brief Binds shared buffers and non-conflicting depth for sun glare draws. */
	void BindSkyResources(const RE::BSRenderPass* a_pass);
	/** @brief Binds the shared buffers and lighting inputs of the grass vertex shader. */
	void BindGrassResources();
	/** @brief Binds the textures and samplers of the per-instance grass lighting to the vertex or compute stage. */
	void BindGrassLighting(bool a_compute);
	/** @brief Supplies vanilla resources required by the current custom draw. */
	void BindDrawResources();
}
