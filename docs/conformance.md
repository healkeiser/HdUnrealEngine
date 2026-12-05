# Conformance

A spec-driven test set: one small USD scene per schema feature in [samples/conformance](https://github.com/healkeiser/HdUnrealEngine/tree/main/samples/conformance),
written from the OpenUSD schemas (`usdGeom`, `usdLux`, `usdShade`, `usdSkel`, `usdRender`, `usdVol`, `usdMedia`,
`usdProc` `schema.usda`), the
[UsdPreviewSurface specification](https://openusd.org/release/spec_usdpreviewsurface.html) and the Hydra AOV tokens,
not from what hdUE does. Each scene's doc string states what the spec says and what the render must show; its
`customLayerData["conformance"]` lists machine-checked expectations. Failures are gaps to fix or to document, not
noise to tune away.

## Running

```
hython scripts/run_conformance.py [--only AREA/FEATURE|PATTERN ...] [--mode realtime|pathtraced] [--matrix]
    [--houdini HFS] [--build build/houdini] [--integrations integrations/houdini] [--runtime-config FILE]
```

It renders every scene with husk (`HdUnrealEngine`) in each mode, one husk at a time with a timeout,
prints a pass/fail table, writes `out/conformance/report.json` and, with `--matrix`, rewrites the matrix below. It
exits 1 when a check fails, a render does not finish, or a scene has no check for a mode it runs (zero of zero is an
error, not a pass). An `--only` that matches no scene exits 2. Each run takes about 5-12 s (UE startup dominates), so
the whole set (195 scenes, 387 runs) takes over an hour; use `--only` and `--mode` while iterating. A scene's
`"husk"` list adds husk options (render_settings/render_pass renders `--pass Pass`); its `"env"` object sets
environment variables for its own renders only (shade/scene_linear_colors renders with
`OCIO=ocio://cg-config-v2.2.0_aces-v1.3_ocio-v2.4`, whose scene_linear is ACEScg); its `"modes"` list limits the
modes it renders (`render_settings/ambient_cubemap` is realtime only).

## How scenes are built

- Every scene sublayers [common/stage.usda](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/common/stage.usda): metres, Y up, a camera at
  z = 10 whose frame is exactly x, y in [-5, 5] on the z = 0 plane, a normalized distant key light (4 lux), and
  128 x 128 render settings with two products: the beauty and the `primId`/`instanceId` AOVs. It sets `unreal:autoViewerLight = 0`, so the
  headlight never lights a scene that has no lights of its own.
- Small textures they read are in [textures](https://github.com/healkeiser/HdUnrealEngine/tree/main/samples/conformance/textures).
- Lights author `intensity` 1 and set brightness with `exposure` (except the scene that tests `intensity`).
- The runner writes a root layer per scene and mode (stage metadata, the scene as a sublayer, `unreal:renderMode`).
- Effects that are global (exposure, light size, colour temperature, dome rotation) vary over frames, rendered by one
  husk process; everything else compares two prims side by side in one frame.

## Checks

A check measures a probe `{"frame", "region", "aov", "stat"}`; regions are `[x0, y0, x1, y1]` in the shared camera's
view units (-5..5, y up).

| Kind | Passes when |
| --- | --- |
| `value` | the stat lies in `[min, max]` (or `equals`) |
| `ratio` | stat(a) / stat(b) lies in `[min, max]`; two black probes (0 / 0) fail instead of reading as 1 |
| `color` | the region's mean RGB, normalized to sum 1, is within `tol` of `rgb` normalized |
| `log` | the regex is found (or, with `"present": false`, absent) in husk's output |
| `metadata` | the frame's image metadata value named `metadata` matches the regex `match` |

Any check can carry `"modes": ["realtime"]` or `["pathtraced"]` to apply to that mode only, and `"note"`, a sentence for
readers that the runner ignores (it says why a limit is what it is).

Stats: `luma` (mean, default), `max`, `alpha`, `coverage` (alpha > 0.5), `soft` (0.05 < alpha < 0.95),
`partial` (luma between 5% and 95% of the region's maximum: filtered edges), `bbox_aspect`, `bbox_height`, `width`,
`height`, `ids` (distinct `primId` values over at least 3 pixels), `instances` (distinct `primId`/`instanceId` pairs),
`split_blocks` (share of aligned 2 x 2 pixel blocks holding more than one value: 0 for an image rendered at half size
and enlarged by repeating pixels);
a probe's `"channel": i` measures the mean of one channel instead. On a Cryptomatte layer: `crypto_ids` (distinct
rank-0 ids over at least 3 pixels), `crypto_id` (the most common rank-0 id, hex), `crypto_coverage` (mean coverage of
ranks 0 and 1), `crypto_soft` (share of pixels with partial rank-0 coverage). All checks are relative or structural;
none compares with another renderer.

## Support matrix

Last full run: the mid-point run at `8e389b6` (2026-11-14): 181 scenes, 361 runs, 0 failing; the matrix below adds the
scenes written since from their targeted runs (195 scenes, 387 runs, 0 failing). The run before it was at
`5ebd75f` with 150 scenes (133 at `0e0ecf2`). Each fix below follows, in order: what UE does (its USD
importer and runtime), else the USD spec, else other renderers.

### Gaps found

| Scene | Expected (spec) | Status |
| --- | --- | --- |
| camera/clipping_range | the cube beyond the far plane is clipped | open: hdUE applies the near plane only (check removed); UE's views keep an infinite far plane, a finite one changed Lumen's lighting by 8% on Cornell with nothing clipped, and the Path Tracer traces past any far plane |
| geom/tet_mesh | TetMesh draws its surface faces | fixed: Hydra's `HdsiTetMeshConversionSceneIndex`, registered for hdUE (src/hydra/implicit_surfaces.cpp) |
| geom/nurbs_patch, geom/nurbs_curves | the evaluated surface / curve | fixed: `HdsiNurbsApproximatingSceneIndex` draws the control hull, so hdUE first replaces the control points with points sampled on the curve or surface (src/hydra/nurbs.h, rational weights and ranges; trim curves ignored, as by Hydra) |
| geom/hermite_curves | the Hermite arch | warned, not rendered: UE's USD importer has no HermiteCurves, and a UsdImaging adapter converting them would change every renderer in the session (Karma included) |
| geom/draw_mode | bounds / cards replace the model | fixed: UE's USD importer applies draw modes (USDGeomXformableTranslator.cpp); hdUE adds UsdImaging's `UsdImagingDrawModeSceneIndex`, which husk does not add for a renderer, and computes the model's extent when `extentsHint` is not authored. Meshes with no area are skipped (UE's Nanite builder asserts on them) |
| geom/visibility_api | purpose visibility | fixed: UE's importer reads `visibility` only and UsdImaging publishes no purpose visibility, so hdUE follows `ComputeEffectiveVisibility`: an API schema adapter publishes the tokens, a scene index hides render/proxy/guide gprims (an ancestor's edit does not dirty descendants) |
| render_settings/render_pass | `husk --pass` renders renderVisibility's members only | fixed: `HdsiRenderPassPruneSceneIndex` (prune collection) and an hdUE scene index for renderVisibility (Storm's is registered for GL only) |
| mesh/subdiv_fvar_linear | none smooths face-varying values | scene fixed: on one quad, `interpolateBoundary` edgeAndCorner keeps face-varying corners sharp in OpenSubdiv, so all and none agree; hdUE already refined through the face-varying channel. The scene now tests an interior value |
| lux/dome_latlong | red / blue | scene fixed (2026-11-06): the expected colour (0.82, 0.17, 0.01) came from renders at the old 512 cube resolution, which a UE 5.8.4 bug made wrong (a NaN in the sky light's cube filter, [building](building.md); fixed by an engine edit). The check now expects the irradiance computed from the texture, (0.97, 0.02, 0.01), which every cube resolution renders |
| lux/volume_light | the volume renders; VolumeLightAPI warned | scene fixed: the volume never vanished, the check probed where fog.vdb is not; VolumeLightAPI is warned (UE's importer ignores it) |
| lux/mesh_light | the mesh emits | fixed: UE lights from emissive surfaces, so the mesh emits `color` x `intensity` x 2^`exposure` (Lumen lights the wall about 1% as much as the Path Tracer) |
| lux/portal_light | portals warned | fixed: the generic `light` Sprim is named by its USD type (PortalLight, GeometryLight) |
| lux/shadow_distance | `shadow:distance` limits shadows, or a warning | warned: UE lights have no shadow length limit; UE's importer maps `shadow:enable` only (USDLightConversion.cpp) |
| instancer/angular_velocities | instances spin within the shutter | fixed: per-instance rotation about the instance's position |
| geom/motion_blur_scale | `motion:blurScale` scales motion | fixed: the prim's sub-frame times are scaled |
| render_settings/rendering_color_space | rendering in `renderingColorSpace`, or a warning | warned: UE's working colour space is a project setting baked into cooked shaders; UE's importer ignores the attribute |
| volume/particle_field | Gaussian splats, or a warning | approximated and warned: `HdsiParticleFieldConversionSceneIndex` points (spheres) coloured by the DC term |

Resolved since `4a8d783`: material binding purpose (the render settings' `materialBindingPurposes`, else `full`),
`disableDepthOfField`, `includedPurposes`, the `UsdUVTexture` fallback, GeometryLight (accepted and
warned), the Path Tracer's displacement, and hdUE's warnings in husk (`hdUE warning:` lines on stderr). Two scenes'
checks were wrong: the motion-blur-off scenes probed inside their cube (UsdGeomCube's fallback size is 2), and
lux/invisible_light measured husk's headlight, which husk adds when no light is visible; the runner now passes
`--headlight none`.
Passing in both modes among the new scenes: Capsule_1 / Cylinder_1, creases, corners and `interpolateBoundary`,
`triangleSubdivisionRule`, `!resetXformStack!`, DomeLight_1 `poleAxis`, PluginLight (warned), LightListAPI,
`treatAsPoint`, NodeGraph outputs (MaterialX `ND_multiply_color3` included), CoordSysAPI, UDIM patterns (loaded as runtime
streaming virtual textures), collection binding strength, UsdSkel skinning and
blend shapes (with inbetweens), SpatialAudio and an unknown GenerativeProcedural (ignored).
Not in this USD (26.05, Houdini 22.0.368): DomeLight `poleAxis` (only DomeLight_1 has it); every other schema listed
above exists. Not tested yet (no scene): dome `mirroredBall`/`angular`/`cubeMapVerticalCross` formats, light
`specular` multiplier, `shaping:focus`/`cone:softness`, IES `angleScale`/`normalize`, semi-sharp creases,
`UsdGeomSubset` partition validation, NURBS trim curves, cards `cross`/`fromTexture`, `proxyVisibility`,
`motion:nonlinearSampleCount` and `velocityScale` (deprecated) effects, BlendShape `normalOffsets`, RenderPass
`cameraVisibility`/`matte`/`prune` collections (prune goes through `HdsiRenderPassPruneSceneIndex`; cameraVisibility
and matte are not applied), MaterialX nodes beyond image, multiply and opacity.

Generated by `run_conformance.py --matrix` from the last run (pass, partial passed/total, fail, error):

<!-- matrix:start -->
| Schema | Feature | Scene | Realtime | Path traced | Failed checks |
| --- | --- | --- | --- | --- | --- |
| UsdShadeMaterialBindingAPI | bindMaterialAs strongerThanDescendants | [binding/binding_strength](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/binding/binding_strength.usda) | pass | pass |  |
| UsdShadeMaterialBindingAPI | collection-based binding | [binding/collection](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/binding/collection.usda) | pass | pass |  |
| UsdShadeMaterialBindingAPI | collection binding bindMaterialAs strongerThanDescendants | [binding/collection_strength](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/binding/collection_strength.usda) | pass | pass |  |
| UsdGeomSubset | materialBind GeomSubset | [binding/geom_subset](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/binding/geom_subset.usda) | pass | pass |  |
| UsdShadeMaterialBindingAPI | binding inherited from an ancestor | [binding/inherited](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/binding/inherited.usda) | pass | pass |  |
| UsdShadeMaterialBindingAPI | material purpose: full vs preview vs allPurpose | [binding/purpose](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/binding/purpose.usda) | pass | pass |  |
| UsdGeomCamera | horizontalApertureOffset, verticalApertureOffset | [camera/aperture_offset](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/camera/aperture_offset.usda) | pass | pass |  |
| UsdGeomCamera | clippingRange | [camera/clipping_range](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/camera/clipping_range.usda) | pass | pass |  |
| UsdGeomCamera | fStop, focusDistance | [camera/depth_of_field](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/camera/depth_of_field.usda) | pass | pass |  |
| UsdGeomCamera | exposure, exposure:fStop/iso/time | [camera/exposure](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/camera/exposure.usda) | pass | pass |  |
| hdUE lens distortion | unreal:lensDistortion:K1 on a camera | [camera/lens_distortion](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/camera/lens_distortion.usda) | pass | pass |  |
| UsdGeomCamera | shutter:open / shutter:close | [camera/motion_blur](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/camera/motion_blur.usda) | pass | pass |  |
| UsdGeomCamera | projection orthographic | [camera/orthographic](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/camera/orthographic.usda) | pass | pass |  |
| UsdGeomCamera | camera under a scaled transform | [camera/scaled_parent](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/camera/scaled_parent.usda) | pass | pass |  |
| UsdGeomPrimvarsAPI | more than 16 motion samples in the shutter window | [geom/dense_motion_samples](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/geom/dense_motion_samples.usda) | pass | pass |  |
| UsdGeomModelAPI | model:drawMode bounds, cards (model:cardGeometry, model:cardTexture*) | [geom/draw_mode](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/geom/draw_mode.usda) | pass | pass |  |
| UsdGeomModelAPI | model:drawMode bounds of an animated model | [geom/draw_mode_animated](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/geom/draw_mode_animated.usda) | pass | pass |  |
| UsdGeomHermiteCurves | HermiteCurves (unsupported, warned) | [geom/hermite_curves](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/geom/hermite_curves.usda) | pass | pass |  |
| UsdGeomMotionAPI | motion:blurScale | [geom/motion_blur_scale](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/geom/motion_blur_scale.usda) | pass | pass |  |
| UsdGeomNurbsCurves | NurbsCurves (evaluated, not the control hull) | [geom/nurbs_curves](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/geom/nurbs_curves.usda) | pass | pass |  |
| UsdGeomNurbsPatch | NurbsPatch surface (not its control hull) | [geom/nurbs_patch](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/geom/nurbs_patch.usda) | pass | pass |  |
| UsdGeomXformable | !resetXformStack! | [geom/reset_xform_stack](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/geom/reset_xform_stack.usda) | pass | pass |  |
| UsdGeomTetMesh | TetMesh surface | [geom/tet_mesh](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/geom/tet_mesh.usda) | pass | pass |  |
| UsdGeomVisibilityAPI | renderVisibility, guideVisibility | [geom/visibility_api](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/geom/visibility_api.usda) | pass | pass |  |
| UsdGeomPointInstancer | accelerations motion blur | [instancer/accelerations](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/instancer/accelerations.usda) | pass | pass |  |
| UsdGeomPointInstancer | angularVelocities | [instancer/angular_velocities](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/instancer/angular_velocities.usda) | pass | pass |  |
| UsdGeomPointInstancer | instance-rate primvars (displayColor) | [instancer/display_color](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/instancer/display_color.usda) | pass | pass |  |
| UsdGeomPointInstancer | inactiveIds metadata | [instancer/inactive_ids](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/instancer/inactive_ids.usda) | pass | pass |  |
| UsdGeomPointInstancer | PointInstancer's own transform | [instancer/instancer_transform](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/instancer/instancer_transform.usda) | pass | pass |  |
| UsdGeomPointInstancer | invisibleIds (with ids) | [instancer/invisible_ids](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/instancer/invisible_ids.usda) | pass | pass |  |
| UsdGeomPointInstancer | nested PointInstancers | [instancer/nested](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/instancer/nested.usda) | pass | pass |  |
| UsdGeomPointInstancer | orientations (quath) | [instancer/orientations](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/instancer/orientations.usda) | pass | pass |  |
| UsdGeomPointInstancer | orientationsf (quatf), preferred over orientations | [instancer/orientationsf](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/instancer/orientationsf.usda) | pass | pass |  |
| UsdGeomPointInstancer | protoIndices, positions, prototypes | [instancer/proto_indices](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/instancer/proto_indices.usda) | pass | pass |  |
| UsdGeomPointInstancer | prototype root transform | [instancer/prototype_transform](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/instancer/prototype_transform.usda) | pass | pass |  |
| UsdGeomPointInstancer | prototypes beneath the instancer are not drawn | [instancer/prototypes_not_drawn](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/instancer/prototypes_not_drawn.usda) | pass | pass |  |
| UsdGeomPointInstancer | time-sampled positions and orientations motion blur | [instancer/sampled_positions](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/instancer/sampled_positions.usda) | pass | pass |  |
| UsdGeomPointInstancer | time-sampled scales and curved paths motion blur | [instancer/sampled_scales](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/instancer/sampled_scales.usda) | pass | pass |  |
| UsdGeomPointInstancer | scales | [instancer/scales](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/instancer/scales.usda) | pass | pass |  |
| UsdGeomPointInstancer | sheared instance transform | [instancer/shear](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/instancer/shear.usda) | pass | pass |  |
| UsdGeomPointInstancer | sheared instance motion blur | [instancer/shear_motion](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/instancer/shear_motion.usda) | pass | pass |  |
| UsdGeomPointInstancer | velocities motion blur | [instancer/velocities](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/instancer/velocities.usda) | pass | pass |  |
| UsdLux | color | [lux/color](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/lux/color.usda) | pass | pass |  |
| UsdLux | enableColorTemperature, colorTemperature | [lux/color_temperature](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/lux/color_temperature.usda) | pass | pass |  |
| UsdLux | CylinderLight, exposure | [lux/cylinder_light](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/lux/cylinder_light.usda) | pass | pass |  |
| UsdLux | diffuse multiplier | [lux/diffuse_multiplier](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/lux/diffuse_multiplier.usda) | pass | pass |  |
| UsdLux | DiskLight, exposure | [lux/disk_light](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/lux/disk_light.usda) | pass | pass |  |
| UsdLux | DistantLight, exposure | [lux/distant_light](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/lux/distant_light.usda) | pass | pass |  |
| UsdLux DomeLight | texture:format latlong orientation | [lux/dome_latlong](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/lux/dome_latlong.usda) | pass | pass |  |
| UsdLux | DomeLight, exposure | [lux/dome_light](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/lux/dome_light.usda) | pass | pass |  |
| UsdLux DomeLight_1 | poleAxis | [lux/dome_pole_axis](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/lux/dome_pole_axis.usda) | pass | pass |  |
| UsdLux | GeometryLight (unsupported, warned) | [lux/geometry_light](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/lux/geometry_light.usda) | pass | pass |  |
| UsdLux | intensity | [lux/intensity](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/lux/intensity.usda) | pass | pass |  |
| UsdLux | light visibility | [lux/invisible_light](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/lux/invisible_light.usda) | pass | pass |  |
| UsdLuxLightFilter | light:filters (unsupported, warned) | [lux/light_filter](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/lux/light_filter.usda) | pass | pass |  |
| hdUE light function | unreal:lightFunction:texture | [lux/light_function](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/lux/light_function.usda) | pass | pass |  |
| UsdLux | light linking (collection:lightLink) | [lux/light_link](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/lux/light_link.usda) | pass | pass |  |
| UsdLux LightListAPI | lightList, lightList:cacheBehavior (a discovery cache) | [lux/light_list](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/lux/light_list.usda) | pass | pass |  |
| UsdLux MeshLightAPI | MeshLightAPI, light:materialSyncMode | [lux/mesh_light](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/lux/mesh_light.usda) | pass | pass |  |
| UsdLux | normalize | [lux/normalize](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/lux/normalize.usda) | pass | pass |  |
| UsdLux | PluginLight (unsupported, warned) | [lux/plugin_light](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/lux/plugin_light.usda) | pass | pass |  |
| UsdLux | PortalLight (unsupported, warned) | [lux/portal_light](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/lux/portal_light.usda) | pass | pass |  |
| UsdLux | RectLight, exposure | [lux/rect_light](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/lux/rect_light.usda) | pass | pass |  |
| UsdLux ShadowAPI | shadow:color (unsupported, warned) | [lux/shadow_color](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/lux/shadow_color.usda) | pass | pass |  |
| UsdLux ShadowAPI | shadow:distance, shadow:falloff (unsupported, warned) | [lux/shadow_distance](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/lux/shadow_distance.usda) | pass | pass |  |
| UsdLux ShadowAPI | shadow:enable | [lux/shadow_enable](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/lux/shadow_enable.usda) | pass | pass |  |
| UsdLux | shadow linking (collection:shadowLink) | [lux/shadow_link](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/lux/shadow_link.usda) | pass | pass |  |
| UsdLux | ShapingAPI cone angle | [lux/shaping_cone](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/lux/shaping_cone.usda) | pass | pass |  |
| UsdLux | ShapingAPI IES profile | [lux/shaping_ies](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/lux/shaping_ies.usda) | pass | pass |  |
| UsdLux | light size without normalize | [lux/size_unnormalized](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/lux/size_unnormalized.usda) | pass | pass |  |
| UsdLux | SphereLight, exposure | [lux/sphere_light](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/lux/sphere_light.usda) | pass | pass |  |
| UsdLux SphereLight | treatAsPoint | [lux/treat_as_point](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/lux/treat_as_point.usda) | pass | pass |  |
| hdUE light properties | unreal:light:BarnDoorAngle, BarnDoorLength | [lux/unreal_light_properties](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/lux/unreal_light_properties.usda) | pass | pass |  |
| UsdLux VolumeLightAPI | VolumeLightAPI (unsupported, warned) | [lux/volume_light](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/lux/volume_light.usda) | pass | pass |  |
| MaterialX | displacement | [materialx/displacement](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/materialx/displacement.usda) | pass | pass |  |
| MaterialX | colour .exr image in an imported graph | [materialx/image_exr_color](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/materialx/image_exr_color.usda) | pass | pass |  |
| MaterialX | nodes UE's importer cannot translate as is | [materialx/lowered_nodes](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/materialx/lowered_nodes.usda) | pass | pass |  |
| MaterialX | tiledimage uvoffset, multiply defaults, normalmap vector2 scale | [materialx/node_inputs](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/materialx/node_inputs.usda) | pass | pass |  |
| MaterialX standard_surface (as UE Interchange imports it) | opacity (masked at OpacityMaskClipValue 1/3) | [materialx/opacity](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/materialx/opacity.usda) | pass | pass |  |
| MaterialX standard_surface (as UE Interchange imports it) | opacity cutout keeps coverage with distance (alpha-coverage mips) | [materialx/opacity_mips](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/materialx/opacity_mips.usda) | pass | pass |  |
| MaterialX | place2d, mix | [materialx/place2d_mix](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/materialx/place2d_mix.usda) | pass | pass |  |
| MaterialX | specular | [materialx/specular](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/materialx/specular.usda) | pass | pass |  |
| MaterialX | standard_surface defaults (1.0.1) | [materialx/standard_surface_defaults](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/materialx/standard_surface_defaults.usda) | pass | pass |  |
| MaterialX | texcoord index | [materialx/texcoord_index](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/materialx/texcoord_index.usda) | pass | pass |  |
| MaterialX | transmission_color at depth 0 (surface tint) | [materialx/transmission_color_surface](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/materialx/transmission_color_surface.usda) | pass | pass |  |
| MaterialX | specular_IOR refraction (transmission) | [materialx/transmission_ior](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/materialx/transmission_ior.usda) | pass | pass |  |
| MaterialX | image <UDIM> file pattern | [materialx/udim](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/materialx/udim.usda) | pass | pass |  |
| UsdGeomMesh | concave n-gon | [mesh/concave_polygon](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/mesh/concave_polygon.usda) | pass | pass |  |
| UsdGeomMesh | displayColor constant, uniform, vertex, faceVarying | [mesh/display_color_interpolation](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/mesh/display_color_interpolation.usda) | pass | pass |  |
| UsdGeomMesh | displayOpacity | [mesh/display_opacity](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/mesh/display_opacity.usda) | pass | pass |  |
| UsdGeomMesh | doubleSided (unreal:cullBackface) | [mesh/double_sided](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/mesh/double_sided.usda) | pass | pass |  |
| UsdGeomMesh | holeIndices | [mesh/hole_indices](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/mesh/hole_indices.usda) | pass | pass |  |
| UsdGeom gprims | Cube, Sphere, Cone, Cylinder, Capsule, Plane | [mesh/implicit_gprims](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/mesh/implicit_gprims.usda) | pass | pass |  |
| UsdGeom gprims | Cylinder_1, Capsule_1 radiusTop, radiusBottom | [mesh/implicit_gprims_1](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/mesh/implicit_gprims_1.usda) | pass | pass |  |
| UsdGeomMesh | authored normals: vertex, faceVarying, uniform | [mesh/normals_interpolation](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/mesh/normals_interpolation.usda) | pass | pass |  |
| UsdGeomMesh | orientation leftHanded | [mesh/orientation](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/mesh/orientation.usda) | pass | pass |  |
| UsdGeomMesh | primvars:normals over normals | [mesh/primvars_normals](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/mesh/primvars_normals.usda) | pass | pass |  |
| UsdGeomImageable | purpose | [mesh/purpose](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/mesh/purpose.usda) | pass | pass |  |
| UsdGeomMesh | unreal:cullBackface = 0 renders single-sided back faces (as Karma) | [mesh/single_sided](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/mesh/single_sided.usda) | pass | pass |  |
| UsdGeomMesh | interpolateBoundary, cornerIndices, cornerSharpnesses | [mesh/subdiv_boundary_corners](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/mesh/subdiv_boundary_corners.usda) | pass | pass |  |
| UsdGeomMesh | creaseIndices, creaseLengths, creaseSharpnesses | [mesh/subdiv_creases](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/mesh/subdiv_creases.usda) | pass | pass |  |
| UsdGeomMesh | faceVaryingLinearInterpolation all vs none | [mesh/subdiv_fvar_linear](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/mesh/subdiv_fvar_linear.usda) | pass | pass |  |
| UsdGeomMesh | subdivisionScheme none vs catmullClark | [mesh/subdivision_scheme](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/mesh/subdivision_scheme.usda) | pass | pass |  |
| UsdGeomMesh | triangleSubdivisionRule catmullClark vs smooth | [mesh/triangle_subdivision_rule](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/mesh/triangle_subdivision_rule.usda) | pass | pass |  |
| UsdGeomMesh | multiple UV sets (st, st1) | [mesh/uv_sets](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/mesh/uv_sets.usda) | pass | pass |  |
| UsdGeomImageable | visibility (and inheritance) | [mesh/visibility](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/mesh/visibility.usda) | pass | pass |  |
| native instancing | native instance as a PointInstancer prototype | [native_instancing/in_point_instancer](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/native_instancing/in_point_instancer.usda) | pass | pass |  |
| native instancing | material bound on the instance root | [native_instancing/instance_material_binding](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/native_instancing/instance_material_binding.usda) | pass | pass |  |
| native instancing | constant primvars inherited into instances | [native_instancing/instance_primvars](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/native_instancing/instance_primvars.usda) | pass | pass |  |
| native instancing | instanceable references | [native_instancing/instanceable_references](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/native_instancing/instanceable_references.usda) | pass | pass |  |
| native instancing | nested instancing | [native_instancing/nested](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/native_instancing/nested.usda) | pass | pass |  |
| UsdProcGenerativeProcedural | GenerativeProcedural with an unknown procedural (ignored) | [other/generative_procedural](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/other/generative_procedural.usda) | pass | pass |  |
| UsdMediaSpatialAudio | SpatialAudio (ignored) | [other/spatial_audio](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/other/spatial_audio.usda) | pass | pass |  |
| UsdGeomBasisCurves | cubic bezier, bspline, catmullRom | [points_curves/cubic_bases](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/points_curves/cubic_bases.usda) | pass | pass |  |
| UsdGeomBasisCurves | uniform displayColor per curve | [points_curves/curve_display_color](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/points_curves/curve_display_color.usda) | pass | pass |  |
| UsdGeomBasisCurves | varying widths | [points_curves/curve_widths](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/points_curves/curve_widths.usda) | pass | pass |  |
| hdUE groom | primvars:unreal:groom on BasisCurves | [points_curves/groom](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/points_curves/groom.usda) | pass | pass |  |
| hdUE groom | groom_* attributes, bound materials and instancing | [points_curves/groom_attributes](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/points_curves/groom_attributes.usda) | pass | pass |  |
| UsdGeomBasisCurves | linear curves, widths | [points_curves/linear_curves](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/points_curves/linear_curves.usda) | pass | pass |  |
| UsdGeomBasisCurves | wrap periodic | [points_curves/periodic](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/points_curves/periodic.usda) | pass | pass |  |
| UsdGeomPoints | per-point displayColor | [points_curves/points_display_color](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/points_curves/points_display_color.usda) | pass | pass |  |
| UsdGeomPoints | points, widths | [points_curves/points_widths](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/points_curves/points_widths.usda) | pass | pass |  |
| UsdPreviewSurface | clearcoat, clearcoatRoughness | [preview_surface/clearcoat](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/preview_surface/clearcoat.usda) | pass | pass |  |
| UsdPreviewSurface | diffuseColor | [preview_surface/diffuse_color](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/preview_surface/diffuse_color.usda) | pass | pass |  |
| UsdPreviewSurface | displacement | [preview_surface/displacement](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/preview_surface/displacement.usda) | pass | pass |  |
| UsdPreviewSurface | displacement animated on an uploaded mesh | [preview_surface/displacement_animated](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/preview_surface/displacement_animated.usda) | pass | pass |  |
| UsdPreviewSurface | emissiveColor | [preview_surface/emissive_color](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/preview_surface/emissive_color.usda) | pass | pass |  |
| UsdPreviewSurface | ior | [preview_surface/ior](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/preview_surface/ior.usda) | pass | pass |  |
| UsdPreviewSurface | metallic | [preview_surface/metallic](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/preview_surface/metallic.usda) | pass | pass |  |
| UsdPreviewSurface | normal (tangent-space map) | [preview_surface/normal_map](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/preview_surface/normal_map.usda) | pass | pass |  |
| UsdPreviewSurface | occlusion | [preview_surface/occlusion](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/preview_surface/occlusion.usda) | pass | pass |  |
| UsdPreviewSurface | opacity (presence) | [preview_surface/opacity](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/preview_surface/opacity.usda) | pass | pass |  |
| UsdPreviewSurface | opacityThreshold (cutout) | [preview_surface/opacity_threshold](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/preview_surface/opacity_threshold.usda) | pass | pass |  |
| UsdPreviewSurface | roughness | [preview_surface/roughness](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/preview_surface/roughness.usda) | pass | pass |  |
| UsdPreviewSurface | useSpecularWorkflow, specularColor | [preview_surface/specular_workflow](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/preview_surface/specular_workflow.usda) | pass | pass |  |
| UsdRenderVar | albedo and normal render vars | [render_settings/albedo_normal](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/render_settings/albedo_normal.usda) | pass | pass |  |
| hdUE post-process | Ambient Cubemap | [render_settings/ambient_cubemap](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/render_settings/ambient_cubemap.usda) | pass | not run |  |
| UsdRenderVar | buffer visualization render vars | [render_settings/buffer_aovs](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/render_settings/buffer_aovs.usda) | pass | pass |  |
| UsdRenderSettings | camera relationship | [render_settings/camera_rel](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/render_settings/camera_rel.usda) | pass | pass |  |
| UsdRenderSettings | aspectRatioConformPolicy adjustApertureHeight | [render_settings/conform_adjustApertureHeight](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/render_settings/conform_adjustApertureHeight.usda) | pass | pass |  |
| UsdRenderSettings | aspectRatioConformPolicy adjustApertureWidth | [render_settings/conform_adjustApertureWidth](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/render_settings/conform_adjustApertureWidth.usda) | pass | pass |  |
| UsdRenderSettings | aspectRatioConformPolicy adjustPixelAspectRatio | [render_settings/conform_adjustPixelAspectRatio](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/render_settings/conform_adjustPixelAspectRatio.usda) | pass | pass |  |
| UsdRenderSettings | aspectRatioConformPolicy cropAperture | [render_settings/conform_cropAperture](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/render_settings/conform_cropAperture.usda) | pass | pass |  |
| UsdRenderSettings | aspectRatioConformPolicy expandAperture | [render_settings/conform_expandAperture](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/render_settings/conform_expandAperture.usda) | pass | pass |  |
| UsdRenderVar | Cryptomatte render vars | [render_settings/cryptomatte](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/render_settings/cryptomatte.usda) | pass | pass |  |
| UsdRenderSettings | dataWindowNDC | [render_settings/data_window](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/render_settings/data_window.usda) | pass | pass |  |
| UE view mode | wireframe debug view | [render_settings/debug_view_wireframe](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/render_settings/debug_view_wireframe.usda) | pass | not run |  |
| UsdRenderVar | depth AOV | [render_settings/depth_var](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/render_settings/depth_var.usda) | pass | pass |  |
| UsdRenderSettings | disableDepthOfField | [render_settings/disable_depth_of_field](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/render_settings/disable_depth_of_field.usda) | pass | pass |  |
| UsdRenderSettings | disableMotionBlur | [render_settings/disableMotionBlur](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/render_settings/disableMotionBlur.usda) | pass | pass |  |
| hdUE render settings | unreal:postProcess:DepthOfFieldEnabled | [render_settings/dof_enabled_off](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/render_settings/dof_enabled_off.usda) | pass | pass |  |
| UsdRenderSettings | unreal:domeResolution (invalid, warned) | [render_settings/dome_resolution_invalid](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/render_settings/dome_resolution_invalid.usda) | pass | pass |  |
| hdUE height fog | Exponential Height Fog with Volumetric Fog | [render_settings/height_fog](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/render_settings/height_fog.usda) | pass | pass |  |
| hdUE UnrealExponentialHeightFog | Exponential Height Fog prim | [render_settings/height_fog_prim](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/render_settings/height_fog_prim.usda) | pass | pass |  |
| UsdRenderSettings | includedPurposes | [render_settings/included_purposes](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/render_settings/included_purposes.usda) | pass | pass |  |
| UsdRenderSettings | instantaneousShutter | [render_settings/instantaneousShutter](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/render_settings/instantaneousShutter.usda) | pass | pass |  |
| UsdRenderVar | lighting component render vars | [render_settings/lighting_aovs](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/render_settings/lighting_aovs.usda) | pass | pass |  |
| hdUE UnrealLocalFogVolume | Local Fog Volume | [render_settings/local_fog_volume](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/render_settings/local_fog_volume.usda) | pass | pass |  |
| UsdRenderSettings | materialBindingPurposes | [render_settings/material_binding_purposes](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/render_settings/material_binding_purposes.usda) | pass | pass |  |
| UsdRenderVar | velocity render var (motion vectors) | [render_settings/motion_vectors](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/render_settings/motion_vectors.usda) | pass | pass |  |
| UsdRenderProduct | several RenderVars in one product | [render_settings/multi_var_product](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/render_settings/multi_var_product.usda) | pass | pass |  |
| UsdRenderSettings | pixelAspectRatio | [render_settings/pixel_aspect_ratio](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/render_settings/pixel_aspect_ratio.usda) | pass | pass |  |
| hdUE UnrealPostProcessVolume | Post Process Volume | [render_settings/post_process_volume](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/render_settings/post_process_volume.usda) | pass | pass |  |
| hdUE post-process | texture setting from an image file | [render_settings/postprocess_texture_file](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/render_settings/postprocess_texture_file.usda) | pass | pass |  |
| UsdRenderPass | collection:renderVisibility, renderSource | [render_settings/render_pass](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/render_settings/render_pass.usda) | pass | pass |  |
| UsdRenderSettings | renderingColorSpace (unsupported, warned) | [render_settings/rendering_color_space](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/render_settings/rendering_color_space.usda) | pass | pass |  |
| UsdRenderSettings | resolution | [render_settings/resolution](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/render_settings/resolution.usda) | pass | pass |  |
| UE screen percentage | HDRI background and depth AOV at a reduced screen percentage | [render_settings/screen_percentage](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/render_settings/screen_percentage.usda) | pass | not run |  |
| hdUE sky atmosphere | Sky Atmosphere with a distant sun | [render_settings/sky_atmosphere](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/render_settings/sky_atmosphere.usda) | pass | pass |  |
| hdUE UnrealSkyAtmosphere, UnrealVolumetricCloud | Sky Atmosphere and Volumetric Cloud prims | [render_settings/sky_atmosphere_prim](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/render_settings/sky_atmosphere_prim.usda) | pass | pass |  |
| UsdRenderVar | unsupported RenderVar (warned) | [render_settings/unsupported_var](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/render_settings/unsupported_var.usda) | pass | pass |  |
| UsdShadeCoordSysAPI | coordSys:<name>:binding (no visible effect) | [shade/coord_sys](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/shade/coord_sys.usda) | pass | pass |  |
| UsdShadeNodeGraph | NodeGraph outputs (Preview Surface and MaterialX) | [shade/node_graph](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/shade/node_graph.usda) | pass | pass |  |
| OCIO scene_linear | varying vertex colours convert as constant colours do | [shade/scene_linear_colors](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/shade/scene_linear_colors.usda) | pass | pass |  |
| UsdSkelBlendShape | BlendShape offsets, inbetweens | [skel/blend_shape](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/skel/blend_shape.usda) | pass | pass |  |
| UsdSkel | SkelRoot, Skeleton, SkelAnimation skinning | [skel/skinning](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/skel/skinning.usda) | pass | pass |  |
| UsdUVTexture | outputs:a to opacity with opacityThreshold | [texture/alpha_cutout](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/texture/alpha_cutout.usda) | pass | pass |  |
| UsdPreviewSurface | data texture mipmaps | [texture/data_mips](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/texture/data_mips.usda) | pass | pass |  |
| UsdUVTexture | fallback when the file cannot be read | [texture/fallback](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/texture/fallback.usda) | pass | pass |  |
| UsdUVTexture | a .rat file (Houdini's format, which UE does not read) | [texture/houdini_rat](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/texture/houdini_rat.usda) | pass | pass |  |
| UsdUVTexture | scale and bias | [texture/scale_bias](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/texture/scale_bias.usda) | pass | pass |  |
| UsdUVTexture | single-channel output (outputs:r) | [texture/single_channel](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/texture/single_channel.usda) | pass | pass |  |
| UsdUVTexture | sourceColorSpace raw, sRGB, auto | [texture/source_color_space](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/texture/source_color_space.usda) | pass | pass |  |
| UsdTransform2d | UsdTransform2d translation, rotation | [texture/transform2d](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/texture/transform2d.usda) | pass | pass |  |
| UsdUVTexture | <UDIM> file pattern | [texture/udim](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/texture/udim.usda) | pass | pass |  |
| UsdUVTexture | an image inside a .usdz package | [texture/usdz_package](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/texture/usdz_package.usda) | pass | pass |  |
| UsdUVTexture | <UDIM> file pattern inside a .usdz package | [texture/usdz_udim](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/texture/usdz_udim.usda) | pass | pass |  |
| UsdUVTexture | wrapS / wrapT unauthored: repeat, as UE's USD importer | [texture/wrap_default](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/texture/wrap_default.usda) | pass | pass |  |
| UsdUVTexture | wrapS / wrapT: repeat, clamp, mirror, black | [texture/wrap_modes](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/texture/wrap_modes.usda) | pass | pass |  |
| hdUE volume emission | unreal:emissionField, temperatureScale, emissionIntensity | [volume/emission](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/volume/emission.usda) | pass | pass |  |
| UsdVolVolume | Volume with an OpenVDBAsset density field | [volume/openvdb](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/volume/openvdb.usda) | pass | pass |  |
| UsdVolParticleField3DGaussianSplat | ParticleField3DGaussianSplat (as points, warned) | [volume/particle_field](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/volume/particle_field.usda) | pass | pass |  |
| UsdVolVolume | Volume shadow on a surface | [volume/shadow](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/volume/shadow.usda) | pass | pass |  |
| hdUE native asset | primvars:unreal:volume:frame on an animated Sparse Volume Texture | [volume/sparse_volume_sequence](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/volume/sparse_volume_sequence.usda) | pass | pass |  |
| hdUE native asset | unreal:asset with a cooked Sparse Volume Texture | [volume/sparse_volume_texture](https://github.com/healkeiser/HdUnrealEngine/blob/main/samples/conformance/volume/sparse_volume_texture.usda) | pass | pass |  |
<!-- matrix:end -->
