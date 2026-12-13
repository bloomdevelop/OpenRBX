#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "GLFunctions.h"

#include <cstring>

#ifndef _WIN32
#include <GL/glx.h>
#endif

namespace RBX::Graphics::GL {

#define RBX_GL_DEFINE(type, name) type name = nullptr;
RBX_GL_FUNCTIONS(RBX_GL_DEFINE)
#undef RBX_GL_DEFINE

#define RBX_GL_DEFINE_OPTIONAL(type, name) type name = nullptr;
RBX_GL_GLES_FUNCTIONS(RBX_GL_DEFINE_OPTIONAL)
#undef RBX_GL_DEFINE_OPTIONAL

bool loadFunctions(void* (*getProcAddress)(const char* name))
{
	if (!getProcAddress) {
		return false;
	}

	bool ok = true;
#define RBX_GL_LOAD(type, name)                                                                                        \
	name = reinterpret_cast<type>(getProcAddress("gl" #name));                                                         \
	if (!name) {                                                                                                       \
		ok = false;                                                                                                    \
	}
	RBX_GL_FUNCTIONS(RBX_GL_LOAD)
#undef RBX_GL_LOAD
	return ok;
}

bool loadGLESFunctions(void* (*getProcAddress)(const char* name))
{
	if (!getProcAddress) {
		return false;
	}
	ClearDepthf = reinterpret_cast<PFNGLCLEARDEPTHFPROC>(getProcAddress("glClearDepthf"));
	// Desktop GL spells the double-precision entry point without the 'f'.
	ClearDepth = reinterpret_cast<PFNGLCLEARDEPTHPROC>(getProcAddress("glClearDepth"));
	DrawBuffer = reinterpret_cast<PFNGLDRAWBUFFERPROC>(getProcAddress("glDrawBuffer"));
	GenerateMipmap = reinterpret_cast<PFNGLGENERATEMIPMAPPROC>(getProcAddress("glGenerateMipmap"));
	ReadPixels = reinterpret_cast<PFNGLREADPIXELSPROC>(getProcAddress("glReadPixels"));
	ReadBuffer = reinterpret_cast<PFNGLREADBUFFERPROC>(getProcAddress("glReadBuffer"));
	// glGenerateMipmap is optional (callers null-check it); requiring it
	// failed context creation on pre-3.0 desktop GL without the extension.
	return ReadPixels != nullptr;
}

namespace {
void* (*g_getProcAddressOverride)(const char*) = nullptr;
} // namespace

void setPlatformGetProcAddress(void* (*getProcAddress)(const char*) )
{
	g_getProcAddressOverride = getProcAddress;
}

} // namespace RBX::Graphics::GL

#ifdef _WIN32
namespace {

void* windowsGetProcAddress(const char* name)
{
	PROC proc = wglGetProcAddress(name);
	if (proc) {
		return reinterpret_cast<void*>(proc);
	}

	static HMODULE opengl = LoadLibraryA("opengl32.dll");
	if (opengl) {
		return reinterpret_cast<void*>(GetProcAddress(opengl, name));
	}
	return nullptr;
}
} // namespace
#endif

namespace RBX::Graphics::GL {

void* (*platformGetProcAddress())(const char*)
{
	if (g_getProcAddressOverride) {
		return g_getProcAddressOverride;
	}
#ifdef _WIN32
	return &windowsGetProcAddress;
#else
	return [](const char* name) -> void* {
		return reinterpret_cast<void*>(glXGetProcAddressARB(reinterpret_cast<const GLubyte*>(name)));
	};
#endif
}

} // namespace RBX::Graphics::GL
