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
maps, the default) and `Stencil`. The stencil path follows OGRE's modulative
stencil shadows: each mesh keeps a CPU-side edge list, the silhouette is found
against the light direction each frame, and the extruded volumes are drawn in
one batch into the stencil buffer with depth-fail counting. A fullscreen pass
then multiplies shadowed pixels by the shadow colour. Stencil shadows fall back
to shadow maps when the framebuffer has no stencil buffer.

## Next steps

1. Frustum culling and transparent-chunk sorting in `RenderScene::renderGL`.
2. Sky stars / celestial bodies (currently only the sky cube is drawn).
3. Move the remaining OGRE-specific scene graph classes out of the render path.
4. Add a GLES2/GLES3 backend for handheld and older-console ports.
5. Add a Vulkan backend behind the same `Renderer` interface.
