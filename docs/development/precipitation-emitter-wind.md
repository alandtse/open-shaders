# Skyrim precipitation emitter: wind angle update and the cached wind globals

Investigated 2026-12-10 on `feat/sspp-snow` (open-shaders, `alandtse/open-shaders`).
Ghidra project `SkyrimVR.gpr`. All four runtimes were analysed and the findings named and
saved back into Ghidra; per-runtime addresses are in the table below.

## TL;DR

1. **The emitter IS rebuilt against a live `sky->windAngle` every frame.** `Sky::Update` →
   `Precipitation::Update` → `Precipitation::UpdateShaderGeometry` reads `Sky+0x190`
   (`windAngle`) through a fresh `GetSky()` each call. There is no "baked at construction"
   staleness, so no emitter update is needed.
2. **Vanilla's drift vector is `(cos θ, sin θ)`.** Confirmed twice: the sincos return layout
   and the emitter store order, plus the volumetric accumulator's sign pattern.
3. **There is a real engine defect, but it is not on the emitter path.** `Sky::Update` caches
   the angle into a global only on a _wind-speed_ delta, copying the _pre-update_ angle. The
   only reader of that global is `VolumetricLightingDescriptor::Render` (the light-shaft drift
   term). Precipitation reads `Sky+0x190` directly.
4. **Our code already reads the authoritative field**, so our features are unaffected and our
   three `(cos, sin)` sites match vanilla.

## Function map (all four runtimes)

| Purpose                               | SE 1.5.97                                     | AE 1.6.1170                                            | AE 1.7.104                                                             | VR 1.4.15     |
| ------------------------------------- | --------------------------------------------- | ------------------------------------------------------ | ---------------------------------------------------------------------- | ------------- |
| `Sky::Update`                         | `0x1403b1670`                                 | `0x14040ab40`                                          | `0x140411ec0`                                                          | `0x1403c1410` |
| `Sky::UpdateWind`                     | `0x1403b3410`                                 | `0x14040cb90`                                          | (inlined in `Sky::Update`)                                             | `0x1403c31b0` |
| `Precipitation::Update`               | `0x1403aebd0`                                 | `0x140407b60`                                          | `0x14040eed0`                                                          | `0x1403be8d0` |
| `Precipitation::UpdateShaderGeometry` | `0x1403b0130`                                 | `BGSShaderParticleGeometryData::sub`                   | `0x140410500`                                                          | `0x1403bfea0` |
| cached wind-angle global              | `0x1431d0e58`                                 | `0x14332a320`                                          | `0x1433d3d20`                                                          | `0x143422fd0` |
| cached wind-speed global              | `0x141e0de48`                                 | `0x142032fd4`                                          | `0x1420d6818`                                                          | `0x141ed3ab4` |
| angle global's real reader            | `Precipitation::PositionOcclusionCamera` etc. | `VolumetricLightingDescriptor::Render` (`0x1414c57a0`) | `0x141531b30` ← `VolumetricLightingDescriptor::Render` (`0x1415312d0`) | —             |

Labels written into the Ghidra project: `Precipitation::Update`,
`Precipitation::UpdateShaderGeometry`, `Precipitation::BuildPrecipGeometry`,
`Precipitation::CreateEmitter`, `Precipitation::Ctor2`, `Precipitation::UpdateLODPrecip`,
`Sky::UpdateWind`, `g_precipCachedWindAngle`, `g_precipCachedWindSpeed`. All programs saved.

Cross-runtime identity was established through the recovered signature rather than offsets
(which do not carry between binaries):

```c
void UpdateShaderGeometry(BSGeometry *a_precipGeometry, NiCamera *a_camera, float a_delta,
                          float a_cubeSize, float a_particleDensity,
                          float a_windSpeed, float a_windAngle);
```

## The emitter reads the live field

SE 1.5.97 `UpdateShaderGeometry` (`0x1403b0130`), the clearest copy:

```c
fVar3 = gRenderPassSortReverseScale;          // default wind speed
pSVar2 = GetSky();
fVar4 = fVar3;                                // default wind angle
if ((pSVar2->flags & kUpdateWind) != kNone) {
    fVar3 = _fPrecipWindMult_ * GetSky()->windSpeed;   // Sky+0x18C
    fVar4 = GetSky()->windAngle;                       // Sky+0x190
}
BSTriShape::sub_140249550(geometry, camera, delta, cubeSize, density, fVar3, fVar4, ...);
```

AE 1.7.104 `Precipitation::UpdateShaderGeometry` (`0x140410500`), lines 12-19: same shape,
`fVar2 = DAT_14209e560 * *(float *)(GetSky() + 0x18c)` and
`fVar3 = *(float *)(GetSky() + 400)`. VR `0x1403bfea0` is byte-for-byte the same logic. AE
1.6.1170 reaches the identical result through
`BGSShaderParticleGeometryData::sub(pBVar15, fPrecipWindMult * GetSky()->windSpeed, fVar20, ...)`
with `fVar20 = GetSky()->windAngle` in `Precipitation::Update` (`0x140407b60`, lines 199-203).

`Sky::Update` clears the flags at the end of each frame
(`param_1->flags &= 0xffeffffc`, SE line 240 / AE-104 line 325), so `kUpdateWind` is
re-established by `Sky::UpdateWind` and the emitter never reads a stale field.

## The cached globals

`Sky::UpdateWind` (VR `0x1403c31b0`, lines 43-95) reduced:

```c
fVar1 = this->windSpeed;                                  // previous
this->windSpeed = weather->WindSpeed * k;
if (this->lastWeather) this->windSpeed = lerp(...);
if (fVar1 != this->windSpeed) {                           // ONLY on a speed delta
    DAT_141ed3ab4 = this->windSpeed;
    this->flags |= kUpdateWind;
    DAT_143422fd0 = this->windAngle;                      // cached angle, PRE-update
}
...
fVar9 = (fVar6 + fVar5) * fDegToRad;                      // fresh angle from weather
wrap into [0, 2pi);
this->flags |= kUpdateWind;
this->windAngle = fVar9;                                  // authoritative field
```

Reads of the cached globals, per runtime:

- **AE 1.7.104** — `0x1433d3d20` is read only at `0x141531b30:166-167`, i.e.
  `FUN_1415a8050(DAT_1433d3d20)` then accumulated into a per-frame drift term. Callers of
  `0x141531b30` are `VolumetricLightingDescriptor::Render` (`0x1415312d0`) and
  `FUN_141531820`. Light shafts, not precipitation.
- **AE 1.6.1170** — same shape: the reader is `0x1414c57a0`, called only from
  `VolumetricLightingDescriptor::Render` (`0x1414c4f40`) and `FUN_1414c5490`.
- **SE 1.5.97** — the analogous global is named `Precipitation::GetDirection` /
  `precipDirection` (`0x142f013c8`); its readers are
  `UpdateRainOcclusionData` / `PositionOcclusionCamera`. Again the occlusion-camera path.

So the speed-gated stale write is a genuine defect, but it degrades volumetric light-shaft
drift and the rain-occlusion camera, never the snow/rain emitter.

## Vector convention

`windVelocity = (cos θ, sin θ)`:

- `0x1415a8d00` returns `CONCAT44(sin_lane, cos_lane)` — low 32 bits are cos.
- The emitter stores the low lane to `+0x40` and the high lane to `+0x44`.
- The volumetric accumulator (`0x141531b30`, lines 175-181) adds the high lane scaled into `.y`
  and the low lane scaled into `.x`, matching.

## Consequences for our tree

`Sky+0x190` is the non-stale source and is what we already use:

| Site                                                                          | Current code                                    | Verdict |
| ----------------------------------------------------------------------------- | ----------------------------------------------- | ------- |
| `src/Features/ExponentialHeightFog.cpp:826`                                   | `{ cos(angle) * speed, sin(angle) * speed }`    | correct |
| `src/Features/ScreenSpacePhysicalParticles/Fields/EnvironmentalFields.cpp:99` | `{ cos(angle) * speed, sin(angle) * speed, 0 }` | correct |
| `src/Features/Wind/WindUpdate.cpp:121`                                        | `{ cos(angle), sin(angle) }`                    | correct |
| `src/Features/TreeWind.cpp:325`                                               | `atan2(direction.y, direction.x)`               | correct |

The earlier belief that vanilla used `(-sin, cos)` was wrong; the commit that rotated every
site to `(-sin, cos)` was reverted. What remains fixed are two pre-existing dev bugs with
swapped operands: `ExponentialHeightFog` built `(sin, cos)` and `TreeWind` recovered the angle
with `atan2(x, y)`.

## Follow-ups

- The speed-gated stale write only affects light-shaft drift and the rain-occlusion camera. A
  fix (write the cached angle from `Sky+0x190` unconditionally) is optional polish and must not
  be wired into the emitter.
- Not yet verified in game on SE or VR.
