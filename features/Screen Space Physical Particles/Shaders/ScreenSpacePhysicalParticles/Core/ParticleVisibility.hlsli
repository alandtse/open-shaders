#ifndef SCREEN_SPACE_PHYSICAL_PARTICLES_VISIBILITY_INCLUDED
#define SCREEN_SPACE_PHYSICAL_PARTICLES_VISIBILITY_INCLUDED

#include "Common/FrameBuffer.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleCommon.hlsli"
#include "ScreenSpacePhysicalParticles/ParticleCulling.hlsli"

// Shares Counters at u7 after its fixed prefix so simulation stays within 8 UAVs; include after declaring Counters.
StructuredBuffer<SSPPRenderClass> SSPPVisibilityRenderClasses : register(t15);
static const uint SSPPVisibilityClassCapacity = 16u;
groupshared uint SSPPVisibleCount[SSPPVisibilityClassCapacity];
groupshared uint SSPPVisibleBase[SSPPVisibilityClassCapacity];
groupshared uint SSPPVisibleGranted[SSPPVisibilityClassCapacity];
groupshared uint SSPPVisibilityDiagnostics[SSPP_RENDER_DIAGNOSTIC_COUNT];
groupshared uint SSPPVisibilityInvalidProfiles;

// All group lanes (>= 16 threads) must call SSPPBeginRenderGroup.
void SSPPBeginRenderGroup(uint lane)
{
	if (lane < SSPPVisibilityClassCapacity)
		SSPPVisibleCount[lane] = 0u;
	if (lane < SSPP_RENDER_DIAGNOSTIC_COUNT)
		SSPPVisibilityDiagnostics[lane] = 0u;
	if (lane == 0u)
		SSPPVisibilityInvalidProfiles = 0u;
	GroupMemoryBarrierWithGroupSync();
}

void SSPPClassifyRenderState(uint renderClass, float4 position, float4 appearance, out uint result)
{
	result = SSPP_INVALID_ID;
	if (renderClass >= SSPPRegisteredRenderClassCount ||
		renderClass >= min(SSPPRenderClassCapacity, SSPPVisibilityClassCapacity)) {
		InterlockedAdd(SSPPVisibilityInvalidProfiles, 1u);
		InterlockedAdd(SSPPVisibilityDiagnostics[SSPP_RENDER_DIAGNOSTIC_INVALID_CLASS], 1u);
		return;
	}
	SSPPRenderClass descriptor = SSPPVisibilityRenderClasses[renderClass];
	if (descriptor.Enabled == 0u || descriptor.VertexCountPerInstance == 0u) {
		InterlockedAdd(SSPPVisibilityDiagnostics[SSPP_RENDER_DIAGNOSTIC_DISABLED_OR_MISSING], 1u);
		return;
	}
	if (!all(isfinite(position)) || !all(isfinite(appearance))) {
		InterlockedAdd(SSPPVisibilityInvalidProfiles, 1u);
		return;
	}
	float radius = max(appearance.x * max(descriptor.CullRadiusScale, 0.0f), 0.0f);
	float3 relative = position.xyz - FrameBuffer::CameraPosAdjust[0].xyz;
	if ((descriptor.CullingFlags & SSPP_RENDER_CULL_DISTANCE) != 0u && descriptor.MaximumDistance > 0.0f) {
		float limit = descriptor.MaximumDistance + radius;
		if (dot(relative, relative) > limit * limit) {
			InterlockedAdd(SSPPVisibilityDiagnostics[SSPP_RENDER_DIAGNOSTIC_DISTANCE_CULLED], 1u);
			return;
		}
	}
	if ((descriptor.CullingFlags & SSPP_RENDER_CULL_FRUSTUM) != 0u && !IsSphereVisible(position.xyz, radius)) {
		InterlockedAdd(SSPPVisibilityDiagnostics[SSPP_RENDER_DIAGNOSTIC_FRUSTUM_CULLED], 1u);
		return;
	}
	result = renderClass;
}

uint SSPPVisibleRenderClass(uint renderClass, float4 position, float4 appearance)
{
	uint result = SSPP_INVALID_ID;
	SSPPClassifyRenderState(renderClass, position, appearance, result);
	return result;
}

// All group lanes, including inactive ones, must call SSPPAppendRenderGroup.
void SSPPAppendRenderGroup(uint lane, uint particleID, uint visibleClass)
{
	uint local = 0u;
	if (visibleClass != SSPP_INVALID_ID)
		InterlockedAdd(SSPPVisibleCount[visibleClass], 1u, local);
	GroupMemoryBarrierWithGroupSync();
	if (lane < SSPPVisibilityClassCapacity) {
		SSPPVisibleGranted[lane] = 0u;
		SSPPVisibleBase[lane] = 0u;
		if (SSPPVisibleCount[lane] != 0u)
			SSPPVisibleGranted[lane] = SSPPReserveAppendBlock(Counters, SSPPRenderCounterBase + lane,
				SSPPListSegmentCapacity, SSPPVisibleCount[lane], SSPPVisibleBase[lane]);
		uint overflow = SSPPVisibleCount[lane] - SSPPVisibleGranted[lane];
		if (overflow != 0u)
			InterlockedAdd(SSPPVisibilityDiagnostics[SSPP_RENDER_DIAGNOSTIC_BIN_OVERFLOWS], overflow);
	}
	GroupMemoryBarrierWithGroupSync();
	if (visibleClass != SSPP_INVALID_ID) {
		if (local < SSPPVisibleGranted[visibleClass])
			Counters[SSPPRenderIndexBase + SSPPListAddress(visibleClass, SSPPVisibleBase[visibleClass] + local)] = particleID;
	}
	if (lane < SSPP_RENDER_DIAGNOSTIC_COUNT && SSPPVisibilityDiagnostics[lane] != 0u)
		InterlockedAdd(Counters[SSPPRenderDiagnosticsBase + lane], SSPPVisibilityDiagnostics[lane]);
	if (lane == 0u) {
		if (SSPPVisibilityInvalidProfiles != 0u)
			InterlockedAdd(Counters[SSPPDiagnosticsBase + SSPP_DIAGNOSTIC_INVALID_PROFILES], SSPPVisibilityInvalidProfiles);
		uint stale = SSPPVisibilityDiagnostics[SSPP_RENDER_DIAGNOSTIC_STALE_REFERENCES];
		if (stale != 0u)
			InterlockedAdd(Counters[SSPPLifecycleDiagnosticsBase + SSPP_LIFECYCLE_DIAGNOSTIC_STALE_REFERENCES], stale);
		uint overflow = SSPPVisibilityDiagnostics[SSPP_RENDER_DIAGNOSTIC_BIN_OVERFLOWS];
		if (overflow != 0u)
			InterlockedAdd(Counters[SSPPDiagnosticsBase + SSPP_DIAGNOSTIC_LIST_OVERFLOWS], overflow);
	}
}

#endif
