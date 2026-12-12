#ifndef SSPP_FORCE_FIELD_SOLVER
#define SSPP_FORCE_FIELD_SOLVER

cbuffer SolverConstants : register(b0)
{
	float4 PreviousOrigins[4];
	float4 CurrentOrigins[4];
	uint ActiveCascade;
	uint SourceCount;
	float DeltaTime;
	float ImpulseScale;
	float Damping;
	float Diffusion;
	float MaximumSpeed;
	uint PreviousValid;
	float4 AmbientVelocity;
	float4 AmbientGusts;
};

#endif
