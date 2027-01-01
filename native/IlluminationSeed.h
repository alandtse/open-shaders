// SPDX-License-Identifier: MIT
#pragma once

#include "Scene.h"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string>

namespace sdx {
namespace illumination_seed {
using Json = nlohmann::json;

// Keep this reader independent of the game DLL and its shader headers.
// Field names, bounds and migrations follow DX12/IlluminationSettings.h.
inline const Json& member(const Json& object, const char* name)
{
    static const Json missing = nullptr;
    const auto it = object.find(name);
    return it == object.end() ? missing : *it;
}

inline bool toggle(const Json& object, const char* name, bool fallback)
{
    const auto& value = member(object,name);
    return value.is_boolean() ? value.get<bool>() : fallback;
}

inline float slider(const Json& object, const char* name, float fallback, float low, float high)
{
    const auto& value = member(object,name);
    if (!value.is_number()) return fallback;
    const double number = value.get<double>();
    if (!std::isfinite(number) || std::abs(number) > (std::numeric_limits<float>::max)()) return fallback;
    return std::clamp(static_cast<float>(number),low,high);
}

inline int choice(const Json& object, const char* name, int fallback)
{
    const auto& value = member(object,name);
    if (!value.is_number_integer()) return fallback;
    const double number = value.get<double>();
    return number >= 0 && number <= 2 ? static_cast<int>(number) : fallback;
}

inline SignalFilter tuning(const Json& input, SignalFilter f, unsigned cap)
{
    f.spatial = slider(input,"spatialStrength",f.spatial,0,2);
    f.weight = slider(input,"historyWeight",f.weight,0,1);
    f.depth = slider(input,"depthTolerance",f.depth,0,.1f);
    f.normal = slider(input,"normalAgreement",f.normal,0,.999f);
    f.edge = slider(input,"edgeStrength",f.edge,0,1);
    const auto& frames = member(input,"historyFrames");
    if (frames.is_number_integer())
        f.frames = static_cast<std::uint32_t>(std::clamp<double>(frames.get<double>(),0,cap));
    return f;
}

inline void indirect(const Json& input, Illumination& rays, unsigned lane, const char* trace,
                     const char* mode, const char* filter, SignalFilter legacy)
{
    const std::uint32_t bit = 1u << lane;
    const auto& pattern = member(input,trace);
    const auto set = [&](std::uint32_t& mask, const char* key) {
        if (toggle(pattern,key,(mask & bit) != 0)) mask |= bit;
        else mask &= ~bit;
    };
    set(rays.quarter,"quarter");
    set(rays.checker,"checkerboard");

    auto& f = rays.filter[lane];
    f.mode = static_cast<Reconstruction>(choice(input,mode,static_cast<int>(f.mode)));
    const unsigned cap = lane == 3 ? 16u : 32u;
    const auto& settings = member(input,filter);
    if (!input.contains(mode) && input.contains(filter)) {
        // A preset written with the old defaults inherits today's tuning.
        // Check partial presets against the original loader's base values.
        const SignalFilter previous{1,.5f,.01f,.3f,cap};
        if (tuning(settings,previous,cap) == legacy) return;
    }
    f = tuning(settings,f,cap);
}

inline void direct(const Json& input, Illumination& rays)
{
    const auto& light = member(input,"direct");
    rays.allCast = toggle(light,"allLampsCastShadows",true);
    rays.shadows = toggle(light,"shadows",true);
    rays.directional = toggle(light,"dominantLight",true);
    rays.stochastic = toggle(light,"stochastic",true);
    rays.sizeByReach = toggle(light,"sizeByReach",true);
    rays.characterReceivers = toggle(light,"characterReceivers",true);
    rays.characterCasters = toggle(light,"characterCasters",true);
    rays.contactShadows = toggle(light,"contactShadows",true);
    rays.coloredShadows = toggle(light,"colouredShadows",true);
    rays.glowingSurfaces = toggle(light,"glowLamps",true);
    rays.glowStrength = slider(light,"glowStrength",1,0,4);
    rays.contactLength = slider(light,"contactLength",6,1,24);
    rays.microShadows = slider(light,"microShadows",1,0,1);
    rays.lampRays = static_cast<std::uint32_t>(std::round(slider(light,"samples",1,1,4)));
    rays.localRadius = slider(light,"lampSize",2,0,32);
    rays.authoredFill = slider(light,"authoredFill",0,0,1);
    rays.fixtureClearance = slider(light,"fixtureClearance",32,0,64);
    float diameter = slider(light,"sunSoftness",.5f,0,3);

    auto& f = rays.filter[0];
    f = tuning(member(light,"filter"),f,32);
    if (!light.contains("mode")) {
        if (!light.contains("filter")) {
            const SignalFilter legacy{1.5f,.15f,.006f,.9f,1};
            const auto overrides = tuning(member(input,"shadowNative"),legacy,32);
            if (overrides != legacy) f = overrides;
        }
        rays.stochastic = toggle(input,"stochasticShadows",rays.stochastic);
        rays.directional = toggle(input,"dominantLight",rays.directional);
        if (!light.contains("lampSize"))
            rays.localRadius = slider(input,"emitterRadius",rays.localRadius,0,32);
        if (!light.contains("sunSoftness"))
            diameter = slider(input,"angularRadius",diameter,0,3);
    }
    // The source's SunSpread takes a diameter. The viewer takes a radius.
    rays.sunDegrees = .5f * diameter;
    f.mode = static_cast<Reconstruction>(choice(light,"mode",toggle(light,"denoise",true) ? 2 : 0));
}
} // namespace illumination_seed

// Optional read-only startup seed. The native graphics profile loads next.
inline void seedIllumination(Camera& camera, const std::filesystem::path& path) noexcept
{
    using namespace illumination_seed;
    try {
        if (path.empty() || !std::filesystem::is_regular_file(path)) return;
        std::ifstream file(path,std::ios::binary | std::ios::ate);
        const std::streamoff bytes = file.tellg();
        if (bytes <= 0 || bytes > 4 * 1024 * 1024) return;
        std::string text(static_cast<std::size_t>(bytes),'\0');
        file.seekg(0);
        if (!file.read(text.data(),static_cast<std::streamsize>(bytes)) ||
            file.peek() != std::char_traits<char>::eof() || file.bad() || text.find('\0') != std::string::npos) return;
        const auto limitDepth = [](int depth, Json::parse_event_t, Json&) {
            if (depth > 64) throw std::length_error("DX12 settings nested too deeply");
            return true;
        };
        const auto root = Json::parse(text,limitDepth,false);
        if (root.is_discarded()) return;
        const auto& input = member(member(root,"DX12"),"RaytracedIllumination");
        if (!input.is_object()) return;

        // Preserve viewer-only settings and keep game material diagnostics
        // separate from the viewer's unrelated camera view numbering.
        auto rays = camera.illumination;
        const Illumination defaults{};
        rays.filter = defaults.filter;
        rays.quarter = defaults.quarter;
        rays.checker = defaults.checker;
        indirect(input,rays,1,"giTrace","giMode","giNative",{1,.5f,.015f,.9f,3});
        indirect(input,rays,2,"aoTrace","aoMode","aoNative",{1,.5f,.015f,.9f,1});
        indirect(input,rays,3,"reflectionTrace","reflectionMode","reflectionNative",{1,.8f,.015f,.9f,8});
        illumination_seed::direct(input,rays);
        rays.water = toggle(input,"waterReflections",true);
        rays.glossy = toggle(input,"glossyReflectionsOnly",true);
        rays.reflectionGlow = toggle(input,"reflectionEdgeGlow",true);
        rays.offscreen = toggle(input,"offscreenGI",true);
        rays.offscreenReflections = toggle(input,"offscreenReflections",true);
        rays.secondary = toggle(input,"secondaryShadows",true);
        rays.giStrength = slider(input,"giStrength",1.5f,0,3);
        rays.reflectionStrength = slider(input,"reflectionStrength",1.5f,0,3);
        rays.giDistance = slider(input,"giDistance",8192,128,32768);
        rays.reflectionDistance = slider(input,"reflectionDistance",8192,128,32768);
        rays.maxRoughness = slider(input,"maxRoughness",.5f,0,1);
        rays.glossiness = slider(input,"reflectionGlossiness",.7f,0,1);
        rays.waterStrength = std::round(100.f * slider(input,"waterReflectionStrength",.6f,0,1)) / 100.f;
        // The source serializes Screen before Rays, unlike the viewer.
        constexpr Illumination::AO ao[]{Illumination::AO::Off, Illumination::AO::Screen, Illumination::AO::Rays};
        rays.ao = ao[choice(input,"occlusion",2)];
        rays.aoRadius = slider(input,"aoRadius",64,4,128);
        rays.aoStrength = slider(input,"aoStrength",1,0,1);

        const bool directOn = toggle(member(input,"direct"),"enabled",true);
        const bool bounce = toggle(input,"enableGI",true);
        const bool reflections = toggle(input,"enableReflections",true);
        camera.illumination = rays;
        camera.direct = directOn;
        camera.bounce = bounce;
        camera.reflections = reflections;
    } catch (...) {
        // Missing, unreadable or malformed presets cannot block startup.
    }
}
} // namespace sdx
