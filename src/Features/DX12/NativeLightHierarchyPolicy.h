#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <numeric>
#include <span>
#include <utility>
#include <vector>

namespace DX12Native::LightHierarchy
{
	inline constexpr uint32_t kInvalid = UINT32_MAX;

	struct Emitter
	{
		std::array<float, 3> center{};
		float radius = 0.0f;
		float strength = 0.0f;
		uint32_t inventoryIndex = kInvalid;
		uint64_t identity = 0;
		bool operator==(const Emitter&) const = default;
	};

	// StructuredBuffer ABI: three 16-byte rows. Node indices are local to
	// a subtree; inventoryIndex is global to the paired NativeLLF snapshot.
	struct Node
	{
		std::array<float, 3> lower{};
		float radius = 0.0f;
		std::array<float, 3> upper{};
		float strength = 0.0f;
		uint32_t left = kInvalid, right = kInvalid, inventoryIndex = kInvalid, sourceSlot = kInvalid;
		bool Leaf() const { return left == kInvalid; }
	};
	static_assert(sizeof(Node) == 48);

	struct Subtree
	{
		std::vector<Emitter> emitters;
		std::vector<Node> nodes;
		double buildCost = 0.0;
	};

	struct Publication
	{
		uint32_t scope = 0;
		uint64_t revision = 0;
		std::shared_ptr<const Subtree> prepared, dynamic;
	};

	inline bool Eligible(const Emitter& e)
	{
		return e.inventoryIndex != kInvalid && e.radius > 0.0f && std::isfinite(e.radius) &&
		       e.strength > 0.0f && std::isfinite(e.strength) &&
		       std::ranges::all_of(e.center, [](float x) { return std::isfinite(x); });
	}

	inline Node Leaf(const Emitter& e, uint32_t sourceSlot)
	{
		return { e.center, e.radius, e.center, e.strength, kInvalid, kInvalid, e.inventoryIndex, sourceSlot };
	}

	inline Node Merge(const Node& a, const Node& b, uint32_t left, uint32_t right)
	{
		Node result{};
		for (size_t axis = 0; axis < 3; ++axis) {
			result.lower[axis] = std::min(a.lower[axis], b.lower[axis]);
			result.upper[axis] = std::max(a.upper[axis], b.upper[axis]);
		}
		result.radius = std::max(a.radius, b.radius);
		result.strength = float(std::min(double(a.strength) + double(b.strength), double(std::numeric_limits<float>::max())));
		result.left = left;
		result.right = right;
		return result;
	}

	inline double Cost(const Subtree& tree)
	{
		double result = 0.0;
		for (const auto& node : tree.nodes) {
			if (node.Leaf())
				continue;
			std::array<double, 3> extent{};
			for (size_t axis = 0; axis < 3; ++axis)
				extent[axis] = double(node.upper[axis]) - node.lower[axis] + 2.0 * node.radius;
			result += extent[0] * extent[1] + extent[1] * extent[2] + extent[2] * extent[0];
		}
		return result;
	}

	inline uint32_t BuildNode(Subtree& tree, std::span<uint32_t> order)
	{
		const auto index = uint32_t(tree.nodes.size());
		tree.nodes.emplace_back();
		if (order.size() == 1) {
			tree.nodes[index] = Leaf(tree.emitters[order.front()], order.front());
			return index;
		}
		auto lower = tree.emitters[order.front()].center;
		auto upper = lower;
		for (auto slot : order)
			for (size_t axis = 0; axis < 3; ++axis) {
				lower[axis] = std::min(lower[axis], tree.emitters[slot].center[axis]);
				upper[axis] = std::max(upper[axis], tree.emitters[slot].center[axis]);
			}
		size_t axis = 0;
		for (size_t candidate = 1; candidate < 3; ++candidate)
			if (double(upper[candidate]) - lower[candidate] > double(upper[axis]) - lower[axis])
				axis = candidate;
		const size_t mid = order.size() / 2;
		std::nth_element(order.begin(), order.begin() + mid, order.end(), [&](uint32_t a, uint32_t b) {
			const auto x = tree.emitters[a].center[axis], y = tree.emitters[b].center[axis];
			return x == y ? a < b : x < y;
		});
		const auto left = BuildNode(tree, order.first(mid));
		const auto right = BuildNode(tree, order.subspan(mid));
		tree.nodes[index] = Merge(tree.nodes[left], tree.nodes[right], left, right);
		return index;
	}

	inline std::shared_ptr<const Subtree> Build(std::vector<Emitter> emitters)
	{
		auto result = std::make_shared<Subtree>();
		result->emitters = std::move(emitters);
		if (!result->emitters.empty()) {
			std::vector<uint32_t> order(result->emitters.size());
			std::iota(order.begin(), order.end(), 0u);
			result->nodes.reserve(order.size() * 2 - 1);
			BuildNode(*result, order);
			result->buildCost = Cost(*result);
		}
		return result;
	}

	// All input is owned by the producer. No camera dependence, GPU calls,
	// engine pointers, or renderer-thread traversal. Refit retains topology.
	inline std::shared_ptr<const Subtree> Update(std::span<const Emitter> input, const std::shared_ptr<const Subtree>& previous = {})
	{
		std::vector<Emitter> emitters;
		emitters.reserve(input.size());
		for (const auto& emitter : input)
			if (Eligible(emitter))
				emitters.push_back(emitter);
		if (previous && emitters == previous->emitters)
			return previous;
		const bool sameMembership = previous && emitters.size() == previous->emitters.size() &&
			std::equal(emitters.begin(), emitters.end(), previous->emitters.begin(), [](const auto& a, const auto& b) {
				return a.identity == b.identity && a.inventoryIndex == b.inventoryIndex;
			});
		if (!sameMembership || emitters.empty())
			return Build(std::move(emitters));
		auto result = std::make_shared<Subtree>(*previous);
		result->emitters = std::move(emitters);
		for (size_t i = result->nodes.size(); i-- > 0;) {
			auto& node = result->nodes[i];
			if (node.Leaf())
				node = Leaf(result->emitters[node.sourceSlot], node.sourceSlot);
			else
				node = Merge(result->nodes[node.left], result->nodes[node.right], node.left, node.right);
		}
		// Large movement can make a refitted tree ineffective. Rebuild only
		// when the spatial cost has materially degraded from its last build.
		if (result->buildCost > 0.0 && Cost(*result) > 2.0 * result->buildCost)
			return Build(std::move(result->emitters));
		return result;
	}

	inline Publication Publish(uint32_t scope, uint64_t revision, std::span<const Emitter> emitters, size_t preparedCount,
		const Publication* previous = nullptr)
	{
		preparedCount = std::min(preparedCount, emitters.size());
		const bool compatible = previous && previous->scope == scope;
		return { scope, revision,
			Update(emitters.first(preparedCount), compatible ? previous->prepared : nullptr),
			Update(emitters.subspan(preparedCount), compatible ? previous->dynamic : nullptr) };
	}

	// Conservative nonzero support: only reject a subtree if every emitter
	// is out of reach. Cone and normal tests belong to leaf evaluation, not
	// to an optimistic internal-node approximation.
	inline double Importance(const Node& node, const std::array<float, 3>& receiver, float reach)
	{
		if (!(node.strength > 0.0f) || !(reach > 0.0f) || !std::isfinite(reach))
			return 0.0;
		double distanceSquared = 0.0;
		for (size_t axis = 0; axis < 3; ++axis) {
			if (!std::isfinite(receiver[axis]))
				return 0.0;
			const double delta = std::max({ double(node.lower[axis]) - receiver[axis], double(receiver[axis]) - node.upper[axis], 0.0 });
			distanceSquared += delta * delta;
		}
		const double radius = double(node.radius) * reach;
		if (distanceSquared >= radius * radius)
			return 0.0;
		return std::max(double(node.strength) / std::max(distanceSquared, 1.0), 1e-30);
	}

	struct Sample
	{
		uint32_t inventoryIndex = kInvalid;
		double probability = 0.0;
	};

	inline double BranchProbability(double a, double b)
	{
		if (!(a > 0.0))
			return 0.0;
		if (!(b > 0.0))
			return 1.0;
		constexpr double floor = 1.0 / 256.0;
		return std::clamp(a / (a + b), floor, 1.0 - floor);
	}

	// CPU reference of the shader traversal, including root mixture PDF.
	inline Sample Select(const Publication& publication, const std::array<float, 3>& receiver, float reach, double u)
	{
		if (!std::isfinite(u))
			return {};
		u = std::clamp(u, 0.0, std::nextafter(1.0, 0.0));
		const auto score = [&](const std::shared_ptr<const Subtree>& tree) {
			return tree && !tree->nodes.empty() ? Importance(tree->nodes.front(), receiver, reach) : 0.0;
		};
		const double a = score(publication.prepared), b = score(publication.dynamic);
		if (!(a + b > 0.0))
			return {};
		const double rootProbability = BranchProbability(a, b);
		const bool usePrepared = u < rootProbability;
		double probability = usePrepared ? rootProbability : 1.0 - rootProbability;
		if (!(probability > 0.0))
			return {};
		u = usePrepared ? u / probability : (u - rootProbability) / probability;
		const auto& tree = *(usePrepared ? publication.prepared : publication.dynamic);
		uint32_t index = 0;
		while (!tree.nodes[index].Leaf()) {
			const auto& node = tree.nodes[index];
			const double left = Importance(tree.nodes[node.left], receiver, reach);
			const double right = Importance(tree.nodes[node.right], receiver, reach);
			if (!(left + right > 0.0))
				return {};  // Conservative parent bound admitted an empty region.
			const double p = BranchProbability(left, right);
			const bool chooseLeft = u < p;
			const double conditional = chooseLeft ? p : 1.0 - p;
			if (!(conditional > 0.0))
				return {};
			probability *= conditional;
			u = chooseLeft ? u / conditional : (u - p) / conditional;
			index = chooseLeft ? node.left : node.right;
		}
		return { tree.nodes[index].inventoryIndex, probability };
	}
}
