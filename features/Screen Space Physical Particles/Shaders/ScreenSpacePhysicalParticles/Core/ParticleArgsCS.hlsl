#include "ScreenSpacePhysicalParticles/Core/ParticleEmitterCommon.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleRibbon.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleStereo.hlsli"

RWByteAddressBuffer IndirectArguments : register(u0);
RWByteAddressBuffer PreparationArguments : register(u1);
RWByteAddressBuffer FreeArguments : register(u2);
RWByteAddressBuffer RibbonArguments : register(u3);
RWStructuredBuffer<uint> Counters : register(u7);
StructuredBuffer<SSPPRenderClass> RenderClasses : register(t0);

void ResetCounters(uint index)
{
	if (index < SSPP_SIMULATION_CLASS_COUNT)
		Counters[SSPPOutputCounterBase + index] = 0u;
	if (index < SSPPRenderClassCapacity)
		Counters[SSPPRenderCounterBase + index] = 0u;
	if (index < SSPP_ROUTE_COUNT)
		Counters[SSPPRouteCounterBase + index] = 0u;
	if (index < min(SSPPRegisteredPersistentListCount, SSPP_MAX_PERSISTENT_LISTS) &&
		(SSPPPersistentRebuildMask & (1u << index)) != 0u) {
		uint parity = (SSPPPersistentDestinationParityMask >> index) & 1u;
		uint destination = parity != 0u ? SSPPPersistentCounterBaseB : SSPPPersistentCounterBaseA;
		Counters[destination + index] = 0u;
		InterlockedAdd(Counters[SSPPLifecycleDiagnosticsBase + SSPP_LIFECYCLE_DIAGNOSTIC_MAINTENANCE_RUNS], 1u);
	}
	if (index == 0u) {
		Counters[RibbonQueueCount] = 0u;
		Counters[RibbonQueueCount + 1u] = 0u;
		Counters[SSPPEventCountCounter] = 0u;
		Counters[SSPPFrameCulledCounter] = 0u;
		Counters[SSPPFrameRequestCounter] = min(SSPPCPURequestCount, SSPPMaxFrameRequests);
		Counters[SSPPEmissionChunkCounter] = 0u;
		Counters[SSPPActiveEmitterCounter] = 0u;
	}
	if (index < SSPP_RENDER_DIAGNOSTIC_COUNT)
		Counters[SSPPRenderDiagnosticsBase + index] = 0u;
}

[numthreads(64, 1, 1)] void ResetDynamicCountersMain(uint3 dispatchID : SV_DispatchThreadID) {
	uint simulationClass = dispatchID.x;
	if (simulationClass < SSPP_SIMULATION_CLASS_COUNT)
		Counters[SSPPOutputCounterBase + simulationClass] = 0u;
}

	[numthreads(64, 1, 1)] void BuildRouteArgsMain(uint3 dispatchID : SV_DispatchThreadID)
{
	uint routeID = dispatchID.x;
	if (routeID >= SSPP_ROUTE_COUNT)
		return;
	if (routeID == 0u) {
		uint eventCount = min(Counters[SSPPEventCountCounter], SSPPEventCapacity);
		PreparationArguments.Store(0u, (eventCount + 63u) / 64u);
		PreparationArguments.Store(4u, 1u);
		PreparationArguments.Store(8u, 1u);
	}

	bool validRoute = routeID < SSPP_SIMULATION_CLASS_COUNT;
	if (routeID >= SSPP_PERSISTENT_ROUTE_BASE && routeID < SSPP_FREE_RETURN_ROUTE)
		validRoute = routeID - SSPP_PERSISTENT_ROUTE_BASE < SSPPRegisteredPersistentListCount;
	validRoute = validRoute || routeID == SSPP_FREE_RETURN_ROUTE ||
	             routeID == SSPP_QUARANTINE_ROUTE;
	uint particleCount = validRoute ? min(
										  Counters[SSPPRouteCounterBase + routeID], SSPPListSegmentCapacity) :
	                                  0u;

	uint argumentBase = routeID * 3u * 4u;
	uint threads = routeID == SSPP_FREE_RETURN_ROUTE ? 64u : SSPP_TRANSITION_THREADS;
	IndirectArguments.Store(argumentBase, (particleCount + threads - 1u) / threads);
	IndirectArguments.Store(argumentBase + 4u, 1u);
	IndirectArguments.Store(argumentBase + 8u, 1u);
}

void BuildSimulationArguments(uint index, uint inputParity)
{
	if (index < SSPP_SIMULATION_CLASS_COUNT) {
		uint particleCount = min(
			Counters[SSPPInputCounterBase + index],
			SSPPListSegmentCapacity);
		uint argumentBase = index * 3u * 4u;
		IndirectArguments.Store(argumentBase, (particleCount + 63u) / 64u);
		IndirectArguments.Store(argumentBase + 4u, 1u);
		IndirectArguments.Store(argumentBase + 8u, 1u);
	}
	if (index < SSPPRegisteredPersistentListCount) {
		uint parity = (inputParity >> index) & 1u;
		uint counterBase = parity != 0u ?
		                       SSPPPersistentCounterBaseB :
		                       SSPPPersistentCounterBaseA;
		uint particleCount = min(
			Counters[counterBase + index], SSPPListSegmentCapacity);
		uint argumentBase = index * 3u * 4u;
		PreparationArguments.Store(argumentBase, (particleCount + 63u) / 64u);
		PreparationArguments.Store(argumentBase + 4u, 1u);
		PreparationArguments.Store(argumentBase + 8u, 1u);
		uint builtinBase = (SSPP_MAX_PERSISTENT_LISTS + index) * 3u * 4u;
		PreparationArguments.Store(builtinBase,
			(particleCount + SSPP_BUILTIN_MAINTENANCE_THREADS - 1u) / SSPP_BUILTIN_MAINTENANCE_THREADS);
		PreparationArguments.Store(builtinBase + 4u, 1u);
		PreparationArguments.Store(builtinBase + 8u, 1u);
	}
}

[numthreads(64, 1, 1)] void BuildSimulationArgsMain(uint3 dispatchID : SV_DispatchThreadID) {
	BuildSimulationArguments(dispatchID.x, SSPPPersistentDestinationParityMask);
}

	[numthreads(64, 1, 1)] void ResetAndBuildSimulationArgsMain(uint3 dispatchID : SV_DispatchThreadID)
{
	ResetCounters(dispatchID.x);
	BuildSimulationArguments(dispatchID.x, SSPPFeatureCounterPad.x);
}

void BuildRenderArguments(uint renderClass)
{
	if (renderClass == 0u) {
		uint candidateCount = 0u;
		[unroll] for (uint simulationClass = 0u;
			simulationClass < SSPP_SIMULATION_CLASS_COUNT;
			++simulationClass)
		{
			candidateCount += min(
				Counters[SSPPOutputCounterBase + simulationClass],
				SSPPListSegmentCapacity);
		}
		[loop] for (uint listID = 0u;
			listID < min(SSPPRegisteredPersistentListCount, SSPP_MAX_PERSISTENT_LISTS);
			++listID)
		{
			uint parity = (SSPPPersistentDestinationParityMask >> listID) & 1u;
			uint counterBase = parity != 0u ?
			                       SSPPPersistentCounterBaseB :
			                       SSPPPersistentCounterBaseA;
			candidateCount += min(
				Counters[counterBase + listID], SSPPListSegmentCapacity);
		}

		uint visibleCount = 0u;
		[loop] for (uint classID = 0u;
			classID < min(SSPPRegisteredRenderClassCount, SSPPRenderClassCapacity);
			++classID)
		{
			visibleCount += min(
				Counters[SSPPRenderCounterBase + classID],
				SSPPListSegmentCapacity);
		}
		Counters[SSPPRenderDiagnosticsBase + SSPP_RENDER_DIAGNOSTIC_CANDIDATES] =
			candidateCount;
		Counters[SSPPFrameCulledCounter] =
			candidateCount - min(candidateCount, visibleCount);
	}
	if (renderClass >= SSPPRegisteredRenderClassCount)
		return;

	uint visibleCount = min(
		Counters[SSPPRenderCounterBase + renderClass],
		SSPPListSegmentCapacity);
	SSPPRenderClass descriptor = RenderClasses[renderClass];
	uint argumentBase = renderClass * 4u * 4u;
	IndirectArguments.Store(argumentBase, descriptor.VertexCountPerInstance * (descriptor.FlatDraw != 0u ? visibleCount : 1u));
	IndirectArguments.Store(argumentBase + 4u, (descriptor.FlatDraw != 0u ? 1u : visibleCount) * SSPPEyeCount);
	IndirectArguments.Store(argumentBase + 8u, descriptor.StartVertexLocation);
	IndirectArguments.Store(argumentBase + 12u, 0u);

	uint preparationBase = renderClass * 3u * 4u;
	uint preparationGroups = descriptor.PreparationThreads == 0u ? 0u :
	                                                               (visibleCount + descriptor.PreparationThreads - 1u) /
	                                                                   descriptor.PreparationThreads;
	PreparationArguments.Store(preparationBase, preparationGroups);
	PreparationArguments.Store(preparationBase + 4u, 1u);
	PreparationArguments.Store(preparationBase + 8u, 1u);
}

[numthreads(64, 1, 1)] void FinalizeFrameArgsMain(uint3 dispatchID : SV_DispatchThreadID) {
	BuildRenderArguments(dispatchID.x);
	if (dispatchID.x == 0u) {
		uint count = min(Counters[SSPPRouteCounterBase + SSPP_FREE_RETURN_ROUTE], SSPPListSegmentCapacity);
		FreeArguments.Store3(SSPP_FREE_RETURN_ROUTE * 12u, uint3((count + 63u) / 64u, 1, 1));
		RibbonArguments.Store4(0, uint4(6u * SSPP_RIBBON_SUBDIVISIONS,
									  min(Counters[RibbonQueueCount], SSPP_RIBBON_COUNT * 32u) * SSPPEyeCount, 0, 0));
		RibbonArguments.Store3(16, uint3(Counters[RibbonQueueCount + 1u] != 0u ? SSPP_RIBBON_COUNT : 0u, 1, 1));
	}
}
