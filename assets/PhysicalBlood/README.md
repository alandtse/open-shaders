# Blood albedo

`blood-albedo.png` is the editable sRGB albedo and coverage source. The shader uses
RGB directly for pigment and A for stochastic coverage. The water shader samples
the opaque center of the first atlas cell at mip 4 for its pigment. Keep that area
representative of fresh blood when replacing the artwork.

The runtime asset is `features/Physical Blood/Shaders/PhysicalBlood/blooddropatlas5x5.dds`:
1280 x 1280, BC3 UNORM, seven mip levels. The sampler stops at mip 6, where each
5 x 5 atlas cell still occupies a separate compression block. RGB is decoded by
the material shader; the SRV must not use an sRGB format. Alpha remains coverage.
The existing normal/gloss and blend-alpha atlases supply surface response.

`ConvertAlbedo.cpp` uses DirectXTex to resize, generate mips and compress the PNG.
Build it with the project's DirectXTex include/library directories and link
DirectXTex.lib, ole32.lib, windowscodecs.lib, d3d11.lib and dxgi.lib. Run:

```
ConvertAlbedo.exe blood-albedo.png <runtime DDS path>
```

Artwork was revised with the built-in image generation tool on 2026-09-23.
The original blood atlas was the reference. Prompt:

> Edit this game blood albedo atlas. Preserve exactly the 5 by 5 grid, individual
> silhouette shapes, positions and sizes of all 25 spots. Dark natural
> burgundy/maroon blood pigment with subtle brown-red variation, flat diffuse
> albedo only. Remove ALL white/pink rim pixels and all painted white highlights;
> highlights will come from the game lighting and normal map. No neon or saturated
> bright scarlet. Keep detailed uneven pigment within each spot, but no black
> voids. Transparent background with actual alpha; no shadows, text, checkerboard
> or backdrop. Square texture atlas.

The result retains the 25-cell arrangement and revises the individual silhouettes;
it is not a pixel-identical recolor. Conversion preserves the generated alpha.
