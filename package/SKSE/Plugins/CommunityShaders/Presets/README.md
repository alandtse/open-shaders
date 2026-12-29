# Unified Presets

Drop packs under this folder as `Presets/<PackId>/`.

Metadata (`<PackId>.json` or `preset.json`) is **optional**. A classic ENB folder dropped here works as-is.

## Supported layouts

### Classic ENB drop (no metadata)

Same shape as Nexus ENB presets (e.g. NAT.ENB):

```
Presets/NAT.ENB - .../
  enbseries.ini
  enbseries/enbeffect.fx
  enblocal.ini          (optional)
  ReadMe.txt            (optional, used as description)
  Data/                 (optional game assets)
  01_LOW .../           (optional quality variants)
```

### Nested Effects11 (with or without metadata)

```
Presets/MyPack/
  MyPack.json           (optional metadata)
  effects11/            (enbseries.ini + enbseries/)
  logo.png / cover.png / gallery/
```

### CS Presets pack

Scene Manager **Export preset** writes a pack in this layout; it can sit beside `effects11/` in the same pack:

```
Presets/MyPack/
  MyPack.json                        (metadata, merged on re-export)
  InteriorOnly/MyPack_<Feature>.json
  TimeOfDay/<Period>/MyPack_<Feature>.json
  Weather/<spid>/[<Period>/]MyPack_<Feature>.json
  Locations/<formKey>/[<Period>/]MyPack_<Feature>.json
  logo.png / cover.png / gallery/
```

Scene files of every enabled pack load, stacked in the [load order](#load-order). A pack without scene files adds no layer. Your own Scene Manager edits stay in `SceneSettings/SceneManager.json` and always apply on top.

Export writes `version` (`MAJOR.MINOR.PATCH`), `type` (`CS` or `E11`, the pipeline the preset targets) and the transition controls `periodTransitionHours`, `locationTransitionSeconds`, `weatherTransitionScale` and `transitionEase` into the metadata alongside the display fields below. Each applies while the pack is active, unless the user has set their own on the Scene Manager page. Choosing **E11 Preset** also saves the active Effects 11 layout into `effects11/` (`enbseries.ini` + `enbseries/`) and records `effects11.path` in the manifest.

### Baseline pack (feature defaults)

A `Baseline/` folder holds feature overwrites: the same setting trees a feature saves to `SettingsUser.json`, one file per feature, named `<FeatureShortName>.json` (or `<Anything>_<FeatureShortName>.json`). Use it to ship better defaults with a modpack, for example LOD Blending values that depend on the textures. It can sit beside `effects11/` and scene files in the same pack, or stand alone with `"type": "Baseline"`.

```
Presets/MyModpack/
  MyModpack.json                     (metadata, "type": "Baseline")
  Baseline/LODBlending.json          ({ "_metadata": { "description": "..." }, "<setting>": value, ... })
  logo.png / cover.png / gallery/
```

- Baseline sits **beneath** the Scene Manager and is independent of the active pack: applying a Baseline-only pack never replaces the active Effects 11 / CS pack, and several Baseline packs can be enabled at once (the one higher in the [load order](#load-order) wins conflicts).
- It is not limited by the Scene Manager black/whitelists. Any setting a feature saves to `SettingsUser.json` can be set. Only per-feature files are read, so Menu, Advanced (compiler threads, log level, ...) and other global keys cannot be shipped this way; files that name an unknown feature, an unknown setting key or a value of the wrong type are skipped and reported under Feature Issues.
- Enabled Baseline packs are remembered in the `Presets` section of `SettingsUser.json` and re-applied every launch, so the values win over saved settings until the user changes a setting themselves (their change is kept as a delta; a change back to the pack's own value is not, so removing the pack later takes that setting with it). **Remove Baseline** stops applying the pack right away: the settings it set fall back to the layers beneath, and the user's own changes stay.
- Per-file `_metadata` holds `version` and `description`; `"enabled": false` keeps the file from loading.
- Open Shaders also reads existing `CommunityShaders/Overrides/` files; new preset packs use `Baseline/`.
- Author one from **Feature Overrides > Export Settings**, or **Export to Preset** on a feature's right-side action rail. Choose the pack name and settings to write to `Presets/<Pack Name>/Baseline/<Feature>.json` with a starter manifest. Full scene presets export from the standalone Scene Manager page.
- **Create Preset** with the type **Base Settings Preset** can also carry a scene layer: tick scene files or record files under _Contents_. Only your own saved edits are offered, not values from other presets, and never Post Processing scene settings or their LUTs: include Post Processing in the Base Settings instead. The Post Processing scene files of a pack declared `"type": "Baseline"` without Effects 11 are ignored when it loads. Exporting into an existing Baseline pack merges into the files it already has; deleting a value the pack supplied removes it from the pack, or records the deletion when another installed preset also sets it. The transition controls are never written.

## Load order

The Presets page lists packs by priority, highest first, and the arrows on a row move it.

- When two enabled packs set the same thing differently, the higher one wins, for Base Settings, scene settings and form edits alike. A pack's details list the scene settings and forms it overrides, or has overridden.
- The order only settles values set in the same place: a location's value still wins over an interior one, whichever pack it is from. The user's own edits win over every pack.
- Scene settings are settled one by one, so set linked ones together (Override Sky North and its angle). A form edit is settled whole. A weather or location uses either its flat or its per-period values, and the highest pack that writes `timeOfDayEnabled` there decides for all of them.
- Applying a pack with scene settings, form edits or Effects 11 files puts it at the top. One with only Base Settings keeps its place, and so do disabled packs.
- Only one Effects 11 payload is enabled at a time, and packs that need the Effects 11 pipeline are never enabled together with packs that set Post Processing. Applying one asks before it disables the others. At startup only a newly installed pack takes over, and a notice names the pack it turned off.
- The enabled packs are kept as `loadOrder` in the `Presets` section of `SettingsUser.json`, lowest priority first.

## Automatic presets

With **Automatically Apply Presets at Startup** on, a newly installed pack is applied at startup unless a feature in its `requiredFeatures` is not installed or its `csVersion` is a major version ahead. It goes to the top of the load order, above the packs already installed. A pack duplicated in game stays off until the user applies it, and so does an exported one whose conflict prompt was declined.

## Discovery

Packs are found under both the Data (VFS) path and the Community Shaders mod's own folder, so packs from other MO2 mods and packs created mid-session both show up. Folders starting with `_` or `.` are ignored.

## Metadata (optional, Presets packs)

When present, `<PackId>.json` can set name, author, version, description, tags, artwork paths (`logo` / `cover` / `screenshots`, relative to the pack folder), and backend paths (`effects11.path`, `backends`). `type` (`CS`, `E11` or `Baseline`) sets which group the pack is listed under; without it the group is inferred from the payloads found. Applying always loads every payload present. Without metadata the UI uses the folder name, ReadMe text, and inferred E11/CS Presets content and artwork.

`sceneControl` (feature short name to `true`) hands features Effects 11 replaces back to Community Shaders. It is the pack's default: the user's own choice for the pack is kept in `SettingsUser.json`, and the manifest is never rewritten for it. In the menu, **Control with Open Shaders** on the feature page, or in the Home page's Needs Attention list, makes the same choice. Physical Sky is not offered there, because it also needs the Post Processing pipeline.
