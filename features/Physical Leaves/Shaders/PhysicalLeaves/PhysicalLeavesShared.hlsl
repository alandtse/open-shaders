#include "Common/FrameBuffer.hlsli"
#include "ScreenSpacePhysicalParticles/ColorCompat.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleCommon.hlsli"
#include "ScreenSpacePhysicalParticles/Core/ParticleStereo.hlsli"
#include "ScreenSpacePhysicalParticles/Core/RestingGeometry.hlsli"
#include "ScreenSpacePhysicalParticles/ProceduralQuad.hlsli"
#if defined(PSHADER)
#	include "Common/PBRMath.hlsli"
#	include "Common/ValueNoise.hlsli"
SamplerState LeafSampler : register(s0);
#	define LinearSampler LeafSampler
#	include "Common/ShadowSampling.hlsli"
#	define SCENE_SUNLIGHT_SAMPLER LeafSampler
#	include "Common/SceneSunlight.hlsli"
#	include "ScreenSpacePhysicalParticles/ParticleLighting.hlsli"
#	if defined(IBL)
#		include "IBL/IBL.hlsli"
#	endif
#	include "Common/SceneAmbient.hlsli"
#	if defined(DEFERRED_RESTING)
#		include "Common/GBuffer.hlsli"
#		include "Common/MotionBlur.hlsli"
#		include "Common/Random.hlsli"
#	endif
#endif

cbuffer RenderSettings : register(b0)
{
	uint DebugWhiteQuads;
	uint VisibleSegmentBase;
	uint ParticleCapacity;
	uint SceneGammaTarget;
	uint ProceduralLeafDetail;
	float FadeStartDistance;
	float FadeEndDistance;
	uint DrawStage;
};

struct VertexOutput
{
	float4 Position: SV_POSITION;
	float2 TexCoord: TEXCOORD0;
	float Opacity: TEXCOORD1;
	float3 WorldPosition: TEXCOORD2;
	nointerpolation float3 Normal: TEXCOORD3;
	nointerpolation float3 Tangent: TEXCOORD4;
	nointerpolation float SpawnAge: TEXCOORD5;
	nointerpolation float4 Variation: TEXCOORD7;
	float3 PreviousWorldPosition: TEXCOORD9;
#if defined(VR)
	float ClipDistance: SV_ClipDistance0;
	float CullDistance: SV_CullDistance0;
	nointerpolation uint EyeIndex: TEXCOORD6;
#endif
};

#if defined(VSHADER)
static const float LEAF_WIDTH_MIN = 0.7f;
static const float LEAF_WIDTH_MAX = 1.15f;
StructuredBuffer<float4> PositionAge : register(t0);
StructuredBuffer<float4> VelocityLifetime : register(t1);
StructuredBuffer<float4> Appearance : register(t2);
StructuredBuffer<uint4> Metadata : register(t3);
StructuredBuffer<float4> ContactData : register(t4);
StructuredBuffer<uint> VisibleParticleIDs : register(t5);
StructuredBuffer<SSPPParticleAuxState> AuxiliaryState : register(t6);

VertexOutput VSMain(uint vertexID : SV_VertexID, uint instanceID : SV_InstanceID)
{
	VertexOutput output = (VertexOutput)0;
	uint localIndex, eye;
	SSPPUnpackInstance(instanceID, localIndex, eye);
	uint visibleIndex = VisibleSegmentBase + localIndex;
	uint particleID = VisibleParticleIDs[visibleIndex];
	if (particleID >= ParticleCapacity)
		return output;

	float4 positionAge = PositionAge[particleID];
	float4 appearance = Appearance[particleID];
	bool resting = AuxiliaryState[particleID].LifecyclePhase == SSPP_LIFECYCLE_PERSISTENT;
	if (resting != (DrawStage == 0u))
		return output;
	float rotation = appearance.z * Math::TAU;
	float2 corner = GetProceduralQuadCorner(vertexID);
	output.Variation = float4(frac(appearance.z * 97.0f), frac(appearance.z * 211.0f), frac(appearance.z * 541.0f), frac(appearance.z * 1021.0f));
	float widthScale = lerp(LEAF_WIDTH_MIN, LEAF_WIDTH_MAX, output.Variation.x);
	output.TexCoord = corner * 0.5f + 0.5f;
	if (output.Variation.y > 0.5f)
		output.TexCoord.x = 1.0f - output.TexCoord.x;
	float sineValue;
	float cosineValue;
	sincos(rotation, sineValue, cosineValue);

	float3 quadRight;
	float3 quadUp;
	float3 supportNormal = 0.0f;
	float supportLiftScale = 0.0f;
	if (resting) {
		supportNormal = normalize(
			all(isfinite(ContactData[particleID].xyz)) &&
					dot(ContactData[particleID].xyz, ContactData[particleID].xyz) > EPSILON_LENGTH_SQ_DEGENERATE ?
				ContactData[particleID].xyz :
				float3(0.0f, 0.0f, 1.0f));
		float3 referenceAxis = abs(supportNormal.z) < 0.999f ?
		                           float3(0.0f, 0.0f, 1.0f) :
		                           float3(0.0f, 1.0f, 0.0f);
		float3 surfaceRight = normalize(cross(referenceAxis, supportNormal));
		float3 surfaceUp = cross(supportNormal, surfaceRight);
		quadRight = surfaceRight * cosineValue + surfaceUp * sineValue;
		float3 planarUp = -surfaceRight * sineValue + surfaceUp * cosineValue;
		float tiltSine, tiltCosine;
		sincos(ContactData[particleID].w == 1.0f ? 0 : SSPPRestingTilt(appearance.z), tiltSine, tiltCosine);
		quadUp = planarUp * tiltCosine + supportNormal * tiltSine;
		supportLiftScale = abs(tiltSine);
	} else {
		float3 normal = ContactData[particleID].xyz;
		normal = dot(normal, normal) > EPSILON_LENGTH_SQ_DEGENERATE ? normalize(normal) :
		                                                              normalize(float3(sineValue * 0.2f, cosineValue * 0.2f, 1));
		float3 seedRight = float3(cosineValue, sineValue, 0);
		float3 projected = seedRight - normal * dot(seedRight, normal);
		if (dot(projected, projected) < EPSILON_DIVISION_COARSE) {
			seedRight = float3(-sineValue, cosineValue, 0);
			projected = seedRight - normal * dot(seedRight, normal);
		}
		quadRight = normalize(projected);
		quadUp = cross(normal, quadRight);
	}
	float radius = max(appearance.x, 0.0f);
	float3 cameraRelative = positionAge.xyz - FrameBuffer::CameraPosAdjust[eye].xyz;
	float3 vertexPosition = cameraRelative +
	                        supportNormal * supportLiftScale * radius +
	                        quadRight * corner.x * widthScale * radius +
	                        quadUp * corner.y * radius;
	output.Position = mul(
		FrameBuffer::CameraViewProj[eye],
		float4(vertexPosition, 1.0f));
	output.WorldPosition = vertexPosition;
	output.PreviousWorldPosition = vertexPosition + FrameBuffer::CameraPosAdjust[eye].xyz -
	                               FrameBuffer::CameraPreviousPosAdjust[eye].xyz;
	output.Normal = normalize(cross(quadRight, quadUp));
	output.Tangent = quadRight;
	float lifetime = VelocityLifetime[particleID].w;
	output.Opacity = saturate(appearance.y) * saturate((lifetime - positionAge.w) / min(2.0f, lifetime * 0.2f));
	output.SpawnAge = positionAge.w - appearance.w;
	Stereo::VR_OUTPUT stereo = SSPPStereoVSOutput(output.Position, eye);
	output.Position = stereo.VRPosition;
#	if defined(VR)
	output.EyeIndex = eye;
	output.ClipDistance = stereo.ClipDistance;
	output.CullDistance = stereo.CullDistance;
#	endif
	return output;
}
#endif

#if defined(PSHADER)
Texture2D<float4> LeafAtlas : register(t2);
Texture2D<float4> LeafNormal : register(t3);
Texture2D<float4> LeafRoughness : register(t4);
static const float LEAF_ROUGHNESS_DEFAULT = 0.65f;
static const float3 LEAF_TINT_WARM = float3(1.05f, 0.62f, 0.3f);
static const float3 LEAF_TINT_COOL = float3(1.0f, 0.82f, 0.42f);
static const float2 LEAF_ATLAS_TEXEL_INSET = 0.5f / 1024.0f;
static const uint LEAF_ATLAS_CELLS = 8u;
static const float LEAF_ATLAS_CELL_SIZE = 1.0f / 8.0f;
static const float2 LEAF_DAMAGE_CENTRE = float2(0.5f, 0.5f);
static const float LEAF_DAMAGE_UNDAMAGED_SHARE = 0.67f;
static const float LEAF_DAMAGE_BITE_SHARE = 0.25f;
static const uint LEAF_DAMAGE_BITES_MAX = 3u;
static const float LEAF_DAMAGE_BITE_DISTANCE_MIN = 0.26f;
static const float LEAF_DAMAGE_BITE_DISTANCE_MAX = 0.4f;
static const float LEAF_DAMAGE_BITE_RADIUS_MIN = 0.06f;
static const float LEAF_DAMAGE_BITE_RADIUS_MAX = 0.14f;
static const float LEAF_DAMAGE_TORN_OFFSET_MIN = 0.35f;
static const float LEAF_DAMAGE_TORN_OFFSET_MAX = 0.6f;
static const float LEAF_PROC_CUP = 0.25f;
static const float LEAF_PROC_CRINKLE = 0.18f;
static const float LEAF_PROC_CRINKLE_FREQ = 14.0f;
static const float LEAF_PROC_ROUGH_VAR = 0.2f;
static const float LEAF_PROC_MOTTLE = 0.2f;
static const float LEAF_PROC_MOTTLE_FREQ = 3.0f;
static const float LEAF_OPACITY_CLIP = 0.0001f;

float LeafDetailNoise(float2 position, float layer)
{
	return ValueNoise::Evaluate3(float3(position, layer)).x;
}

float LeafDetailFbm(float2 position, float layer)
{
	return LeafDetailNoise(position, layer) * 0.65f +
	       LeafDetailNoise(position * 2.03f + float2(11.7f, 5.3f), layer + 3.7f) * 0.35f;
}

float2 LeafDetailGradient(float2 position, float layer)
{
	const float offset = 0.0625f;
	float2 delta = float2(offset, 0.0f);
	return float2(
			   LeafDetailFbm(position + delta, layer) - LeafDetailFbm(position - delta, layer),
			   LeafDetailFbm(position + delta.yx, layer) - LeafDetailFbm(position - delta.yx, layer)) /
	       (2.0f * offset);
}

float LeafDamageMask(float2 uv, float3 variation)
{
	uint damageSeed = Random::lowbias32(asuint(variation.x) ^
										Random::lowbias32(asuint(variation.y) ^ Random::lowbias32(asuint(variation.z))));
	float kind = SSPPRandom01(damageSeed, 0u, 0u, 0u);
	if (kind < LEAF_DAMAGE_UNDAMAGED_SHARE)
		return 1.0f;
	if (kind < LEAF_DAMAGE_UNDAMAGED_SHARE + LEAF_DAMAGE_BITE_SHARE) {
		uint biteCount = 1u + (uint)(SSPPRandom01(damageSeed, 0u, 0u, 1u) * LEAF_DAMAGE_BITES_MAX);
		for (uint bite = 0u; bite < biteCount; ++bite) {
			uint stream = 2u + bite * 3u;
			float angle = SSPPRandom01(damageSeed, 0u, 0u, stream) * Math::TAU;
			float centreDistance = lerp(LEAF_DAMAGE_BITE_DISTANCE_MIN, LEAF_DAMAGE_BITE_DISTANCE_MAX,
				SSPPRandom01(damageSeed, 0u, 0u, stream + 1u));
			float radius = lerp(LEAF_DAMAGE_BITE_RADIUS_MIN, LEAF_DAMAGE_BITE_RADIUS_MAX,
				SSPPRandom01(damageSeed, 0u, 0u, stream + 2u));
			float2 fromBite = uv - LEAF_DAMAGE_CENTRE - float2(cos(angle), sin(angle)) * centreDistance;
			if (dot(fromBite, fromBite) < radius * radius)
				return 0.0f;
		}
		return 1.0f;
	}
	float angle = SSPPRandom01(damageSeed, 0u, 0u, 13u) * Math::TAU;
	float offset = lerp(LEAF_DAMAGE_TORN_OFFSET_MIN, LEAF_DAMAGE_TORN_OFFSET_MAX,
		SSPPRandom01(damageSeed, 0u, 0u, 14u));
	return dot(uv - LEAF_DAMAGE_CENTRE, float2(cos(angle), sin(angle))) > offset ? 0.0f : 1.0f;
}

#	if defined(DEFERRED_RESTING)
struct PixelOutput
{
	float4 Diffuse: SV_Target0;
	float4 MotionVectors: SV_Target1;
	float4 NormalGlossiness: SV_Target2;
	float4 Albedo: SV_Target3;
	float4 Specular: SV_Target4;
	float4 Reflectance: SV_Target5;
	float4 Masks: SV_Target6;
	float4 Masks2: SV_Target7;
};

PixelOutput BuildDeferredLeafOutput(
	float3 worldPosition,
	float3 previousWorldPosition,
	float3 normal,
	float roughness,
	float3 diffuseColor,
	float3 albedo,
	float3 specularColor,
	float3 ambientPart,
	uint eye)
{
	float3 viewNormal = normalize(FrameBuffer::WorldToView(normal, false, eye));
	PixelOutput output;
	output.Diffuse = float4(SSPPColor::ToSceneTarget(diffuseColor, SceneGammaTarget), 1.0f);
	output.MotionVectors = float4(MotionBlur::GetSSMotionVector(
									  float4(worldPosition, 1.0f),
									  float4(previousWorldPosition, 1.0f), eye),
		0.0f, 1.0f);
	output.NormalGlossiness = float4(
		GBuffer::EncodeNormal(viewNormal), saturate(1.0f - roughness), 1.0f);
	output.Albedo = float4(albedo, 1.0f);
	output.Specular = float4(specularColor, 1.0f);
	output.Reflectance = float4(0.04f, 0.04f, 0.04f, 1.0f);
	output.Masks = float4(0.0f, 0.0f, Color::RGBToYCoCg(ambientPart).x, 1.0f);
	output.Masks2 = float4(0.0f, 0.0f, 0.0f, 1.0f);
	return output;
}

PixelOutput PSMain(VertexOutput input)
#	else
float4 PSMain(VertexOutput input) :
	SV_TARGET
#	endif
{
	uint eye = 0u;
#	if defined(VR)
	eye = input.EyeIndex;
#	endif
	float opacity = input.Opacity * smoothstep(0.0f, 0.5f, input.SpawnAge);
	opacity *= 1.0f - smoothstep(FadeStartDistance, FadeEndDistance, length(input.WorldPosition));
	clip(opacity - LEAF_OPACITY_CLIP);
	if (DebugWhiteQuads != 0u) {
#	if defined(DEFERRED_RESTING)
		float debugNoise = Random::InterleavedGradientNoise(input.Position.xy, SharedData::FrameCount);
		if (debugNoise >= opacity)
			discard;
		float3 white = float3(1.0f, 1.0f, 1.0f);
		return BuildDeferredLeafOutput(
			input.WorldPosition,
			input.PreviousWorldPosition,
			normalize(input.Normal),
			LEAF_ROUGHNESS_DEFAULT,
			white,
			white,
			float3(0.0f, 0.0f, 0.0f),
			white,
			eye);
#	else
		return float4(1.0f, 1.0f, 1.0f, opacity);
#	endif
	}

	float3 leafAlbedo;
	float leafAlpha;
	float3 leafNormalTangent = float3(0.0f, 0.0f, 1.0f);
	float leafRoughness = LEAF_ROUGHNESS_DEFAULT;
	float cell = min(floor(input.Variation.w * (float)LEAF_ATLAS_CELLS), (float)LEAF_ATLAS_CELLS - 1.0f);
	float2 cellCorner = float2(cell * LEAF_ATLAS_CELL_SIZE, 0.0f);
	float2 frameMinimum = cellCorner + LEAF_ATLAS_TEXEL_INSET;
	float2 frameMaximum = cellCorner + LEAF_ATLAS_CELL_SIZE - LEAF_ATLAS_TEXEL_INSET;
	float2 atlasUV = lerp(
		frameMinimum,
		frameMaximum,
		saturate(input.TexCoord));
	float2 gradientX = ddx(input.TexCoord) * 128.0f;
	float2 gradientY = ddy(input.TexCoord) * 128.0f;
	float mip = clamp(0.5f * log2(max(max(dot(gradientX, gradientX), dot(gradientY, gradientY)), EPSILON_DIVISION_FINE)), 0.0f, 5.0f);
	float2 inset = exp2(ceil(mip)) * LEAF_ATLAS_TEXEL_INSET;
	atlasUV = clamp(atlasUV, cellCorner + inset, cellCorner + LEAF_ATLAS_CELL_SIZE - inset);
	float4 leaf = LeafAtlas.SampleLevel(LeafSampler, atlasUV, mip);
	clip(leaf.a - 0.05f);
	clip(LeafDamageMask(input.TexCoord, input.Variation.xyz) - 0.5f);
	leafAlpha = leaf.a * opacity;
	float3 leafTint = lerp(LEAF_TINT_WARM, LEAF_TINT_COOL, input.Variation.z);
	leafAlbedo = Color::Albedo(Color::DiffuseToWorking(saturate(leaf.rgb * leafTint)));
	float2 tangentNormalXY = LeafNormal.SampleLevel(LeafSampler, atlasUV, mip).xy * 2.0f - 1.0f;
	leafNormalTangent = float3(tangentNormalXY,
		sqrt(saturate(1.0f - dot(tangentNormalXY, tangentNormalXY))));
	leafRoughness = saturate(LeafRoughness.SampleLevel(LeafSampler, atlasUV, mip).r);
	if (ProceduralLeafDetail != 0u) {
		float layer = input.Variation.x * 128.0f;
		float2 crinkleUV = input.TexCoord * LEAF_PROC_CRINKLE_FREQ + input.Variation.yz * 37.0f;
		float crinkle = LeafDetailFbm(crinkleUV, layer);
		float2 cup = (input.TexCoord - 0.5f) * 2.0f;
		leafNormalTangent.xy += cup * LEAF_PROC_CUP + LeafDetailGradient(crinkleUV, layer) * LEAF_PROC_CRINKLE;
		leafRoughness = saturate(leafRoughness + (crinkle - 0.5f) * LEAF_PROC_ROUGH_VAR);
		float mottle = LeafDetailNoise(input.TexCoord * LEAF_PROC_MOTTLE_FREQ + input.Variation.zw * 21.0f, layer + 9.1f);
		leafAlbedo *= 1.0f + (mottle - 0.5f) * LEAF_PROC_MOTTLE;
	}
	if (input.Variation.y > 0.5f)
		leafNormalTangent.x = -leafNormalTangent.x;
	float3 view = normalize(-input.WorldPosition);
#	if defined(DEFERRED_RESTING)
	float coverageNoise = Random::InterleavedGradientNoise(
		input.Position.xy, SharedData::FrameCount);
	if (coverageNoise >= leafAlpha)
		discard;
#	endif
	float3 normal = normalize(input.Normal);
	float3 bitangent = cross(normal, input.Tangent);
	leafNormalTangent.y += (input.TexCoord.x - 0.5f) * 0.25f;
	leafNormalTangent = normalize(leafNormalTangent);
	normal = normalize(input.Tangent * leafNormalTangent.x + bitangent * leafNormalTangent.y +
					   normal * leafNormalTangent.z);
	if (dot(normal, view) < 0)
		normal = -normal;
	float3 light = SharedData::DirLightDirection.xyz;
	float ndotl = saturate(dot(normal, light));
#	if defined(IBL) || defined(SKYLIGHTING)
	float skylightVisibility = SSPPParticleLighting::SkylightVisibility(input.WorldPosition, normal);
#	endif
	float3 ambient = Color::Ambient(max(0.0f, 0.75f * SharedData::GetAmbient(normal) + 0.25f * SharedData::GetAmbient(-normal)));
#	if defined(IBL)
	if (SharedData::iblSettings.EnableIBL)
		ambient = 0.75f * SceneAmbient::ApplyIBL(ambient, normal, skylightVisibility, input.WorldPosition, true, false) +
		          0.25f * SceneAmbient::ApplyIBL(ambient, -normal, skylightVisibility, input.WorldPosition, true, false);
#	endif
	float shadow = SSPPParticleLighting::DirectionalShadow(input.WorldPosition, eye);
	float3 direct = SceneSunlight::GetDirectionalLighting(input.WorldPosition, eye) * shadow;
	float transmission = 0.22f * saturate(dot(-normal, light));
	float3 halfVector = normalize(light + view + EPSILON_DIVISION);
	float3 fresnel;
	float3 specular = PBR::SpecularMicrofacet(leafRoughness, float3(0.04f, 0.04f, 0.04f),
						  max(ndotl, EPSILON_DIVISION_COARSE), max(saturate(dot(normal, view)), EPSILON_DIVISION_COARSE), saturate(dot(normal, halfVector)),
						  saturate(dot(view, halfVector)), fresnel) *
	                  ndotl;
	float3 ambientPart = leafAlbedo * ambient;
	float3 color = ambientPart + leafAlbedo * direct * (ndotl + transmission) * SSPPColor::BRDFScale;
#	if defined(SKYLIGHTING)
	if (SceneAmbient::SkylightingAppliesToAmbient()) {
		Skylighting::ApplySkylighting(color, ambientPart, leafAlbedo, skylightVisibility);
	}
#	endif
	float3 specularColor = specular * direct * Color::PBRLightingCompensation * Color::PBRLightingScale;
#	if defined(DEFERRED_RESTING)
	return BuildDeferredLeafOutput(
		input.WorldPosition,
		input.PreviousWorldPosition,
		normal,
		leafRoughness,
		color,
		leafAlbedo,
		specularColor,
		ambientPart,
		eye);
#	else
	color += specularColor;
	return float4(SSPPColor::ToSceneTarget(color, SceneGammaTarget), leafAlpha);
#	endif
}
#endif
