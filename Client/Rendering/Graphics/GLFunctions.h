#ifndef RBXGRAPHICS_GLFUNCTIONS_H
#define RBXGRAPHICS_GLFUNCTIONS_H

#include "GLTypes.h"

/**
 Minimal OpenGL function loader.

 The system gl.h only declares OpenGL 1.1. Everything newer is resolved at
 runtime so the renderer works on Windows (where opengl32.dll exports only
 GL 1.1) as well as on Linux.
 */
namespace RBX::Graphics::GL {

#define RBX_GL_FUNCTIONS(X)                                                                                            \
	X(PFNGLACTIVETEXTUREPROC, ActiveTexture)                                                                           \
	X(PFNGLATTACHSHADERPROC, AttachShader)                                                                             \
	X(PFNGLBINDATTRIBLOCATIONPROC, BindAttribLocation)                                                                 \
	X(PFNGLBINDBUFFERPROC, BindBuffer)                                                                                 \
	X(PFNGLBUFFERDATAPROC, BufferData)                                                                                 \
	X(PFNGLCOMPILESHADERPROC, CompileShader)                                                                           \
	X(PFNGLCREATEPROGRAMPROC, CreateProgram)                                                                           \
	X(PFNGLCREATESHADERPROC, CreateShader)                                                                             \
	X(PFNGLDELETEBUFFERSPROC, DeleteBuffers)                                                                           \
	X(PFNGLDELETEPROGRAMPROC, DeleteProgram)                                                                           \
	X(PFNGLDELETESHADERPROC, DeleteShader)                                                                             \
	X(PFNGLDISABLEVERTEXATTRIBARRAYPROC, DisableVertexAttribArray)                                                     \
	X(PFNGLENABLEVERTEXATTRIBARRAYPROC, EnableVertexAttribArray)                                                       \
	X(PFNGLGENBUFFERSPROC, GenBuffers)                                                                                 \
	X(PFNGLGETPROGRAMINFOLOGPROC, GetProgramInfoLog)                                                                   \
	X(PFNGLGETPROGRAMIVPROC, GetProgramiv)                                                                             \
	X(PFNGLGETSHADERINFOLOGPROC, GetShaderInfoLog)                                                                     \
	X(PFNGLGETSHADERIVPROC, GetShaderiv)                                                                               \
	X(PFNGLGETUNIFORMLOCATIONPROC, GetUniformLocation)                                                                 \
	X(PFNGLLINKPROGRAMPROC, LinkProgram)                                                                               \
	X(PFNGLSHADERSOURCEPROC, ShaderSource)                                                                             \
	X(PFNGLUNIFORM1FPROC, Uniform1f)                                                                                   \
	X(PFNGLUNIFORM2FPROC, Uniform2f)                                                                                   \
	X(PFNGLUNIFORM1IPROC, Uniform1i)                                                                                   \
	X(PFNGLUNIFORM3FPROC, Uniform3f)                                                                                   \
	X(PFNGLUNIFORM4FPROC, Uniform4f)                                                                                   \
	X(PFNGLUNIFORM3FVPROC, Uniform3fv)                                                                                 \
	X(PFNGLUNIFORM4FVPROC, Uniform4fv)                                                                                 \
	X(PFNGLUNIFORMMATRIX4FVPROC, UniformMatrix4fv)                                                                     \
	X(PFNGLUSEPROGRAMPROC, UseProgram)                                                                                 \
	X(PFNGLVERTEXATTRIBPOINTERPROC, VertexAttribPointer)

// Entry points absent from some profiles (notably glDrawBuffer on GLES2).
// Missing pointers stay null; callers degrade gracefully.
#define RBX_GL_GLES_FUNCTIONS(X)                                                                                       \
	X(PFNGLCLEARDEPTHFPROC, ClearDepthf)                                                                               \
	X(PFNGLCLEARDEPTHPROC, ClearDepth)                                                                                 \
	X(PFNGLDRAWBUFFERPROC, DrawBuffer)                                                                                 \
	X(PFNGLGENERATEMIPMAPPROC, GenerateMipmap)                                                                         \
	X(PFNGLREADPIXELSPROC, ReadPixels)                                                                                 \
	X(PFNGLREADBUFFERPROC, ReadBuffer)

#define RBX_GL_DECLARE_OPTIONAL(type, name) extern type name;
RBX_GL_GLES_FUNCTIONS(RBX_GL_DECLARE_OPTIONAL)
#undef RBX_GL_DECLARE_OPTIONAL

#define RBX_GL_DECLARE(type, name) extern type name;
RBX_GL_FUNCTIONS(RBX_GL_DECLARE)
#undef RBX_GL_DECLARE

bool loadFunctions(void* (*getProcAddress)(const char* name));

/** Loads profile-dependent entry points; missing pointers are not fatal. */
bool loadGLESFunctions(void* (*getProcAddress)(const char* name));

/** Overrides the resolution used by lazily loaded extension functions. */
void setPlatformGetProcAddress(void* (*getProcAddress)(const char* name));
void* (*platformGetProcAddress())(const char*);

} // namespace RBX::Graphics::GL

// Use the loaded pointers through the familiar OpenGL names in renderer code.
#define glActiveTexture RBX::Graphics::GL::ActiveTexture
#define glAttachShader RBX::Graphics::GL::AttachShader
#define glBindAttribLocation RBX::Graphics::GL::BindAttribLocation
#define glBindBuffer RBX::Graphics::GL::BindBuffer
#define glBufferData RBX::Graphics::GL::BufferData
#define glCompileShader RBX::Graphics::GL::CompileShader
#define glCreateProgram RBX::Graphics::GL::CreateProgram
#define glCreateShader RBX::Graphics::GL::CreateShader
#define glDeleteBuffers RBX::Graphics::GL::DeleteBuffers
#define glDeleteProgram RBX::Graphics::GL::DeleteProgram
#define glDeleteShader RBX::Graphics::GL::DeleteShader
#define glDisableVertexAttribArray RBX::Graphics::GL::DisableVertexAttribArray
#define glEnableVertexAttribArray RBX::Graphics::GL::EnableVertexAttribArray
#define glGenBuffers RBX::Graphics::GL::GenBuffers
#define glGetProgramInfoLog RBX::Graphics::GL::GetProgramInfoLog
#define glGetProgramiv RBX::Graphics::GL::GetProgramiv
#define glGetShaderInfoLog RBX::Graphics::GL::GetShaderInfoLog
#define glGetShaderiv RBX::Graphics::GL::GetShaderiv
#define glGetUniformLocation RBX::Graphics::GL::GetUniformLocation
#define glLinkProgram RBX::Graphics::GL::LinkProgram
#define glShaderSource RBX::Graphics::GL::ShaderSource
#define glUniform1f RBX::Graphics::GL::Uniform1f
#define glUniform2f RBX::Graphics::GL::Uniform2f
#define glUniform1i RBX::Graphics::GL::Uniform1i
#define glUniform3f RBX::Graphics::GL::Uniform3f
#define glUniform4f RBX::Graphics::GL::Uniform4f
#define glUniform3fv RBX::Graphics::GL::Uniform3fv
#define glUniform4fv RBX::Graphics::GL::Uniform4fv
#define glUniformMatrix4fv RBX::Graphics::GL::UniformMatrix4fv
#define glUseProgram RBX::Graphics::GL::UseProgram
#define glVertexAttribPointer RBX::Graphics::GL::VertexAttribPointer

#endif // RBXGRAPHICS_GLFUNCTIONS_H
