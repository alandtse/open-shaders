#define GRASS_WIND_SPRING_COMPUTE
#include "Common/GrassWind.hlsli"
#include "Common/GrassWindSpring.hlsli"
#include "Common/Math.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/TransientWindCulling.hlsli"
#include "Common/WindConstants.hlsli"
#include "Common/WindField.hlsli"

RWTexture2D<float4> Response : register(u0);
RWTexture2D<float4> Velocity : register(u1);

groupshared uint RelevantSourceCount;
groupshared uint RelevantSourceIndices[WindField::TransientImpulseCapacity];

static const float AmbientFlutterScale = 0.4f;
static const float TransientFlutterSpeedScale = 0.35f;
static const float TransientFlutterMaximum = 1.0f;
static const float StormFlutterSmoothingSeconds = 0.25f;

float3 SampleRelevantTransientVelocity(float3 worldPosition, uint sourceCount)
{
	float3 velocity = 0.0f.xxx;
	[loop] for (uint relevantIndex = 0u; relevantIndex < sourceCount; ++relevantIndex)
	{
		uint sourceIndex = RelevantSourceIndices[relevantIndex];
		WindField::TransientImpulseSample sourceSample = WindField::SampleTransientImpulse(
			worldPosition, SharedData::WindFieldTransientImpulses[sourceIndex]);
		velocity += sourceSample.velocity;
	}
	return velocity;
}

float CalculateAmbientFlutterWave(float2 worldPosition, WindField::Field windField, float frequency)
{
	float phase = (dot(worldPosition, windField.direction.xy) * GrassWindSpring::FlutterWaveScale -
					  windField.travelDistance) *
	              GrassWindSpring::FlutterWorldPhaseScale * frequency;
	float wave = GrassWind::CalculateFlutterWave(phase);
	[branch] if (GrassWindSpring::StormWave > 0.001f)
	{
		float stormWave = GrassWind::CalculateStormFlutterWave(phase + GrassWindSpring::StormPhase, GrassWindSpring::StormVariation);
		wave = lerp(wave, stormWave, GrassWindSpring::StormWave);
	}
	return wave;
}

[numthreads(8, 8, 1)] void main(
	uint3 dispatchThreadId : SV_DispatchThreadID,
	uint3 groupId : SV_GroupID,
	uint3 groupThreadId : SV_GroupThreadID) {
	GrassWindSpring::FieldData field = GrassWindSpring::Fields[GrassWindSpring::ActiveField];
	uint2 fieldDimensions = uint2(field.TextureSize, field.TextureSize);
	float cellSize = field.FieldSize / field.TextureSize;
	bool processTransients = (GrassWindSpring::TransientFieldMask &
								 (1u << GrassWindSpring::ActiveField)) != 0u;
	uint activeSourceCount = processTransients ?
	                             min(SharedData::WindFieldActiveCounts.x, WindField::TransientImpulseCapacity) :
	                             0u;
	uint relevantSourceCount = 0u;
	if (activeSourceCount > 0u) {
		if (groupThreadId.x == 0u && groupThreadId.y == 0u)
			RelevantSourceCount = 0u;
		GroupMemoryBarrierWithGroupSync();

		uint groupThreadIndex = groupThreadId.y * 8u + groupThreadId.x;
		float2 tileCenter = field.FieldMinimum +
		                    (float2(groupId.xy * 8u) + 4.0f) * cellSize;
		float tileRadius = cellSize * TransientWindCulling::kEightCellTileRadiusFactor;
		for (uint sourceIndex = groupThreadIndex; sourceIndex < activeSourceCount; sourceIndex += 64u) {
			WindField::TransientWindSource source = SharedData::WindFieldTransientImpulses[sourceIndex];
			if (TransientWindCulling::SourceMayAffectTile(source, tileCenter, tileRadius)) {
				uint relevantIndex;
				InterlockedAdd(RelevantSourceCount, 1u, relevantIndex);
				RelevantSourceIndices[relevantIndex] = sourceIndex;
			}
		}
		GroupMemoryBarrierWithGroupSync();
		relevantSourceCount = RelevantSourceCount;
	}

	if (any(dispatchThreadId.xy >= fieldDimensions))
		return;
	float2 worldPosition = field.FieldMinimum +
	                       (float2(dispatchThreadId.xy) + 0.5f) * cellSize;
	float3 samplePosition = float3(worldPosition, field.FieldHeight);
	WindField::Components components = WindField::SampleCurrentComponents(samplePosition);
	float3 ambientVelocity = components.baseAmbientVelocity + components.gustVelocity;
	float horizontalSpeed = length(ambientVelocity.xy);
	if (horizontalSpeed > EPSILON_WIND_RESPONSE) {
		float2 ambientDirection = ambientVelocity.xy / horizontalSpeed;
		float2 crosswindDirection = float2(-ambientDirection.y, ambientDirection.x);
		float directionalTurbulence = components.ambientTurbulence *
		                              max(SharedData::WindFieldTuning.turbulenceStrength, 0.0f);
		ambientVelocity.xy = normalize(
								 ambientDirection + crosswindDirection * directionalTurbulence) *
		                     horizontalSpeed;
	}
	float3 transientVelocity = SampleRelevantTransientVelocity(samplePosition, relevantSourceCount);
	float3 target = GrassWindSpring::CalculateTarget(
		ambientVelocity, transientVelocity, field);

	float3 response = target;
	float3 velocity = 0.0f.xxx;
	float2 previousCoordinate =
		(worldPosition - field.PreviousFieldMinimum) / cellSize;
	int2 previousCell = int2(floor(previousCoordinate));
	bool historyValid = field.Initialize == 0u &&
	                    all(previousCell >= 0) && all(previousCell < int2(field.TextureSize, field.TextureSize));
	float transientFlutter = 0.0f;
	if (historyValid) {
		float4 previousVelocity = GrassWindSpring::PreviousVelocity.Load(int3(previousCell, 0));
		transientFlutter = previousVelocity.w * exp2(-field.FrameTime / max(GrassWindSpring::TransientFlutterHalfLife, EPSILON_WIND_RESPONSE));
		if (field.SpringFrequency > EPSILON_WIND_RESPONSE) {
			response = GrassWindSpring::PreviousResponse.Load(int3(previousCell, 0)).xyz;
			velocity = previousVelocity.xyz;
			float3 nextResponse;
			float3 nextVelocity;
			DampedSpring::Advance(response, velocity, target, field.FrameTime,
				field.SpringFrequency, field.SpringDamping,
				nextResponse, nextVelocity);
			response = nextResponse;
			velocity = nextVelocity;
		}
	}
	float bendMagnitude = length(response.xy);
	if (bendMagnitude > field.MaximumTiltRadians && bendMagnitude > EPSILON_WIND_RESPONSE) {
		float2 bendDirection = response.xy / bendMagnitude;
		response.xy = bendDirection * field.MaximumTiltRadians;
		velocity.xy -= bendDirection * max(dot(velocity.xy, bendDirection), 0.0f);
	}
	if (response.z <= 0.0f) {
		response.z = 0.0f;
		velocity.z = max(velocity.z, 0.0f);
	} else if (response.z >= 1.0f) {
		response.z = 1.0f;
		velocity.z = min(velocity.z, 0.0f);
	}

	float transientSpeed = length(transientVelocity.xy);
	float transientDrive = TransientFlutterMaximum *
	                       transientSpeed / (transientSpeed + TransientFlutterSpeedScale);
	transientFlutter = max(transientFlutter, transientDrive);
	float flutterEnvelope = max(
		1.0f + (components.ambientGust * 2.0f - 1.0f) *
				   max(SharedData::WindFieldTuning.gustAmplitude, 0.0f) *
				   max(GrassWindSpring::FlutterGustInfluence, 0.0f),
		0.0f);
	float flutterFrequency = max(GrassWindSpring::FlutterFrequency, 0.0f);
	float flutter = 0.0f;
	if (flutterFrequency > 0.0f) {
		float currentWave = CalculateAmbientFlutterWave(
			worldPosition, SharedData::WindFieldCurrent, flutterFrequency);
		float transitionWave = CalculateAmbientFlutterWave(
			worldPosition, SharedData::WindFieldTransition, flutterFrequency);
		flutter = lerp(transitionWave, currentWave, saturate(SharedData::WindFieldTransitionData.x)) *
		          flutterEnvelope * GrassWindSpring::AmbientRippleScale * AmbientFlutterScale;
	}
	flutter *= GrassWindSpring::EvaluateFlutterAmplitudeMultiplier(
		horizontalSpeed * max(field.Sensitivity, 0.0f));
	if (transientFlutter > EPSILON_WIND_RESPONSE && GrassWindSpring::TransientFlutterStrength > 0.0f) {
		float transientPhase = SharedData::Timer * (Math::TAU * max(GrassWindSpring::TransientFlutterFrequency, 0.0f)) +
		                       dot(worldPosition, float2(0.031f, 0.047f));
		flutter += sin(transientPhase) * transientFlutter * GrassWindSpring::TransientFlutterStrength;
	}

	[branch] if (historyValid && GrassWindSpring::StormWave > 0.001f)
	{
		float previousFlutter = GrassWindSpring::PreviousResponse.Load(int3(previousCell, 0)).w;
		flutter = lerp(previousFlutter, flutter,
			1.0f - exp(-field.FrameTime / (StormFlutterSmoothingSeconds * GrassWindSpring::StormWave)));
	}

	Response[dispatchThreadId.xy] = float4(response, flutter);
	Velocity[dispatchThreadId.xy] = float4(velocity, transientFlutter);
}
