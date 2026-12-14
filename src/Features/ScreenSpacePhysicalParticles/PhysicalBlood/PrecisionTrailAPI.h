#pragma once

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>
#include <functional>
#include <vector>

// Precision's public V1 ABI, restricted to the version this integration requests.
// https://github.com/ersh1/Precision/blob/main/src/PrecisionAPI.h
// Copyright (c) 2023 Ersh. MIT License.
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.
namespace PhysicalBloodPrecision
{
	enum class Result : std::uint8_t
	{
		kOK,
		kAlreadyRegistered,
		kNotRegistered
	};
	struct HitModifier
	{
		enum class Type : std::uint8_t
		{
			kDamage,
			kStagger
		};
		enum class Operation : std::uint8_t
		{
			kAdditive,
			kMultiplicative
		};
		Type type;
		Operation operation;
		float value;
	};
	struct PreHitResult
	{
		bool ignoreHit{};
		std::vector<HitModifier> modifiers;
	};
	struct Hit
	{
		RE::Actor* attacker;
		RE::TESObjectREFR* target;
		RE::hkpRigidBody* hitBody;
		RE::hkpRigidBody* attackBody;
		RE::NiPoint3 position, normal, velocity;
		RE::hkpShapeKey hitShapeKey, attackShapeKey;
	};
	enum class FilterResult : std::uint8_t
	{
		kContinue,
		kCollide,
		kIgnore
	};
	enum class CollisionType : std::uint8_t
	{
		kDefault,
		kCurrent,
		kRightWeapon,
		kLeftWeapon
	};
	using PreHit = std::function<PreHitResult(const Hit&)>;
	using PostHit = std::function<void(const Hit&, const RE::HitData&)>;
	using PrePhysics = std::function<void(RE::bhkWorld*)>;
	using Filter = std::function<FilterResult(RE::bhkCollisionFilter*, std::uint32_t, std::uint32_t)>;
	class Interface
	{
	public:
		virtual Result AddPreHitCallback(SKSE::PluginHandle, PreHit&&) noexcept = 0;
		virtual Result AddPostHitCallback(SKSE::PluginHandle, PostHit&&) noexcept = 0;
		virtual Result AddPrePhysicsStepCallback(SKSE::PluginHandle, PrePhysics&&) noexcept = 0;
		virtual Result AddCollisionFilterComparisonCallback(SKSE::PluginHandle, Filter&&) noexcept = 0;
		virtual Result RemovePreHitCallback(SKSE::PluginHandle) noexcept = 0;
		virtual Result RemovePostHitCallback(SKSE::PluginHandle) noexcept = 0;
		virtual Result RemovePrePhysicsStepCallback(SKSE::PluginHandle) noexcept = 0;
		virtual Result RemoveCollisionFilterComparisonCallback(SKSE::PluginHandle) noexcept = 0;
		virtual float GetAttackCollisionCapsuleLength(RE::ActorHandle, CollisionType) const noexcept = 0;
	};
}
