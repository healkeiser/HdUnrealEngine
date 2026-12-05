# Opacity and glass

UE has three ways to let the background through a surface, and hdUE picks one from the material: a partly present surface (translucent), a cutout (masked), or glass (transmission). Only transmission bends light, and only in the Path Tracer: see [Refraction](#refraction).

The figures on this page use the shader ball (`samples/docs/lookdev.usda`). Below: Preview Surface at opacity 0.2, then Standard Surface with transmission 1 (Realtime, Ray Traced translucency).

<div class="hdue-figure" data-figure="opacity-and-glass-models"></div>

## Which one you get

| You author | UE blend mode | Bends light | Use it for |
| --- | --- | --- | --- |
| Preview Surface **Opacity** below 1, **Opacity Threshold** 0 | Translucent | No | Thin films, holograms, fades |
| Preview Surface **Opacity Threshold** above 0 | Masked: cut at the threshold | No | Leaves, fences, cut-out cards |
| MaterialX **Opacity** (`opacity`, `geometry_opacity`) textured or below 1 | Masked: cut at 0.3333 | No | Foliage from MaterialX |
| MaterialX **Transmission** above 0 | Translucent Standard Surface, with refraction | In the Path Tracer | Glass, water, liquids, plastics |
| `displayOpacity` on a prim with no material | Translucent | No | Quick previews |

A Standard Surface with transmission is never cut out by its `opacity`. An OpenPBR surface with a `geometry_opacity` cutout ignores its transmission.

See [Preview Surface](preview-surface.md#opacity) for the opacity inputs, with figures.

## Using it in Solaris

1. Build a **MaterialX Standard Surface** in a Karma Material Builder or Material Library.
2. Set **Transmission** to 1 and **Base** to 0. Glass gets its colour from transmission, not from the base.
3. Set **Specular IOR**: 1.5 for glass, 1.33 for water. It sets how strong the reflection is and, in the Path Tracer, how much the glass bends light.
4. In Realtime, set **Translucency Method** (`unreal:postProcess:TranslucencyType`, hdUE Render Settings > Rendering Features > Translucency) to **Ray Traced**.

## Translucency Method

<div class="hdue-params" markdown>

<div class="hdue-param" markdown>
<div class="hdue-param__name" markdown="span">Translucency Method</div>
<div class="hdue-param__body" markdown>
<dl class="hdue-facts" markdown><div markdown><dt>USD attribute</dt><dd markdown="span">[`unreal:postProcess:TranslucencyType`](../reference/render-settings/rendering-features.md#unreal-postprocess-translucencytype)</dd></div><div markdown><dt>Default</dt><dd markdown="span">Raster</dd></div><span class="hdue-badge">Realtime only</span></dl>
</div>
</div>

</div>

How UE draws translucent surfaces in Realtime. **Raster** draws them over the scene. **Ray Traced** traces reflection rays and the rays that pass through them, and comes much closer to the Path Tracer. Neither bends what shows through the glass (see [Refraction](#refraction)). The Path Tracer always traces glass.

<div class="hdue-figure" data-figure="opacity-and-glass-translucency-method"></div>

With Ray Traced, its section shows UE's own settings: [Max. Primary Hit Events](../reference/render-settings/rendering-features.md#unreal-postprocess-raytracingtranslucencymaxprimaryhitevents) (default 4), [Max. Secondary Hit Events](../reference/render-settings/rendering-features.md#unreal-postprocess-raytracingtranslucencymaxsecondaryhitevents) (default 2) and [Use Ray Traced Refraction](../reference/render-settings/rendering-features.md#unreal-postprocess-raytracingtranslucencyuseraytracedrefraction) (default off: refraction stays a screen-space effect). Ray Traced costs more GPU time than Raster.

## Refraction

Refraction is the bending of light where it enters and leaves glass. **Specular IOR** (`specular_IOR`, default 1.5) is the index of refraction: 1 bends nothing, 1.33 is water, 1.5 is glass.

In the Path Tracer, solid glass bends light by its **Specular IOR**: a glass ball is a lens and shows what is behind it mirrored and upside down.

In Realtime, glass does not bend light, with either **Translucency Method**: UE's Standard Surface material gives it a refraction index of 1 outside the Path Tracer, and hdUE follows UE. **Specular IOR** still sets how strong the reflection is. To judge the bending, render with the Path Tracer.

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

On a transmissive surface, roughness blurs both the reflection and what is seen through the glass: frosted glass. With Ray Traced translucency, roughness above **Max Roughness** (0.6) fades out the traced refraction.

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
    At **Transmission Depth** 0 (the Standard Surface default), **Transmission Color** tints the glass at its surface, without absorption inside: both render modes show the same tint whatever the object's thickness. Set a depth for the colour to deepen with thickness, as in a bottle.

## Alpha behind glass

The beauty's alpha behind glass is the alpha of what the glass shows: an opaque object seen through a pane keeps alpha 1, so you can composite it over a background. See [Alpha](../output/alpha.md).

## Recipes

How to get these looks on a MaterialX Standard Surface. Inputs not listed stay at their default. In Realtime, set **Translucency Method** to **Ray Traced**.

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
| Glass does not bend what is behind it, whatever its **Specular IOR** | **Render Mode** is Realtime: UE's glass bends light in the Path Tracer only | Render with the Path Tracer ([Refraction](#refraction)) |
| Glass does not bend light in the Path Tracer | The material is **thin_walled**, or its **Specular IOR** is 1 | Turn **thin_walled** off on a closed, solid object; set the IOR |
| Everything behind a window pane is shifted or distorted in the Path Tracer | The pane is a single surface without **thin_walled**: light enters the glass and never leaves it | Turn **thin_walled** on, or model the pane with thickness |
| Frosted glass loses its refraction above a roughness | Ray Traced translucency fades out above **Max Roughness** (0.6) | Raise **Max Roughness**, or check in the Path Tracer |
| A prim's `displayOpacity` varies per point but renders uniform, with a warning | A material carries one opacity | Bind a material with an opacity texture |
| Cutout foliage thins with distance in Realtime | Distant pixels read smaller mips | See [Preview Surface troubleshooting](preview-surface.md#troubleshooting) |

## Unreal Engine and Karma

- Transmission follows UE's Interchange import of MaterialX: the translucent Standard Surface function, coloured transmittance, refraction by index. UE's Path Tracer refracts only with that refraction method, which hdUE uses.
- UE 5.8.4's Standard Surface function reads the Path Tracer's refraction index from the specular weight instead of `specular_IOR`; hdUE gives the Path Tracer `specular_IOR`. Outside the Path Tracer the function sets the index to 1, which hdUE keeps: Karma bends light through glass in its viewport too, hdUE's Realtime does not.
- A Preview Surface with partial opacity keeps about 0.8 of Karma's Fresnel reflections at its rims, since UE's opacity fades the whole surface.
- MaterialX cutouts use UE's clip value 0.3333; Karma renders fractional coverage.
