#ifndef SCREEN_SPACE_PHYSICAL_PARTICLES_ROUTING_INCLUDED
#define SCREEN_SPACE_PHYSICAL_PARTICLES_ROUTING_INCLUDED

#include "ScreenSpacePhysicalParticles/Core/ParticleCommon.hlsli"

StructuredBuffer<SSPPRouteDescriptor> SSPPRouteDescriptors : register(t7);
RWStructuredBuffer<SSPPParticleReference> SSPPRouteArena : register(u5);
RWStructuredBuffer<SSPPParticleExitEvent> SSPPEventArena : register(u6);
RWStructuredBuffer<uint> Counters : register(u7);

#if defined(SSPP_RIBBON_SIMULATION)
static bool RibbonSurvived = false;
#endif

bool SSPPAppendRouteDirect(uint routeID, SSPPParticleReference reference)
{
	bool success = false;
	if (routeID >= SSPP_ROUTE_COUNT) {
		InterlockedAdd(
			Counters[SSPPLifecycleDiagnosticsBase +
					 SSPP_LIFECYCLE_DIAGNOSTIC_INVALID_DESTINATIONS],
			1u);
	} else {
		success = SSPPTryAppendRoute(
			SSPPRouteArena, Counters, SSPPRouteDescriptors[routeID], reference);
	}
	return success;
}

bool SSPPAppendRoute(uint routeID, SSPPParticleReference reference)
{
#if defined(SSPP_RIBBON_SIMULATION)
	RibbonSurvived = routeID >= SSPP_DYNAMIC_ROUTE_BASE &&
	                 routeID < SSPP_DYNAMIC_ROUTE_BASE + SSPP_SIMULATION_CLASS_COUNT;
	return true;
#else
	if (SSPPAppendRouteDirect(routeID, reference))
		return true;

	// SM5 boolean operands do not short-circuit atomic appends.
	if (routeID != SSPP_FREE_RETURN_ROUTE && routeID != SSPP_QUARANTINE_ROUTE) {
		if (SSPPAppendRouteDirect(SSPP_FREE_RETURN_ROUTE, reference))
			return false;
	}
	if (routeID != SSPP_QUARANTINE_ROUTE) {
		if (SSPPAppendRouteDirect(SSPP_QUARANTINE_ROUTE, reference))
			return false;
	}
	InterlockedAdd(
		Counters[SSPPLifecycleDiagnosticsBase +
				 SSPP_LIFECYCLE_DIAGNOSTIC_QUARANTINED],
		1u);
	return false;
#endif
}

bool SSPPRouteDynamic(SSPPParticleReference reference, uint simulationClass)
{
	if (simulationClass >= SSPP_SIMULATION_CLASS_COUNT) {
		InterlockedAdd(
			Counters[SSPPLifecycleDiagnosticsBase +
					 SSPP_LIFECYCLE_DIAGNOSTIC_INVALID_DESTINATIONS],
			1u);
		SSPPAppendRoute(SSPP_FREE_RETURN_ROUTE, reference);
		return false;
	}
	return SSPPAppendRoute(SSPP_DYNAMIC_ROUTE_BASE + simulationClass, reference);
}

bool SSPPRoutePersistent(SSPPParticleReference reference, uint persistentListID)
{
	if (persistentListID >= SSPPRegisteredPersistentListCount) {
		InterlockedAdd(
			Counters[SSPPLifecycleDiagnosticsBase +
					 SSPP_LIFECYCLE_DIAGNOSTIC_INVALID_DESTINATIONS],
			1u);
		SSPPAppendRoute(SSPP_FREE_RETURN_ROUTE, reference);
		return false;
	}
	return SSPPAppendRoute(SSPP_PERSISTENT_ROUTE_BASE + persistentListID, reference);
}

bool SSPPRouteFree(SSPPParticleReference reference)
{
	return SSPPAppendRoute(SSPP_FREE_RETURN_ROUTE, reference);
}

bool SSPPAppendExitEvent(SSPPParticleExitEvent eventRecord)
{
	bool stored = false;
	if (eventRecord.EventRoute >= SSPP_MAX_EVENT_ROUTES) {
		InterlockedAdd(
			Counters[SSPPDiagnosticsBase + SSPP_DIAGNOSTIC_EVENT_OVERFLOWS],
			1u);
	} else {
		uint eventIndex = 0u;
		InterlockedAdd(Counters[SSPPEventCountCounter], 1u, eventIndex);
		if (eventIndex >= SSPPEventCapacity) {
			InterlockedAdd(
				Counters[SSPPDiagnosticsBase + SSPP_DIAGNOSTIC_EVENT_OVERFLOWS],
				1u);
		} else {
			SSPPEventArena[eventIndex] = eventRecord;
			InterlockedAdd(
				Counters[SSPPEventsProducedCounterBase + eventRecord.EventRoute], 1u);
			stored = true;
		}
	}
	return stored;
}

#endif
