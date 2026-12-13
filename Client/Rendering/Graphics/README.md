# RBX Graphics

This module is the client's renderer. The legacy OGRE and G3D render paths are
gone: all scene code submits work through the backend-independent
`RBX::Graphics::Renderer` interface. G3D's math, image and utility library
(`graphics3d`) remains because it is part of the data model, physics and
reflection, and GLG3D remains linked only for capability and texture-format
helpers.

## Layers

- `rbxgraphics/GraphicsTypes.h` — backend-neutral math, materials, meshes and
  camera/light data.
- `rbxgraphics/Renderer.h` — the graphics device interface. Scene code only
  talks to this interface; no OpenGL, EGL or Vulkan handle crosses it.
- `GLRenderer.cpp`, `GLContext.cpp`, `GLFunctions.cpp` — desktop OpenGL
  (compatibility profile, GLSL 1.20) and OpenGL ES 2/3 via EGL.
- `Vulkan/VulkanRenderer.cpp`, `Vulkan/VulkanLoader.cpp` — Vulkan backend.
  Vulkan is loaded dynamically, so no Vulkan SDK is needed at link time.
- `RendererFactory.cpp` — backend selection and offscreen renderer creation.
- `AdornGL.cpp` — the 2D/3D adornment bridge used by the engine's existing
  `Adorn` interface.

## Backend selection

`RenderSettings` exposes **OpenGL**, **OpenGL ES 3** and **Vulkan**. Saved
values from the old graphics-mode enum are kept as legacy aliases and resolve
to OpenGL at runtime. `CRobloxWnd` requests the selected backend and falls back
through the other backends if creation fails. Offscreen renderers are used by
the WebService thumbnails and implement `readPixels()` for image output.

Desktop OpenGL uses GLX (X11) or WGL (Windows). OpenGL ES uses EGL window
surfaces, with EGL pbuffers or surfaceless contexts for offscreen work. ES3
keeps the full shader set; ES2 drops depth-compare shadow sampling and falls
back to 16-bit indices and non-instanced draws where extensions are missing.
Vulkan supports X11 (`VK_KHR_xlib_surface`) and Win32
(`VK_KHR_win32_surface`) surfaces; its shaders are committed as SPIR-V blobs.

## Scene integration

- `RenderNew::Mesh::Level::getGLMesh()` converts generated geometry into a
  `Graphics::Mesh`.
- `RenderNew::TextureProxy::resolveGL()` and `MaterialFactory` create textures,
  including the color-shaded mega texture used by bricks.
- `RenderNew::RenderScene::renderGL()` submits chunks. It extracts six frustum
  planes from the view-projection matrix, culls chunk AABBs, and still submits
  off-screen shadow casters with `shadowOnly = true`.
- Transparent chunks are collected, sorted back-to-front by squared distance
  to the camera and drawn after opaque geometry.
- Mesh detail level is chosen from camera distance (one level per 80 studs).
  Geometry changes invalidate every cached LOD level.
- `RBX::ViewNew::View` handles sky boxes, local lights and lighting parameters.
- `RBX::AdornGL` renders the 2D GUI (including the bitmap font) and basic 3D
  adornments.

## Sky and celestial bodies

The renderer draws a sky cube plus sun, sun-rays and moon billboards, and a
deterministic 3000-quad star sphere. `RenderScene` derives sun/moon positions,
sun-ray alpha, moon brightness and star visibility from the active
`LightingParameters`, matching the old `RbxSky` behaviour. `ViewNew` bakes
`ProceduralSky` faces into a cube texture and refreshes it when the sun moves
enough.

## Shadows

`RenderSettings.ShadowTechnique` switches between `Shadow Map` (cascaded depth
maps, the default) and `Stencil (experimental)`. Stencil shadows follow the
old modulative stencil approach: each mesh keeps a CPU-side edge list, the
silhouette is found against the light direction each frame, and extruded
volumes are drawn in one batch into the stencil buffer with depth-fail
counting. The stencil path's depth-fail counting leaks along volume walls
that intersect receivers — on studded brick geometry that is thousands of
small prisms, so floors and walls pick up long scratch/streak artifacts and
local lights inside their own part are over-shadowed. The OpenGL renderer
therefore currently routes the Stencil technique to shadow maps (with a
one-time warning) until the volume path is fixed; the stencil code is kept
for experimentation.

Translucent parts cast **colored shadows**. The tint is per chunk
(`Chunk::shadowTint()`), not per material: mega-texture materials are shared
between differently coloured parts, so a material-level tint would reuse the
first part's colour for every brick. `RenderScene::renderGL` turns each part's
colour and transparency into `Graphics::Material::shadowColor`: rgb channels
are the transmitted light (colour × transparency), and nonzero alpha marks a
tinted caster. Shadow maps use the colour-buffer method (Filion & McNaughton
2008, surveyed by McGuire & Enderton 2011): transmittance lives in an RGBA
attachment beside the depth atlas, receivers tint direct sunlight, and
overlapping casters multiply their tints. A nearest-translucent-depth atlas
gates the tint so panes behind a receiver do not leak colour onto it. Stencil
mode groups constant tints into separate volume/modulate passes. Fully
invisible parts cast nothing.

## Local lights

Part-local `PointLight`, `SpotLight` and `SurfaceLight` instances are collected
per frame by `ViewNew` into `Graphics::Light::localLights` from their parent
part's CFrame and size. Every light takes `Color`/`Brightness`/`Enabled` plus
a per-light `Shadows` option (default on): `Shadows = false` keeps the
illumination but makes the light cast no shadow. `Range` (studs, 0 = off)
attenuates smoothly to zero; `Angle` on spot/surface lights is the full cone
angle in degrees. A `SpotLight` shines out of its part's Front face; a
`SurfaceLight` shines out of its chosen `Face`, shaded from the closest point
on that face's rectangle inside a cone around the face normal. At most
`kMaxLocalLights` (8) local lights are shaded.

Shadow maps give the four shadow-casting lights nearest the camera a slot
(`kMaxLocalShadowLights`). Spot/surface lights render one perspective depth
map; point lights render a cube map per face storing distance/range in red,
since GLSL 1.20 has no cube depth-compare sampler. Stencil mode defers
shadow-casting local lights, builds radial shadow volumes from the light
position and redraws the opaque scene additively, gated to lit pixels.
Translucent casters are opaque blockers in stencil mode.

## Remaining differences

- OpenGL ignores MSAA `samples` requests at attach: 3D renders into a
  single-sample (possibly downscaled) scene FBO resolved by blit, and the
  2D pass needs no AA at native resolution.
- Vulkan uses a single directional shadow map (one cascade) with PCF/bias;
  local lights are lit but unshadowed. It has no translucent transmittance
  (coloured-shadow) parity, no stencil-shadow volumes, no MSAA (it ignores
  `samples`), and no post effects.
- GLES2 falls back to unshadowed lighting when depth textures are unavailable.
- Sorting is per chunk, not per triangle.
- GLES and Vulkan backends are selected through settings but should be
  validated per driver; OpenGL remains the default fallback.

The Vulkan shader sources and their SPIR-V generation script are committed in
`shaders/vulkan/`; the resulting blobs are compiled into the backend, so no
shader compiler is needed at build time.

## Post effects

`GLRenderer::setPostEffects(toneMapping, depthBlur)` exposes the legacy tone
map and depth-aware blur. Both are off by default, matching the previous
render paths, and are driven from `RenderNew::EffectSettings`. GLES2 disables
the blur because depth textures are not portable there.

