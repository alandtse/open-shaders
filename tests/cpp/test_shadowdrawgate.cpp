// Unit tests for the gate between collecting a shadow light's casters and drawing them
// (src/Features/LightLimitFix/ShadowDrawGate.h).

#include "Features/LightLimitFix/ShadowDrawGate.h"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <utility>

namespace
{
	/// Counts references like NiRefObject: releasing the last one destroys the light, whoever else still points to it.
	struct Light
	{
		int casters = 0;
		uint32_t references = 1;
		bool destroyed = false;

		uint32_t GetRefCount() const { return references; }
	};

	class Reference
	{
	public:
		Reference() = default;
		explicit Reference(Light* a_light) :
			light(a_light) { ++light->references; }
		Reference(Reference&& a_other) noexcept :
			light(std::exchange(a_other.light, nullptr)) {}
		Reference& operator=(Reference&& a_other) noexcept
		{
			std::swap(light, a_other.light);
			return *this;
		}
		~Reference()
		{
			if (light && --light->references == 0)
				light->destroyed = true;
		}

	private:
		Light* light = nullptr;
	};
	using Gate = ShadowDrawGate<Light, Reference>;

	struct Scene
	{
		Gate gate;
		bool clearWorks = true;
		int clears = 0;

		bool Clear(Light& light)
		{
			++clears;
			if (clearWorks)
				light.casters = 0;
			return clearWorks;
		}
		bool Collect(Light& light, uint32_t frame = 1)
		{
			if (!gate.BeginCollect(&light, frame, 0, [&] { return Clear(light); }))
				return false;
			++light.casters;
			return true;
		}
		bool Draw(Light& light, bool complete = true)
		{
			return gate.Draw(&light, [&] {
				if (complete)
					light.casters = 0;
				return complete;
			});
		}
		void Settle(bool release = true)
		{
			gate.Settle([&](const Gate::Entry& entry) { return Clear(*entry.light); }, release);
		}
	};
}

TEST_CASE("A collected shadow light is drawn once and needs no clearing", "[llf][shadowdrawgate]")
{
	Light light;
	Scene scene;
	REQUIRE(scene.Collect(light));
	REQUIRE(scene.gate.Waiting(&light));
	REQUIRE(scene.Draw(light));
	REQUIRE_FALSE(scene.gate.Waiting(&light));
	REQUIRE_FALSE(scene.Draw(light));
	scene.Settle();
	REQUIRE(scene.clears == 0);
	REQUIRE(scene.Collect(light, 2));
}

TEST_CASE("A shadow light that did not collect is never drawn", "[llf][shadowdrawgate]")
{
	Light light;
	Scene scene;
	bool rendered = false;
	const auto render = [&] { return rendered = true; };
	REQUIRE_FALSE(scene.gate.Draw(&light, render));
	REQUIRE_FALSE(scene.gate.Draw(nullptr, render));
	REQUIRE(scene.Collect(light));
	scene.Settle();
	REQUIRE_FALSE(scene.gate.Draw(&light, render));
	REQUIRE_FALSE(rendered);
}

TEST_CASE("Every undrawn shadow light is cleared when its draw is skipped", "[llf][shadowdrawgate]")
{
	Light sun;
	Light torch;
	Light lantern;
	Scene scene;
	REQUIRE(scene.Collect(sun));
	REQUIRE(scene.Collect(torch));
	REQUIRE(scene.Collect(lantern));
	REQUIRE(scene.Draw(torch));
	REQUIRE_FALSE(scene.Draw(lantern, false));
	REQUIRE_FALSE(scene.gate.Waiting(&lantern));
	REQUIRE_FALSE(scene.Draw(lantern));
	REQUIRE(lantern.casters == 1);
	scene.Settle();
	REQUIRE(scene.clears == 2);
	REQUIRE(sun.casters == 0);
	REQUIRE(lantern.casters == 0);
	REQUIRE(scene.gate.Waiting(&sun) == nullptr);
}

TEST_CASE("A second collect in the same frame is refused", "[llf][shadowdrawgate]")
{
	Light light;
	Scene scene;
	REQUIRE(scene.Collect(light));
	REQUIRE_FALSE(scene.Collect(light));
	REQUIRE(light.casters == 1);
	REQUIRE(scene.Draw(light));
	REQUIRE_FALSE(scene.Collect(light));
	REQUIRE(light.casters == 0);
}

TEST_CASE("A shadow light removed from the scene stays alive until it settles", "[llf][shadowdrawgate]")
{
	Light light;
	Scene scene;
	REQUIRE(scene.Collect(light));
	REQUIRE(--light.references == 1);
	REQUIRE(scene.Draw(light));
	REQUIRE_FALSE(light.destroyed);
	scene.Settle();
	REQUIRE(light.destroyed);
}

TEST_CASE("The sun, whose owner counts no references, is not destroyed when it settles", "[llf][shadowdrawgate]")
{
	Light sun;
	Scene scene;
	sun.references = 0;
	REQUIRE(scene.Collect(sun));
	REQUIRE(scene.Draw(sun));
	scene.Settle();
	REQUIRE(scene.Collect(sun, 2));
	scene.Settle();
	REQUIRE(sun.casters == 0);
	REQUIRE(sun.references == 0);
	REQUIRE_FALSE(sun.destroyed);
}

TEST_CASE("A shadow light kept during a teardown is cleared once and not drawn", "[llf][shadowdrawgate]")
{
	Light light;
	Scene scene;
	REQUIRE(scene.Collect(light));
	scene.Settle(false);
	REQUIRE(light.casters == 0);
	REQUIRE(light.references == 2);
	REQUIRE_FALSE(scene.Draw(light));
	REQUIRE_FALSE(scene.Collect(light));
	scene.Settle();
	REQUIRE(scene.clears == 1);
	REQUIRE(light.references == 1);
	REQUIRE(scene.Collect(light, 2));
}

TEST_CASE("A shadow light whose casters cannot be cleared waits until they can", "[llf][shadowdrawgate]")
{
	Light light;
	Light undrawn;
	Scene scene;
	REQUIRE(scene.Collect(light));
	scene.clearWorks = false;
	scene.Settle(false);
	scene.Settle();
	REQUIRE(scene.clears == 1);
	REQUIRE(light.references == 1);
	REQUIRE(scene.Collect(undrawn, 2));
	REQUIRE_FALSE(scene.Collect(light, 2));
	REQUIRE_FALSE(scene.Draw(light));
	scene.clearWorks = true;
	REQUIRE(scene.Collect(light, 3));
	REQUIRE(scene.clears == 3);
	REQUIRE(light.casters == 1);
	REQUIRE(scene.Draw(light));
	scene.Settle();
	REQUIRE(undrawn.casters == 0);
	REQUIRE(scene.clears == 4);
	REQUIRE(scene.Collect(light, 4));
	REQUIRE(scene.clears == 4);
}
