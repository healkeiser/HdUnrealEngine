# Opacity and glass

UE has three ways to let the background through a surface, and hdUE picks one from the material: a partly present surface (translucent), a cutout (masked), or glass (transmission). Only transmission bends light: see [Refraction](#refraction).

The figures on this page use the shader ball (`samples/docs/lookdev.usda`). Below: Preview Surface at opacity 0.2, then Standard Surface with transmission 1 (Realtime, Ray Traced translucency with Use Ray Traced Refraction).

<div class="hdue-figure" data-figure="opacity-and-glass-models"></div>

## Which one you get

| You author | UE blend mode | Bends light | Use it for |
| --- | --- | --- | --- |
| Preview Surface **Opacity** below 1, **Opacity Threshold** 0 | Translucent | No | Thin films, holograms, fades |
| Preview Surface **Opacity Threshold** above 0 | Masked: cut at the threshold | No | Leaves, fences, cut-out cards |
| MaterialX **Opacity** (`opacity`, `geometry_opacity`) textured or below 1 | Masked: cut at 0.3333 | No | Foliage from MaterialX |
| MaterialX **Transmission** above 0 | Translucent Standard Surface, with refraction | Yes | Glass, water, liquids, plastics |
| `displayOpacity` on a prim with no material | Translucent | No | Quick previews |

A Standard Surface with transmission is never cut out by its `opacity`. An OpenPBR surface with a `geometry_opacity` cutout ignores its transmission.

See [Preview Surface](preview-surface.md#opacity) for the opacity inputs, with figures.

## Using it in Solaris

1. Build a **MaterialX Standard Surface** in a Karma Material Builder or Material Library.
2. Set **Transmission** to 1 and **Base** to 0. Glass gets its colour from transmission, not from the base.
3. Set **Specular IOR**: 1.5 for glass, 1.33 for water. It sets how strong the reflection is and how much the glass bends light.
4. In Realtime, set **Translucency Method** (`unreal:postProcess:TranslucencyType`, hdUE Render Settings > Rendering Features > Translucency) to **Ray Traced** and turn **Use Ray Traced Refraction** on: the glass then bends light as the Path Tracer bends it.

## Translucency Method

<div class="hdue-params" markdown>

<div class="hdue-param" markdown>
<div class="hdue-param__name" markdown="span">Translucency Method</div>
<div class="hdue-param__body" markdown>
<dl class="hdue-facts" markdown><div markdown><dt>USD attribute</dt><dd markdown="span">[`unreal:postProcess:TranslucencyType`](../reference/render-settings/rendering-features.md#unreal-postprocess-translucencytype)</dd></div><div markdown><dt>Default</dt><dd markdown="span">Raster</dd></div><span class="hdue-badge">Realtime only</span></dl>
</div>
</div>

</div>

How UE draws translucent surfaces in Realtime. **Raster** draws them over the scene. **Ray Traced** traces reflection rays and the rays that pass through them, and comes much closer to the Path Tracer. Both bend what shows through the glass in screen space, unless **Use Ray Traced Refraction** is on (see [Refraction](#refraction)). The Path Tracer always traces glass.

<div class="hdue-figure" data-figure="opacity-and-glass-translucency-method"></div>

With Ray Traced, its section shows UE's own settings: [Max. Primary Hit Events](../reference/render-settings/rendering-features.md#unreal-postprocess-raytracingtranslucencymaxprimaryhitevents) (default 4), [Max. Secondary Hit Events](../reference/render-settings/rendering-features.md#unreal-postprocess-raytracingtranslucencymaxsecondaryhitevents) (default 2) and [Use Ray Traced Refraction](../reference/render-settings/rendering-features.md#unreal-postprocess-raytracingtranslucencyuseraytracedrefraction) (default off: refraction stays a screen-space effect). Ray Traced costs more GPU time than Raster.

## Refraction

Refraction is the bending of light where it enters and leaves glass. **Specular IOR** (`specular_IOR`, default 1.5) is the index of refraction: 1 bends nothing, 1.33 is water, 1.5 is glass.

In the Path Tracer, solid glass bends light by its **Specular IOR**: a glass ball is a lens and shows what is behind it mirrored and upside down.

In Realtime, how glass bends light depends on the **Translucency Method**:

- **Ray Traced** with **Use Ray Traced Refraction** on traces the bent rays, as the Path Tracer does. UE notes that it does not work well with rough refraction.
- **Raster**, and **Ray Traced** with **Use Ray Traced Refraction** off (the default), shift the image behind the glass in screen space. It is an approximation: the glass magnifies what is behind it instead of mirroring it, and cannot show what is outside the frame or hidden behind another object.

A **thin_walled** surface never bends light: it is a shell without thickness, like a window pane made of one quad or a soap bubble.

## Specular Roughness

<div class="hdue-params" markdown>

<div class="hdue-param" markdown>
<div class="hdue-param__name" markdown="span">Specular Roughness</div>
<div class="hdue-param__body" markdown>
<dl class="hdue-facts" markdown><div markdown><dt>USD attribute</dt><dd markdown="span">`specular_roughness`</dd></div><div markdown><dt>Default</dt><dd markdown="span">0.2</dd></div></dl>
</div>
</div>

</div>

On a transmissive surface, roughness blurs both the reflection and what is seen through the glass: frosted glass. Path Tracer below. In Realtime with Ray Traced translucency, roughness above **Max Roughness** (0.6) fades out the traced refraction, and **Use Ray Traced Refraction** does not blur what is seen through rough glass: leave it off for frosted glass.

<div class="hdue-figure" data-figure="opacity-and-glass-roughness"></div>

## Transmission Color and Transmission Depth

<div class="hdue-params" markdown>

<div class="hdue-param" markdown>
<div class="hdue-param__name" markdown="span">Transmission Color</div>
<div class="hdue-param__body" markdown>
<dl class="hdue-facts" markdown><div markdown><dt>USD attribute</dt><dd markdown="span">`transmission_color`</dd></div><div markdown><dt>Default</dt><dd markdown="span">(1, 1, 1)</dd></div></dl>
</div>
</div>

<div class="hdue-param" markdown>
<div class="hdue-param__name" markdown="span">Transmission Depth</div>
<div class="hdue-param__body" markdown>
<dl class="hdue-facts" markdown><div markdown><dt>USD attribute</dt><dd markdown="span">`transmission_depth`</dd></div><div markdown><dt>Default</dt><dd markdown="span">0, scene units</dd></div></dl>
</div>
</div>

</div>

Light travelling through the glass reaches **Transmission Color** after **Transmission Depth**: thick parts are darker and more saturated than thin ones, as in a bottle. UE turns the pair into an absorption distance (its `Substrate-StandardSurface-Translucent` function, as Interchange imports it). Path Tracer below, on a 9 cm ball.

<div class="hdue-figure" data-figure="opacity-and-glass-transmission-depth"></div>

!!! note
    At **Transmission Depth** 0 (the Standard Surface default), **Transmission Color** tints the glass at its surface, without absorption inside: both render modes show the same tint whatever the object's thickness. Set a depth for the colour to deepen with thickness, as in a bottle. UE's Path Tracer reads a surface tint as one only while every channel is under 0.99, so hdUE scales a brighter colour down to it, keeping its hue: at most 1% darker than authored.

## Shadows

In the Path Tracer, glass and other see-through surfaces cast shadows, and light focused through glass brightens parts of them (caustics, noisy at low sample counts).

In Realtime, translucent surfaces (glass, and Preview Surface opacity below 1) cast no shadow, as in UE with its defaults:

- UE's shadow maps leave translucent materials out unless the material has **Cast Dynamic Shadow as Masked** on (`FMaterial::ShouldCastDynamicShadows`). It is off by default, UE's USD and MaterialX importers do not set it, and it changes the material's compiled shaders, which hdUE's runtime cannot rebuild.
- UE's own translucent shadows are per-object Fourier opacity maps (**Cast Volumetric Translucent Shadow** on the mesh), which UE's [Lit Translucency](https://dev.epicgames.com/documentation/unreal-engine/lit-translucency-in-unreal-engine) page says ring on more opaque translucency; coloured glass shadows need lights baked with Lightmass. hdUE sets neither.
- UE's ray traced translucent shadows (`r.RayTracing.Shadows.Translucency`, off by default, "very expensive") gave no shadow in hdUE's runtime either.

Render in the Path Tracer when the shadow of glass matters.

## Alpha behind glass

The beauty's alpha behind glass is the alpha of what the glass shows: an opaque object seen through a pane keeps alpha 1, so you can composite it over a background. See [Alpha](../output/alpha.md).

## Recipes

How to get these looks on a MaterialX Standard Surface. Inputs not listed stay at their default. Path Tracer below. In Realtime, set **Translucency Method** to **Ray Traced**; **Use Ray Traced Refraction** suits clear glass, and frosted glass needs it off.

<div class="hdue-figure" data-figure="opacity-and-glass-recipes"></div>

| Look | Inputs |
| --- | --- |
| Clear glass | `base` 0, `specular_roughness` 0, `specular_IOR` 1.5, `transmission` 1 |
| Frosted glass | `base` 0, `specular_roughness` 0.3, `specular_IOR` 1.5, `transmission` 1 |
| Green bottle glass | `base` 0, `specular_roughness` 0, `specular_IOR` 1.5, `transmission` 1, `transmission_color` (0.3, 0.7, 0.45), `transmission_depth` 0.02 (2 cm in metres) |
| Water | `base` 0, `specular_roughness` 0, `specular_IOR` 1.33, `transmission` 1 |
| Thin window pane (a single quad) | Clear glass, plus `thin_walled` on |

[`samples/materialx/glass.usda`](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/materialx/glass.usda) shows an object behind clear glass and behind glass whose roughness follows a fractal smudge.

## Troubleshooting

| Symptom | Cause | Fix |
| --- | --- | --- |
| Glass shows bright rims or a flat overlay in Realtime, but looks right in the Path Tracer | **Translucency Method** is Raster | Set it to **Ray Traced** |
| A see-through surface does not refract | It uses Preview Surface **Opacity**, which is presence | Use MaterialX **Transmission** |
| A glass ball magnifies what is behind it in Realtime, but mirrors it in the Path Tracer | Realtime bends light in screen space by default | Set **Translucency Method** to **Ray Traced** and turn **Use Ray Traced Refraction** on ([Refraction](#refraction)) |
| Hollow glass (a shell with an inner surface) is darker with **Use Ray Traced Refraction** than in the Path Tracer | UE's ray traced translucency loses light there (the shader ball's mean is 0.29 against the Path Tracer's 0.43); raising the hit events does not change it | Judge thick hollow glass in the Path Tracer |
| Glass does not bend light | The material is **thin_walled**, or its **Specular IOR** is 1 | Turn **thin_walled** off on a closed, solid object; set the IOR |
| Everything behind a window pane is shifted or distorted | The pane is a single surface without **thin_walled**: light enters the glass and never leaves it | Turn **thin_walled** on, or model the pane with thickness |
| Frosted glass loses its refraction above a roughness | Ray Traced translucency fades out above **Max Roughness** (0.6) | Raise **Max Roughness**, or check in the Path Tracer |
| Glass casts no shadow in Realtime | UE's realtime shadows leave translucent materials out ([Shadows](#shadows)) | Render in the Path Tracer |
| A prim's `displayOpacity` varies per point but renders uniform, with a warning | A material carries one opacity | Bind a material with an opacity texture |
| Cutout foliage thins with distance in Realtime | Distant pixels read smaller mips | See [Preview Surface troubleshooting](preview-surface.md#troubleshooting) |

## Unreal Engine and Karma

- Transmission follows UE's Interchange import of MaterialX: the translucent Standard Surface function, coloured transmittance, refraction by index. UE's Path Tracer refracts only with that refraction method, which hdUE uses.
- UE 5.8.4's Standard Surface function reads the Path Tracer's refraction index from the specular weight instead of `specular_IOR`; hdUE gives it `specular_IOR`. Outside the Path Tracer the function sets the index to 1; hdUE gives Realtime `specular_IOR` too, as a UE glass material does through its **Refraction** input.
- A Preview Surface with partial opacity keeps about 0.8 of Karma's Fresnel reflections at its rims, since UE's opacity fades the whole surface.
- MaterialX cutouts use UE's clip value 0.3333; Karma renders fractional coverage.
