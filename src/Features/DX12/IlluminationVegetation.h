#pragma once

#include <memory>
#include <vector>

namespace DX12
{
	struct Grid;
	struct Shape;
}

namespace DX12Native
{
	/** @brief Keeps loaded grass and distant trees in the shared scene independently of camera culling. */
	class IlluminationVegetation
	{
	public:
		/** @brief Returns true only when the set of ready placements changes. */
		bool Update(const DX12::Grid& grid, float distance, bool trees);
		/** @brief Continue sliced vegetation work without delaying the next step until a periodic scan. */
		[[nodiscard]] bool Pending(bool trees) const;
		/** @brief Whether any decoded groups can contribute. */
		[[nodiscard]] bool Empty() const;
		/** @brief Publish immutable geometry with the world snapshot. */
		void Append(std::vector<std::shared_ptr<const DX12::Shape>>& shapes) const;

	private:
		struct State;
		std::shared_ptr<State> state;
	};
}
