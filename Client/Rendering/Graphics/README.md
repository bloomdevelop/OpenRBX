# RBX Graphics

This module is the new, backend-independent renderer for OpenRBX. It is being
introduced alongside the legacy G3D and OGRE renderers so the client can switch
between them while the port is in progress.

## Layers

- `rbxgraphics/GraphicsTypes.h` - backend-neutral math, materials, meshes and
  camera/light data.
- `rbxgraphics/Renderer.h` - the graphics device interface. Scene code only
  talks to this interface.
- `GLRenderer.cpp`, `GLContext.cpp`, `GLFunctions.cpp` - the first backend,
  OpenGL (compatibility profile, GLSL 1.20 so it runs on old hardware as well as
  current drivers).
- `AdornGL.cpp` - the 2D/3D adornment bridge used by the engine's existing
  `Adorn` interface.

A Vulkan or GLES backend can implement `Renderer` later without changing the
scene code. The interface deliberately avoids exposing OpenGL handles.

## Current integration

The renderer is selectable in the client's rendering settings as
`OpenGL (new renderer)`. The legacy OGRE path remains the default until the new
backend reaches feature parity.

The first integration reuses the engine's existing scene/chunk and mesh
generation code in `RenderLibNew`:

- `RenderNew::Mesh::Level::getGLMesh()` converts the generated geometry into a
  `Graphics::Mesh`.
- `RenderNew::TextureProxy::resolveGL()` and `MaterialFactory` create GL
  textures, including the color-shaded mega texture used by bricks.
- `RenderNew::RenderScene::renderGL()` submits the chunks.
- `RBX::ViewNew::View` handles the GL sky box and lighting.
- `RBX::AdornGL` renders the 2D GUI (including the bitmap font) and basic 3D
  adornments.

## Shadows

`RenderSettings.ShadowTechnique` switches between `Shadow Map` (cascaded depth
maps, the default) and `Stencil (experimental)`. The stencil path is marked
experimental on the new renderer: it still has bugs that do not occur in shadow
map mode, so prefer `Shadow Map` unless you are testing it. It follows OGRE's
modulative stencil shadows: each mesh keeps a CPU-side edge list, the silhouette
is found against the light direction each frame, and the extruded volumes are
drawn in one batch into the stencil buffer with depth-fail counting. The
opaque pass emits direct sunlight only, a fullscreen pass multiplies shadowed
pixels by the shadow colour, then an ambient-only additive pass restores
ambient light unmodulated. That keeps a translucent part's tinted shadow as
`ambient + direct × transmission`, matching shadow-map mode, instead of
multiplying the ambient term too and making the shadow almost black. Stencil
shadows fall back to shadow maps when the framebuffer has no stencil buffer.

Translucent parts cast **coloured shadows**. The tint is per-chunk
(`Chunk::shadowTint()`), not per-material: mega-texture materials are shared
between differently coloured parts, so a material-level tint would reuse the
first part's colour for every brick. `RenderScene::renderGL` turns each part's
colour and transparency into a `Graphics::Material::shadowColor`: the rgb
channels are the light transmitted by the part (colour × transparency), and a
nonzero alpha marks it as a tinted caster. Shadow maps use the colour-buffer
method (Filion & McNaughton 2008, as surveyed by McGuire & Enderton 2011):
transmittance is stored in an RGBA attachment beside the depth atlas, so
receivers tint direct sunlight instead of just darkening it; overlapping
casters multiply their tints. A nearest-translucent-depth atlas gates the tint
so panes behind a receiver do not leak colour onto it. Stencil mode handles
constant-tint casters in separate volume/modulate passes per tint group (the
per-caster separation of Hasselgren & Åkenine-Möller 2007 / Kim et al. 2008),
keeping the original grey for opaque casters. Fully invisible parts cast
nothing. References: McGuire & Enderton, "Colored Stochastic Shadow Maps",
I3D 2011; Dachsbacher & Stamminger, "Translucent Shadow Maps", EGSR 2003;
Sintorn et al., "An Efficient Alias-free Shadow Algorithm ... using
per-triangle Shadow Volumes", 2011.

## Local lights

Part-local `PointLight`, `SpotLight` and `SurfaceLight` instances are
collected per frame by `ViewNew` into `Graphics::Light::localLights`
(backend-neutral `LocalLight` values) from their parent part's CFrame and
size. Every light takes `Color`/`Brightness`/`Enabled` from the base `Light`
class plus a per-light **`Shadows`** option (default on): `Shadows = false`
keeps the illumination but makes the light cast no shadow in either mode,
which is the cheap option for most decorative lights. `Range` (studs, 0 =
off) attenuates smoothly to zero; `Angle` on spot/surface lights is the full
cone angle in degrees. A `SpotLight` shines out of its part's Front face; a
`SurfaceLight` shines out of its chosen `Face`, shaded from the closest point
on that face's rectangle inside a cone around the face normal. At most
`kMaxLocalLights` (8) local lights are shaded.

Both shadow techniques support them:

- **Shadow maps**: the four shadow-casting lights nearest the camera get a
  slot (`kMaxLocalShadowLights`). Spot/surface lights render one perspective
  depth map (half the sun's resolution, clamped to 1024) from the light
  position; point lights render a cube map per face (`perspectiveSize / 2`
  per face) storing distance/range in the red channel, since GLSL 1.20 has
  no cube depth-compare sampler. Translucent casters tint local light the
  same way they tint the sun (colour attachment multiplied per caster, tint
  gated by a nearest-translucent-depth attachment). Shadow-casting lights
  beyond the four slots are shaded unshadowed.
- **Stencil**: shadow-casting lights are deferred out of the main pass
  (their shader shadow mode is -1). After the opaque pass the sun's stencil
  pass runs as before, then each local light builds radial shadow volumes
  from its position (silhouettes tested per triangle against the light
  point, extruded to 1.5x range with a closing far cap of back-facing
  triangles) and redraws the opaque scene additively with only that light
  enabled (`u_localLightOnlyIndex`), gated to stencil == 0 (lit) pixels. A
  light with no casters in range is drawn unshadowed everywhere. Stencil
  volumes treat translucent casters as opaque blockers - there is no
  per-pixel transmittance in a volume. When no stencil buffer is available
  the renderer falls back to shadow maps for the sun and the local lights
  alike.

The legacy OGRE path approximates the same lights with OGRE point/spot
lights (surface lights as spots at their face centre) under its stencil
technique, respecting the same per-light `Shadows` option.

## Next steps

1. Frustum culling and transparent-chunk sorting in `RenderScene::renderGL`.
2. Sky stars / celestial bodies (currently only the sky cube is drawn).
3. Move the remaining OGRE-specific scene graph classes out of the render path.
4. Add a GLES2/GLES3 backend for handheld and older-console ports.
5. Add a Vulkan backend behind the same `Renderer` interface.
