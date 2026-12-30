#ifndef RTI_PHYSICAL_SURFACE
#define RTI_PHYSICAL_SURFACE
#include "Common/BRDF.hlsli"
#include "Common/Shading.hlsli"

static const float kMinimumRoughness = 0.04f;
static const float kNeutralF0 = 0.04f;
static const float kNeutralBase = 0.18f;
static const float kMinimumViewCosine = 0.05f;
static const float kMaxHitRadiance = 32.0f;

struct SurfaceFrame
{
	float3 n, t, b, v, world;
	float2 uv;
	float span, distanceToEye, footprint;
	bool moving, mapped, primary;
};

struct PhysicalSurface
{
	float3 base, normal, emission;
	float3 reliefTint;
	float2 climate;
	bool shifted, layered;
	float4 rmaos;
	float3 coatNormal, coatColor, fuzz, transmission;
	float coat, coatRoughness, coatF0, fuzzRoughness;
	float front, back, backRoughness, thickness;
	float height, glint, glintRoughness;
	float4 horizon;
	uint flags, map;
};

float3 SafeDirection(float3 value, float3 fallback)
{
	const float length2 = dot(value, value);
	return length2 > EPSILON_LENGTH_SQ_DEGENERATE && isfinite(length2) ? value * rsqrt(length2) : fallback;
}

float3 TangentNormal(SurfaceFrame f, float3 sampleValue)
{
	const float2 xy = sampleValue.xy * 2 - 1;
	const float z = sqrt(saturate(1 - dot(xy, xy)));
	return SafeDirection(xy.x * f.t + xy.y * f.b + z * f.n, f.n);
}

float4 MapAt(SurfaceFrame f, uint textureIndex, uint address, float2 uv, float4 fallback)
{
	return MaterialMap(textureIndex, f.moving, f.mapped, uv, f.footprint, fallback, address);
}

float HeightAt(SurfaceFrame f, HitPhysical data, float2 uv)
{
	return MapAt(f, data.heightTexture, data.params.flags, uv, 0.5f).r;
}

float2 DisplaceSurface(SurfaceFrame f, HitPhysical data, bool landscape, inout PhysicalSurface surface)
{
	const float2 parameters = UnpackUV(data.params.heightOffset);
	const float2 fadePixels = float2(0.5f, 4.0f);
	const float kMaxOffset = 0.08f;
	const float kHeightScale = 0.04f;
	const float kGrazingFloor = 0.20f;
	const float2 steps = float2(4, 12);
	const float kHorizonRadius = 0.25f;
	const float nv = saturate(dot(f.n, f.v));
	const float scale = clamp(parameters.x * kHeightScale, 0, kMaxOffset);
	const float fade = smoothstep(fadePixels.x, fadePixels.y, scale / max(f.span, EPSILON_DIVISION));
	const float2 direction = float2(dot(f.t, f.v), dot(f.b, f.v)) / max(nv, kGrazingFloor);
	float2 uv = f.uv;
	if (data.params.flags & kPhysicalInterlayer)
		uv -= direction * clamp(parameters.y, -kMaxOffset, kMaxOffset) * fade;
	if (!f.mapped || data.heightTexture == kHitNoResource || !(scale > 0))
		return uv;
	surface.height = HeightAt(f, data, uv);
	if (!(fade > 0) || !any(f.t))
		return uv;
	const float amount = scale * fade;
	const uint count = f.primary && !landscape ? uint(lerp(steps.y, steps.x, nv)) : 1u;
	const float2 stepUV = direction * (amount / count);
	float2 sampleUV = uv + direction * (0.5f * amount);
	float gap = 1 - HeightAt(f, data, sampleUV);
	[loop] for (uint i = 0; i < count && gap > 0; ++i) {
		const float prior = gap;
		sampleUV -= stepUV;
		gap = 1 - (i + 1.0f) / count - HeightAt(f, data, sampleUV);
		if (gap <= 0)
			sampleUV += stepUV * saturate(-gap / max(prior - gap, EPSILON_DIVISION));
	}
	surface.height = HeightAt(f, data, sampleUV);
	[branch] if (f.primary && !landscape) {
		const float2 offset = float2(amount * kHorizonRadius, 0);
		const float4 heights = float4(HeightAt(f, data, sampleUV + offset.xy), HeightAt(f, data, sampleUV - offset.xy),
			HeightAt(f, data, sampleUV + offset.yx), HeightAt(f, data, sampleUV - offset.yx));
		surface.horizon = max(0, heights - surface.height) * (fade / kHorizonRadius);
	}
	return sampleUV;
}

float SurfaceGlint(float2 uv, float span, float2 scaleDensity, float randomization)
{
	const float kMaximumDensity = 40;
	const float kMaxGain = 3;
	const float frequency = max(1.0f, scaleDensity.x) * exp2(0.5f * clamp(kMaximumDensity - scaleDensity.y, 0, kMaximumDensity));
	const float2 cell = floor(uv * frequency);
	const float noise = Random::murmur3(asuint(int3(int2(cell), 0))) * (1.0f / 4294967296.0f);
	const float variation = exp2(-max(randomization, 0));
	return saturate(1 - span * frequency) * min(kMaxGain, step(1 - variation, noise) / max(variation, EPSILON_DIVISION));
}

float3 BaseSample(SurfaceFrame f, HitPart part, float2 uv)
{
	if (part.textureIndex == kHitNoResource)
		return kNeutralBase;
	return MaterialTexel(part.textureIndex, f.moving, f.mapped, uv, f.footprint, part.addressFlags);
}

float3 PhysicalTint(float3 value)
{
	return select(value <= 0.04045f, value / 12.92f, pow((value + 0.055f) / 1.055f, 2.4f));
}

float3 EmissiveSample(SurfaceFrame f, HitPart part, float2 uv, float4 vertex, uint flags)
{
	float3 emission = part.emission;
	if (!any(emission > 0))
		return 0;
	if (part.glowTexture != kHitNoResource) {
		const HitTexture glow = Textures[part.glowTexture + (f.moving ? StaticTextures : 0)];
		emission *= glow.averageAlpha < 0 ? 0 : SampleMaterial(glow, f.mapped, uv, f.footprint, true, part.addressFlags).rgb;
		if (flags & kPhysicalVertexColor)
			emission *= PhysicalTint(saturate(vertex.rgb));
	}
	return emission;
}

void ReadFeatures(SurfaceFrame f, HitPhysical data, float2 uv, inout PhysicalSurface m)
{
	const HitPhysicalParams a = data.params;
	const float2 back = UnpackUV(a.backRoughness);
	const float2 balance = UnpackUV(a.balanceFront);
	const float4 layer = float4(UnpackUV(a.layerRG), UnpackUV(a.layerBStrength));
	[branch] if (a.flags & (kPhysicalThin | kPhysicalFoliage)) {
		m.front = saturate(balance.y);
		m.back = saturate(back.x);
		m.backRoughness = max(back.y, kMinimumRoughness);
	}
	const float2 outerUV = (a.flags & kPhysicalInterlayer) ? f.uv : uv;
	[branch] if (a.flags & (kPhysicalSubsurface | kPhysicalCoat | kPhysicalThin | kPhysicalFoliage)) {
		const float4 feature = MapAt(f, data.featureTexture, a.flags, outerUV, 1);
		const float3 color = layer.rgb * PhysicalTint(feature.rgb);
		const float mask = saturate(feature.a * layer.a);
		if (a.flags & kPhysicalCoat) {
			const float4 properties = MapAt(f, data.feature2Texture, a.flags, outerUV, float4(0.5f, 0.5f, 1, 1));
			m.coat = mask;
			m.coatColor = (a.flags & kPhysicalColoredCoat) ? color : 1;
			const float2 coat = UnpackUV(a.coatRoughnessSpecular);
			m.coatRoughness = clamp(coat.x * properties.w, kMinimumRoughness, 1);
			m.coatF0 = saturate(coat.y);
			if ((a.flags & kPhysicalCoatNormal) && any(f.t))
				m.coatNormal = TangentNormal(f, properties.xyz);
		} else {
			m.thickness = mask;
			m.transmission = color * (data.featureTexture == kHitNoResource ? m.base : 1) * saturate(balance.x);
		}
	}
	[branch] if (a.flags & kPhysicalFuzz) {
		const float4 fuzz = float4(UnpackUV(a.fuzzRG), UnpackUV(a.fuzzBWeight));
		const float4 pattern = MapAt(f, data.feature2Texture, a.flags, uv, 1);
		m.fuzz = saturate(fuzz.rgb * PhysicalTint(pattern.rgb) * fuzz.w * pattern.w);
		const float roughness = (a.flags & kPhysicalFuzzMap) ? MapAt(f, data.heightTexture, a.flags, uv, m.rmaos.r).g : UnpackUV(a.fuzzRoughness).x;
		m.fuzzRoughness = roughness < 0 ? m.rmaos.r : max(kMinimumRoughness, roughness);
	}
	if (a.flags & kPhysicalGlint) {
		const float2 gr = UnpackUV(a.glintRoughnessRandom);
		m.glint = SurfaceGlint(uv, f.span, UnpackUV(a.glintScaleDensity), gr.y);
		m.glintRoughness = max(gr.x, kMinimumRoughness);
	}
}

void ProjectMaterial(SurfaceFrame f, HitPhysicalParams a, float alpha, inout PhysicalSurface m)
{
	const float2 slope = UnpackUV(a.projectionZFalloff);
	const float2 limits = UnpackUV(a.projectionScaleThreshold);
	const float3 axis = SafeDirection(float3(UnpackUV(a.projectionXY), slope.x), float3(0, 0, 1));
	const float2 uv = f.world.xy * limits.x;
	const float2 spec = UnpackUV(a.projectedSpecular);
	const float grain = NativeMaterialNoise(f.world * spec.y);
	const float kTransitionWidth = 0.1f;
	const float weight = smoothstep(-kTransitionWidth, kTransitionWidth, dot(m.normal, axis) * alpha - limits.y - grain * slope.y);
	const float4 layer = float4(UnpackUV(a.projectedRG), UnpackUV(a.projectedBRoughness));
	m.base = lerp(m.base, PhysicalTint(layer.rgb), weight);
	m.rmaos = lerp(m.rmaos, float4(layer.w, 0, m.rmaos.b, spec.x), weight);
	m.coat *= 1 - weight;
	m.fuzz *= 1 - weight;
	m.transmission *= 1 - weight;
	if (a.flags & kPhysicalProjectedGlint) {
		const float2 gr = UnpackUV(a.projectedGlintRoughnessRandom);
		m.glint = lerp(m.glint, SurfaceGlint(uv, f.span, UnpackUV(a.projectedGlintScaleDensity), gr.y), weight);
		m.glintRoughness = lerp(m.glintRoughness, max(gr.x, kMinimumRoughness), weight);
	}
}

bool ReadPhysicalLayer(SurfaceFrame f, HitPart part, float4 vertex, bool landscape, out PhysicalSurface m)
{
	m = (PhysicalSurface)0;
	m.map = part.responseTexture;
	m.front = 1;
	m.backRoughness = 1;
	m.normal = m.coatNormal = f.n;
	m.coatColor = 1;
	m.height = 0.5f;
	const HitPhysical data = LoadPhysical(f.moving, part);
	m.flags = data.params.flags;
	const float2 uv = DisplaceSurface(f, data, landscape, m);
	const bool hasMap = ReadResponse(part, f.moving, f.mapped, uv, f.footprint, m.rmaos);
	if (!hasMap)
		m.rmaos = float4(1, 0, 1, kNeutralF0);
	m.rmaos.x = max(m.rmaos.x, kMinimumRoughness);
	const float3 vertexTint = (m.flags & kPhysicalVertexColor) && !landscape ? PhysicalTint(saturate(vertex.rgb)) : 1;
	const float3 base = BaseSample(f, part, uv);
	m.base = saturate(base * part.tint * vertexTint);
	m.shifted = f.primary && !landscape && any(uv != f.uv);
	m.reliefTint = 1;
	[branch] if (m.shifted && part.textureIndex != kHitNoResource) {
		const float kMinModulation = 0.02f;
		const float kMaxModulation = 3.0f;
		m.reliefTint = min(kMaxModulation, (base + kMinModulation) / (BaseSample(f, part, f.uv) + kMinModulation));
	}
	m.emission = EmissiveSample(f, part, uv, vertex, m.flags);
	[branch] if (f.mapped && any(f.t) && data.normalTexture != kHitNoResource && !(m.flags & kPhysicalModelNormal)) {
		const float3 raw = MapAt(f, data.normalTexture, part.addressFlags, uv, float4(0.5f, 0.5f, 1, 1)).xyz;
		m.normal = TangentNormal(f, raw);
	}
	m.coatNormal = m.normal;
	ReadFeatures(f, data, uv, m);
	if (m.flags & kPhysicalProjected)
		ProjectMaterial(f, data.params, (m.flags & kPhysicalVertexAlpha) ? vertex.a : 1, m);
	return hasMap || (m.flags & (kPhysicalProjected | kPhysicalCoat | kPhysicalFuzz | kPhysicalThin | kPhysicalFoliage | kPhysicalSubsurface | kPhysicalHair | kPhysicalGlint)) ||
		((m.flags & kPhysicalMarked) && any(m.emission > 0));
}

bool ReadPhysicalSurface(SurfaceFrame f, HitInstance instance, HitPart part, uint primitive, float2 bary, out PhysicalSurface m)
{
	float4 high;
	const float4 low = SurfaceVertex(f.moving, instance, primitive, bary, high);
	if (part.firstLayer == kHitNoResource || !(instance.attributeFlags & kHitHasWeights))
		return ReadPhysicalLayer(f, part, low, false, m);

	m = (PhysicalSurface)0;
	m.map = kHitNoResource;
	m.layered = true;
	float total = 0, best = 0;
	bool authored = false;
	const float kBlendSharpness = 4;
	const float kMinimumWeight = 1.0f / 255.0f;
	[loop] for (uint layer = 0; layer < kPhysicalLayerCount; ++layer) {
		const float weight = layer < 4 ? low[layer & 3] : high[layer & 3];
		if (weight < kMinimumWeight)
			continue;
		const HitPart tile = LoadLayer(f.moving, part, layer);
		PhysicalSurface sampleLayer;
		const bool physical = ReadPhysicalLayer(f, tile, 1, true, sampleLayer);
		authored = authored || physical;
		const float contribution = weight * exp2((sampleLayer.height - 0.5f) * kBlendSharpness);
		total += contribution;
		m.climate += float2((tile.flags & kIlluminationIce) != 0, (tile.flags & kIlluminationSnow) != 0) * contribution;
		m.base += sampleLayer.base * contribution;
		m.normal += sampleLayer.normal * contribution;
		m.rmaos += sampleLayer.rmaos * contribution;
		m.emission += sampleLayer.emission * contribution;
		m.height += sampleLayer.height * contribution;
		m.glint += sampleLayer.glint * contribution;
		m.glintRoughness += sampleLayer.glintRoughness * contribution;
		m.flags |= sampleLayer.flags;
		if (contribution > best && physical) {
			m.map = sampleLayer.map;
			best = contribution;
		}
	}
	const float inverse = rcp(max(total, EPSILON_DIVISION));
	m.climate *= inverse;
	m.base *= inverse;
	m.rmaos *= inverse;
	m.normal = SafeDirection(m.normal, f.n);
	m.coatNormal = m.normal;
	m.coatColor = 1;
	m.height *= inverse;
	m.emission *= inverse;
	m.glint *= inverse;
	m.glintRoughness *= inverse;
	m.front = 1;
	return authored;
}

void ApplyClimate(SurfaceFrame f, uint flags, inout PhysicalSurface m)
{
	const float iceWeight = m.layered ? m.climate.x : float((flags & kIlluminationIce) != 0);
	const float snowWeight = m.layered ? m.climate.y : float((flags & kIlluminationSnow) != 0);
	if (iceWeight > 0) {
		float frost;
		const float3 ice = NativeIceReflectance(m.normal, f.world, f.distanceToEye, 1, frost);
		m.base = lerp(m.base, ice, iceWeight * kIceTintStrength);
		const float2 kIceRoughness = float2(0.08f, 0.45f);
		m.rmaos.r = lerp(m.rmaos.r, lerp(kIceRoughness.x, kIceRoughness.y, frost), iceWeight * kIceTintStrength);
	}
	if ((snowWeight > 0 || (flags & kIlluminationProjectedSnow)) && !(m.flags & kPhysicalProjected)) {
		const float coverage = max(snowWeight, (flags & kIlluminationProjectedSnow) ? saturate(m.normal.z) : 0);
		NativeSnowSurface snow;
		if (coverage > 0 && NativeEvaluateSnowSurface(coverage, f.world, m.normal, f.distanceToEye / max(Size.y, 1u), f.primary, snow)) {
			m.base = lerp(m.base, snow.diffuseReflectance, coverage);
			m.normal = SafeDirection(lerp(m.normal, snow.normal, coverage), m.normal);
			m.rmaos = lerp(m.rmaos, float4(snow.roughness, 0, 1, snow.dielectricF0), coverage);
			m.coat *= 1 - coverage;
			m.fuzz *= 1 - coverage;
			m.emission *= 1 - coverage;
		}
	}
}

struct SurfaceEnergy
{
	float3 f0, diffuse, ambient, reflected, compensation, filter;
	float nv;
};

SurfaceEnergy ResolveEnergy(PhysicalSurface m, float3 view)
{
	SurfaceEnergy e;
	e.nv = max(kMinimumViewCosine, saturate(dot(m.normal, view)));
	e.f0 = lerp(m.rmaos.aaa, m.base, m.rmaos.g);
	const float2 split = BRDF::EnvBRDF(m.rmaos.r, e.nv);
	const float kMinSingleScatter = 0.25f;
	e.compensation = 1 + e.f0 * (rcp(max(kMinSingleScatter, split.x + split.y)) - 1);
	const float3 specular = saturate((e.f0 * split.x + split.y) * e.compensation * m.front);
	const float3 coatF = BRDF::F_Schlick(m.coatF0.xxx, saturate(dot(m.coatNormal, view))) * m.coat;
	const float sheen = pow(1 - e.nv, 3.0f);
	e.filter = (1 - coatF) * lerp(1, m.coatColor, m.coat) * (1 - sheen * m.fuzz);
	e.diffuse = m.base * (1 - m.rmaos.g) * (1 - specular) * e.filter;
	e.ambient = (e.diffuse + sheen * m.fuzz) * MultiBounceAO(m.base, m.rmaos.b);
	e.reflected = saturate(coatF + specular * e.filter) * SpecularOcclusion(e.nv, m.rmaos.r * m.rmaos.r, m.rmaos.b);
	return e;
}

float HeightVisibility(PhysicalSurface m, SurfaceFrame f, float3 light)
{
	const float2 slope = float2(dot(f.t, light), dot(f.b, light));
	const float4 weights = max(0, float4(slope.x, -slope.x, slope.y, -slope.y));
	const float horizon = dot(weights, m.horizon);
	const float kPenumbra = 0.1f;
	return horizon > 0 ? smoothstep(horizon - kPenumbra, horizon + kPenumbra, dot(f.n, light)) : 1;
}

float3 PhysicalDirect(PhysicalSurface m, SurfaceEnergy e, SurfaceFrame f, float3 light, float angularRadius, float micro, bool specular)
{
	const float nl = dot(m.normal, light);
	const float3 halfVector = SafeDirection(f.v + light, m.normal);
	const float vh = saturate(dot(f.v, halfVector));
	const float nh = saturate(dot(m.normal, halfVector));
	const float3 transmittance = (1 - m.thickness) * m.transmission * e.filter;
	[branch] if (nl <= 0) {
		float3 back = transmittance * (-nl);
		if (specular && m.back > 0) {
			const float rough = clamp(m.rmaos.r * m.backRoughness, kMinimumRoughness, 1);
			const float3 backH = SafeDirection(f.v - light, m.normal);
			back += m.back * Math::PI * (-nl) * BRDF::D_GGX(rough, saturate(dot(m.normal, backH))) *
				BRDF::Vis_SmithJointApprox(rough, e.nv, -nl) * BRDF::F_Schlick(e.f0, saturate(dot(f.v, backH)));
		}
		return back;
	}
	const float visibility = lerp(1, ApproximateDirectOcculusion(m.rmaos.b, nl) * HeightVisibility(m, f, light), micro);
	float3 value = e.diffuse * nl;
	if (m.flags & (kPhysicalThin | kPhysicalFoliage | kPhysicalSubsurface)) {
		const float kWrap = 0.5f;
		value += transmittance * (saturate((nl + kWrap) / (1 + kWrap)) - nl);
	}
	[branch] if (specular) {
		const float rough = min(1.0f, sqrt(m.rmaos.r * m.rmaos.r + angularRadius));
		const float3 fresnel = BRDF::F_Schlick(e.f0, vh);
		float distribution = BRDF::D_GGX(rough, nh);
		if ((m.flags & kPhysicalHair) && any(f.t)) {
			const float strand = dot(f.t, halfVector);
			const float variance = max(rough * rough, kMinimumRoughness);
			distribution = exp(-strand * strand / variance) / (Math::PI * variance);
		}
		if (m.glint > 0) {
			const float kGlintShare = 0.12f;
			const float glint = BRDF::D_GGX(max(m.glintRoughness, rough * 0.5f), nh);
			distribution = lerp(distribution, glint, saturate(m.glint * kGlintShare));
		}
		value += Math::PI * nl * distribution * BRDF::Vis_SmithJointApprox(rough, e.nv, nl) *
			fresnel * e.compensation * e.filter * m.front;
		if (any(m.fuzz > 0))
			value += Math::PI * nl * m.fuzz * BRDF::D_Charlie(m.fuzzRoughness, nh) * BRDF::Vis_Neubelt(e.nv, nl);
		if (m.coat > 0) {
			const float coatNl = saturate(dot(m.coatNormal, light));
			const float coatNv = max(kMinimumViewCosine, dot(m.coatNormal, f.v));
			const float coatRoughness = min(1.0f, sqrt(m.coatRoughness * m.coatRoughness + angularRadius));
			value += Math::PI * coatNl * m.coat * BRDF::F_Schlick(m.coatF0.xxx, vh) *
				BRDF::D_GGX(coatRoughness, saturate(dot(m.coatNormal, halfVector))) *
				BRDF::Vis_SmithJointApprox(coatRoughness, coatNv, max(coatNl, EPSILON_DOT_CLAMP));
		}
	}
	return visibility * value;
}
#endif
