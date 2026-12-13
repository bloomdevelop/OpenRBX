#include "GLContext.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#endif

// EGLNativeWindowType is HWND on Windows and X11 Window on Linux; including
// the platform headers first lets eglplatform.h pick the right typedef.
#include "GLFunctions.h"

#include <EGL/egl.h>

namespace RBX::Graphics {

namespace {

// X11 passes window dimensions as 16-bit values; keep both backends in range.
constexpr int maxContextDimension = 32767;

int clampDimension(int size)
{
	return std::clamp(size, 1, maxContextDimension);
}

const char* eglError(EGLint error)
{
	switch (error) {
	case EGL_BAD_CONFIG:
		return "invalid EGL config";
	case EGL_BAD_ALLOC:
		return "EGL allocation failed";
	case EGL_BAD_MATCH:
		return "incompatible EGL config";
	case EGL_BAD_DISPLAY:
		return "invalid EGL display";
	case EGL_NOT_INITIALIZED:
		return "EGL display not initialised";
	default:
		return "unknown EGL error";
	}
}

bool eglHasExtension(EGLDisplay display, const char* name)
{
	const char* extensions = eglQueryString(display, EGL_EXTENSIONS);
	if (!extensions) {
		return false;
	}
	const std::string all(extensions);
	std::string needle(name);
	std::size_t position = 0;
	while ((position = all.find(needle, position)) != std::string::npos) {
		const bool start = position == 0 || all[position - 1] == ' ';
		const std::size_t end = position + needle.size();
		if (start && (end == all.size() || all[end] == ' ')) {
			return true;
		}
		position = end;
	}
	return false;
}

// Entry points are resolved through EGL, even on Windows where wglGetProcAddress
// would only know about the WGL context.
void useEGLProcAddresses()
{
	GL::setPlatformGetProcAddress([](const char* name) -> void* {
		return reinterpret_cast<void*>(eglGetProcAddress(name));
	});
}

struct EGLChoice
{
	EGLConfig config = nullptr;
	int samples = 0;
	GLContextApi api = GLContextApi::GLES2;
};

bool chooseEGLConfig(EGLDisplay display, GLContextApi requested, int samples, bool offscreen, EGLChoice& choice)
{
	std::vector<EGLint> renderableTypes;
	if (requested == GLContextApi::Desktop) {
		// Desktop GL offscreen thumbnails use the same EGL pbuffer path on
		// drivers (Mesa) that advertise an EGL_OPENGL_BIT config.
		renderableTypes.push_back(EGL_OPENGL_BIT);
	}
	else {
		if (requested == GLContextApi::GLES3) {
			renderableTypes.push_back(EGL_OPENGL_ES3_BIT);
		}
		renderableTypes.push_back(EGL_OPENGL_ES2_BIT);
	}

	const EGLint surfaceType = offscreen ? EGL_PBUFFER_BIT : EGL_WINDOW_BIT;
	// Multisampled configs are not required; a plain config is a valid
	// fallback for both the window and thumbnail paths.
	const int sampleAttempts[2] = {samples, 0};

	for (std::size_t renderable = 0; renderable < renderableTypes.size(); ++renderable) {
		for (int attempt = 0; attempt < 2; ++attempt) {
			std::vector<EGLint> attributes = {
				EGL_SURFACE_TYPE,
				surfaceType,
				EGL_RENDERABLE_TYPE,
				renderableTypes[renderable],
				EGL_RED_SIZE,
				8,
				EGL_GREEN_SIZE,
				8,
				EGL_BLUE_SIZE,
				8,
				EGL_ALPHA_SIZE,
				8,
				EGL_DEPTH_SIZE,
				24,
				EGL_STENCIL_SIZE,
				8,
				EGL_NONE,
			};
			if (sampleAttempts[attempt] > 0) {
				attributes.insert(attributes.end() - 1, EGL_SAMPLES);
				attributes.insert(attributes.end() - 1, sampleAttempts[attempt]);
			}

			EGLConfig configs[16] = {};
			EGLint count = 0;
			if (!eglChooseConfig(display, attributes.data(), configs, 16, &count) || count <= 0) {
				continue;
			}
			for (int i = 0; i < count; ++i) {
#ifndef _WIN32
				if (!offscreen) {
					// The X window must use the visual belonging to this config.
					EGLint visualId = 0;
					if (!eglGetConfigAttrib(display, configs[i], EGL_NATIVE_VISUAL_ID, &visualId) || visualId == 0) {
						continue;
					}
				}
#endif
				EGLint foundSamples = 0;
				eglGetConfigAttrib(display, configs[i], EGL_SAMPLES, &foundSamples);
				choice.config = configs[i];
				choice.samples = foundSamples;
				choice.api = requested == GLContextApi::Desktop
								 ? GLContextApi::Desktop
								 : (renderableTypes[renderable] == EGL_OPENGL_ES3_BIT ? GLContextApi::GLES3
																					  : GLContextApi::GLES2);
				return true;
			}
		}
	}
	return false;
}

// GL_SAMPLES_ARB; resolved through the platform loader because GL 1.1 core
// entry points are not reliably exported by every driver.
int querySamples()
{
	using GetIntegervProc = void (*)(unsigned int, int*);
	auto getIntegerv = reinterpret_cast<GetIntegervProc>(GL::platformGetProcAddress()("glGetIntegerv"));
	if (!getIntegerv) {
		return 0;
	}
	int samples = 0;
	getIntegerv(0x80A9, &samples);
	return samples < 0 ? 0 : samples;
}

} // namespace

#ifdef _WIN32

namespace {
const wchar_t* wglWindowClass = L"RBXGraphicsWindow";
const wchar_t* eglWindowClass = L"RBXGraphicsEGLWindow";
bool wglClassRegistered = false;
bool eglClassRegistered = false;

void ensureWindowClass(const wchar_t* name, bool& registered)
{
	if (registered) {
		return;
	}
	WNDCLASSEXW windowClass = {};
	windowClass.cbSize = sizeof(windowClass);
	windowClass.style = CS_OWNDC;
	windowClass.lpfnWndProc = DefWindowProcW;
	windowClass.hInstance = GetModuleHandleW(nullptr);
	windowClass.lpszClassName = name;
	RegisterClassExW(&windowClass);
	registered = true;
}

// wgl_pixel_format tokens (wglext.h is not pulled in by windows.h alone).
constexpr int wglDrawToWindowArb = 0x2001;
constexpr int wglSupportOpenGLArb = 0x2010;
constexpr int wglDoubleBufferArb = 0x2011;
constexpr int wglPixelTypeArb = 0x2013;
constexpr int wglTypeRgbaArb = 0x202B;
constexpr int wglColorBitsArb = 0x2014;
constexpr int wglAlphaBitsArb = 0x201B;
constexpr int wglDepthBitsArb = 0x2022;
constexpr int wglStencilBitsArb = 0x2023;
constexpr int wglSampleBuffersArb = 0x2041;
constexpr int wglSamplesArb = 0x2042;
using ChoosePixelFormatArbProc = BOOL(WINAPI*)(HDC, const int*, const FLOAT*, UINT, int*, UINT);
} // namespace
#endif

GLContext::GLContext() = default;

GLContext::~GLContext()
{
	destroy();
}

bool GLContext::create(
	void* nativeParent, int width, int height, int samples, std::string& error, GLContextApi api, bool offscreen
)
{
	destroy();

	m_width = clampDimension(width);
	m_height = clampDimension(height);
	m_api = api;
	m_offscreen = offscreen;

	if (api != GLContextApi::Desktop || offscreen) {
		if (!createEGL(nativeParent, width, height, samples, error)) {
			destroy();
			return false;
		}
		return true;
	}

#ifdef _WIN32
	m_parentWindow = nativeParent;
	ensureWindowClass(wglWindowClass, wglClassRegistered);

	HWND parent = static_cast<HWND>(m_parentWindow);
	HWND window = CreateWindowExW(
		0,
		wglWindowClass,
		L"",
		WS_CHILD | WS_VISIBLE,
		0,
		0,
		m_width,
		m_height,
		parent,
		nullptr,
		GetModuleHandleW(nullptr),
		nullptr
	);
	if (!window) {
		m_lastError = "Could not create the OpenGL child window";
		error = m_lastError;
		return false;
	}
	m_window = window;

	HDC deviceContext = GetDC(window);
	if (!deviceContext) {
		m_lastError = "Could not get the OpenGL device context";
		error = m_lastError;
		destroy();
		return false;
	}
	m_deviceContext = deviceContext;

	PIXELFORMATDESCRIPTOR pixelFormat = {};
	pixelFormat.nSize = sizeof(pixelFormat);
	pixelFormat.nVersion = 1;
	pixelFormat.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
	pixelFormat.iPixelType = PFD_TYPE_RGBA;
	pixelFormat.cColorBits = 24;
	pixelFormat.cAlphaBits = 8;
	pixelFormat.cDepthBits = 24;
	pixelFormat.cStencilBits = 8;
	pixelFormat.iLayerType = PFD_MAIN_PLANE;

	int format = 0;
	if (samples > 0) {
		// Best effort only: fall through to the plain format when unavailable.
		auto chooseArb = reinterpret_cast<ChoosePixelFormatArbProc>(wglGetProcAddress("wglChoosePixelFormatARB"));
		if (chooseArb) {
			const int attributes[] = {
				wglDrawToWindowArb,
				TRUE,
				wglSupportOpenGLArb,
				TRUE,
				wglDoubleBufferArb,
				TRUE,
				wglPixelTypeArb,
				wglTypeRgbaArb,
				wglColorBitsArb,
				24,
				wglAlphaBitsArb,
				8,
				wglDepthBitsArb,
				24,
				wglStencilBitsArb,
				8,
				wglSampleBuffersArb,
				TRUE,
				wglSamplesArb,
				samples,
				0,
			};
			int formats[1] = {0};
			UINT numFormats = 0;
			if (chooseArb(deviceContext, attributes, nullptr, 1, formats, &numFormats) && numFormats > 0) {
				format = formats[0];
			}
		}
	}
	if (format == 0) {
		format = ChoosePixelFormat(deviceContext, &pixelFormat);
	}
	if (format == 0 || !SetPixelFormat(deviceContext, format, &pixelFormat)) {
		m_lastError = "No suitable OpenGL pixel format";
		error = m_lastError;
		destroy();
		return false;
	}

	// CreateContextAttribs is what RenderDoc (and other interceptors) hook;
	// a temporary legacy context is needed to resolve the entry point.
	constexpr int wglContextMajorVersionArb = 0x2091;
	constexpr int wglContextMinorVersionArb = 0x2092;
	constexpr int wglContextProfileMaskArb = 0x9126;
	constexpr int wglCompatibilityProfileBitArb = 0x00000002;
	constexpr int wglES2ProfileBitExt = 0x00000004;
	constexpr int wglES3ProfileBitExt = 0x00000008;
	using CreateContextAttribsProc = HGLRC(WINAPI*)(HDC, HGLRC, const int*);
	HGLRC context = nullptr;
	HGLRC tempContext = wglCreateContext(deviceContext);
	if (tempContext && wglMakeCurrent(deviceContext, tempContext)) {
		auto createAttribs =
			reinterpret_cast<CreateContextAttribsProc>(wglGetProcAddress("wglCreateContextAttribsARB"));
		if (createAttribs) {
			if (api == GLContextApi::Desktop) {
				const int attribs[] = {
					wglContextMajorVersionArb,
					4,
					wglContextMinorVersionArb,
					6,
					wglContextProfileMaskArb,
					wglCompatibilityProfileBitArb,
					0,
				};
				context = createAttribs(deviceContext, nullptr, attribs);
			}
			else {
				const int attribs[] = {
					wglContextMajorVersionArb,
					api == GLContextApi::GLES3 ? 3 : 2,
					wglContextMinorVersionArb,
					0,
					wglContextProfileMaskArb,
					api == GLContextApi::GLES3 ? wglES3ProfileBitExt : wglES2ProfileBitExt,
					0,
				};
				context = createAttribs(deviceContext, nullptr, attribs);
			}
		}
		wglMakeCurrent(nullptr, nullptr);
		wglDeleteContext(tempContext);
	}
	// WGL has no ES profile on most desktop drivers: EGL (ANGLE/Mesa) is the
	// portable route for GLES windows.
	if (api != GLContextApi::Desktop && !context) {
		destroy();
		if (!createEGL(nativeParent, width, height, samples, error)) {
			destroy();
			return false;
		}
		return true;
	}
	if (!context) {
		context = wglCreateContext(deviceContext);
	}
	if (!context || !wglMakeCurrent(deviceContext, context)) {
		m_lastError = "Could not create the OpenGL context";
		error = m_lastError;
		if (context) {
			wglDeleteContext(context);
		}
		destroy();
		return false;
	}
	m_context = context;

	GL::setPlatformGetProcAddress(nullptr);
	if (!GL::loadFunctions(GL::platformGetProcAddress()) || !GL::loadGLESFunctions(GL::platformGetProcAddress())) {
		m_lastError = "Could not load OpenGL entry points";
		error = m_lastError;
		destroy();
		return false;
	}
	m_samples = querySamples();
	return true;
#else
	if (!nativeParent) {
		m_lastError = "No native parent window for the OpenGL context";
		error = m_lastError;
		return false;
	}

	m_parentWindow = static_cast<unsigned long>(reinterpret_cast<std::uintptr_t>(nativeParent));

	Display* display = XOpenDisplay(nullptr);
	if (!display) {
		m_lastError = "Could not open the X display";
		error = m_lastError;
		return false;
	}
	m_display = display;

	// GLX_SAMPLE_BUFFERS_ARB / GLX_SAMPLES_ARB (glxext tokens, not in glx.h).
	constexpr int glxSampleBuffersArb = 0x186a;
	constexpr int glxSamplesArb = 0x186b;
	std::vector<int> attributes = {
		GLX_X_RENDERABLE,  True,
		GLX_DRAWABLE_TYPE, GLX_WINDOW_BIT,
		GLX_RENDER_TYPE,   GLX_RGBA_BIT,
		GLX_X_VISUAL_TYPE, GLX_TRUE_COLOR,
		GLX_RED_SIZE,      8,
		GLX_GREEN_SIZE,    8,
		GLX_BLUE_SIZE,     8,
		GLX_ALPHA_SIZE,    8,
		GLX_DEPTH_SIZE,    24,
		GLX_STENCIL_SIZE,  8,
		GLX_DOUBLEBUFFER,  True,
	};
	if (samples > 0) {
		attributes.push_back(glxSampleBuffersArb);
		attributes.push_back(True);
		attributes.push_back(glxSamplesArb);
		attributes.push_back(samples);
	}
	attributes.push_back(None);

	int configCount = 0;
	GLXFBConfig* configs = glXChooseFBConfig(display, DefaultScreen(display), attributes.data(), &configCount);
	if ((!configs || configCount == 0) && samples > 0) {
		// No multisampled config: retry plain rather than failing context creation.
		samples = 0;
		attributes = {
			GLX_X_RENDERABLE,
			True,
			GLX_DRAWABLE_TYPE,
			GLX_WINDOW_BIT,
			GLX_RENDER_TYPE,
			GLX_RGBA_BIT,
			GLX_X_VISUAL_TYPE,
			GLX_TRUE_COLOR,
			GLX_RED_SIZE,
			8,
			GLX_GREEN_SIZE,
			8,
			GLX_BLUE_SIZE,
			8,
			GLX_ALPHA_SIZE,
			8,
			GLX_DEPTH_SIZE,
			24,
			GLX_STENCIL_SIZE,
			8,
			GLX_DOUBLEBUFFER,
			True,
			None,
		};
		configs = glXChooseFBConfig(display, DefaultScreen(display), attributes.data(), &configCount);
	}
	if (!configs || configCount == 0) {
		m_lastError = "No suitable GLX framebuffer configuration";
		error = m_lastError;
		if (configs) {
			XFree(configs);
		}
		destroy();
		return false;
	}

	GLXFBConfig config = configs[0];
	XVisualInfo* visual = glXGetVisualFromFBConfig(display, config);
	XFree(configs);
	if (!visual) {
		m_lastError = "No matching X visual";
		error = m_lastError;
		destroy();
		return false;
	}

	m_colormap = XCreateColormap(display, static_cast<Window>(m_parentWindow), visual->visual, AllocNone);
	if (!m_colormap) {
		XFree(visual);
		m_lastError = "Could not create the OpenGL colormap";
		error = m_lastError;
		destroy();
		return false;
	}

	XSetWindowAttributes windowAttributes = {};
	windowAttributes.colormap = static_cast<Colormap>(m_colormap);
	windowAttributes.border_pixel = 0;
	windowAttributes.event_mask = 0;
	windowAttributes.override_redirect = False;

	m_window = XCreateWindow(
		display,
		static_cast<Window>(m_parentWindow),
		0,
		0,
		m_width,
		m_height,
		0,
		visual->depth,
		InputOutput,
		visual->visual,
		CWColormap | CWBorderPixel | CWEventMask,
		&windowAttributes
	);
	XFree(visual);

	if (!m_window) {
		m_lastError = "Could not create the OpenGL window";
		error = m_lastError;
		destroy();
		return false;
	}

	XMapWindow(display, m_window);
	XSync(display, False);

	// CreateContextAttribs is what RenderDoc (and other interceptors) hook.
	constexpr int glxContextMajorVersionArb = 0x2091;
	constexpr int glxContextMinorVersionArb = 0x2092;
	constexpr int glxContextProfileMaskArb = 0x9126;
	constexpr int glxCompatibilityProfileBitArb = 0x00000002;
	using CreateContextAttribsProc = GLXContext (*)(Display*, GLXFBConfig, GLXContext, Bool, const int*);
	auto createAttribs = reinterpret_cast<CreateContextAttribsProc>(
		glXGetProcAddressARB(reinterpret_cast<const GLubyte*>("glXCreateContextAttribsARB"))
	);
	if (createAttribs) {
		const int attribs[] = {
			glxContextMajorVersionArb,
			4,
			glxContextMinorVersionArb,
			6,
			glxContextProfileMaskArb,
			glxCompatibilityProfileBitArb,
			None,
		};
		m_context = createAttribs(display, config, nullptr, True, attribs);
	}
	if (!m_context) {
		m_context = glXCreateNewContext(display, config, GLX_RGBA_TYPE, nullptr, True);
	}
	if (!m_context) {
		m_lastError = "Could not create the OpenGL context";
		error = m_lastError;
		destroy();
		return false;
	}

	m_drawable = glXCreateWindow(display, config, m_window, nullptr);
	if (!m_drawable) {
		m_drawable = m_window;
	}

	if (!glXMakeCurrent(display, static_cast<GLXDrawable>(m_drawable), static_cast<GLXContext>(m_context))) {
		m_lastError = "Could not make the OpenGL context current";
		error = m_lastError;
		destroy();
		return false;
	}

	GL::setPlatformGetProcAddress(nullptr);
	if (!GL::loadFunctions(GL::platformGetProcAddress()) || !GL::loadGLESFunctions(GL::platformGetProcAddress())) {
		m_lastError = "Could not load OpenGL entry points";
		error = m_lastError;
		destroy();
		return false;
	}

	m_samples = querySamples();
	return true;
#endif
}

bool GLContext::createEGL(void* nativeParent, int width, int height, int samples, std::string& error)
{
	destroy();
	m_width = clampDimension(width);
	m_height = clampDimension(height);

#ifdef _WIN32
	m_parentWindow = nativeParent;
	EGLDisplay display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
#else
	m_parentWindow = static_cast<unsigned long>(reinterpret_cast<std::uintptr_t>(nativeParent));
	if (!m_offscreen && !m_parentWindow) {
		m_lastError = "No native parent window for the EGL context";
		error = m_lastError;
		return false;
	}

	Display* xDisplay = XOpenDisplay(nullptr);
	EGLDisplay display = EGL_NO_DISPLAY;
	if (xDisplay) {
		m_display = xDisplay;
		display = eglGetDisplay(reinterpret_cast<EGLNativeDisplayType>(xDisplay));
	}
	if (display == EGL_NO_DISPLAY) {
		display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	}
#endif
	if (display == EGL_NO_DISPLAY) {
		m_lastError = "Could not open the EGL display";
		error = m_lastError;
		return false;
	}
	EGLint major = 0;
	EGLint minor = 0;
	if (!eglInitialize(display, &major, &minor)) {
		m_lastError = "Could not initialise EGL";
		error = m_lastError;
		return false;
	}
	m_eglDisplay = display;
	eglBindAPI(m_api == GLContextApi::Desktop ? EGL_OPENGL_API : EGL_OPENGL_ES_API);

	EGLChoice choice;
	if (!chooseEGLConfig(display, m_api, samples, m_offscreen, choice)) {
		m_lastError = "No suitable EGL framebuffer configuration";
		error = m_lastError;
		return false;
	}
	m_api = choice.api;
	m_samples = choice.samples;

	EGLContext context = nullptr;
	if (m_api == GLContextApi::Desktop) {
		// EGL_CONTEXT_MAJOR/MINOR_VERSION_KHR values, used by the OpenGL API.
		constexpr EGLint majorVersion = 0x3098;
		constexpr EGLint minorVersion = 0x3099;
		const EGLint versions[3][2] = {{4, 6}, {3, 3}, {2, 1}};
		for (const auto& version : versions) {
			const EGLint attributes[] = {
				majorVersion,
				version[0],
				minorVersion,
				version[1],
				EGL_NONE,
			};
			context = eglCreateContext(display, choice.config, EGL_NO_CONTEXT, attributes);
			if (context) {
				break;
			}
		}
	}
	else {
		const EGLint contextAttributes[] = {
			EGL_CONTEXT_CLIENT_VERSION,
			m_api == GLContextApi::GLES3 ? 3 : 2,
			EGL_NONE,
		};
		context = eglCreateContext(display, choice.config, EGL_NO_CONTEXT, contextAttributes);
		if (!context && m_api == GLContextApi::GLES3) {
			// Driver advertised ES3 configs but refused the context: ES2 works.
			const EGLint fallbackAttributes[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
			m_api = GLContextApi::GLES2;
			context = eglCreateContext(display, choice.config, EGL_NO_CONTEXT, fallbackAttributes);
		}
	}
	if (!context) {
		m_lastError = std::string("Could not create the EGL context: ") + eglError(eglGetError());
		error = m_lastError;
		return false;
	}
	m_eglContext = context;
	m_eglConfig = choice.config;

	EGLSurface surface = EGL_NO_SURFACE;
	if (m_offscreen) {
		const EGLint pbufferAttributes[] = {
			EGL_WIDTH,
			m_width,
			EGL_HEIGHT,
			m_height,
			EGL_NONE,
		};
		surface = eglCreatePbufferSurface(display, choice.config, pbufferAttributes);
		if (surface == EGL_NO_SURFACE) {
			if (eglHasExtension(display, "EGL_KHR_surfaceless_context")) {
				m_surfaceless = true;
			}
			else {
				m_lastError = "Could not create an EGL pbuffer or surfaceless context";
				error = m_lastError;
				return false;
			}
		}
	}
	else {
#ifdef _WIN32
		HWND parent = static_cast<HWND>(nativeParent);
		if (!parent || !IsWindow(parent)) {
			m_lastError = "No native parent window for the EGL context";
			error = m_lastError;
			return false;
		}
		ensureWindowClass(eglWindowClass, eglClassRegistered);
		HWND window = CreateWindowExW(
			0,
			eglWindowClass,
			L"",
			WS_CHILD | WS_VISIBLE,
			0,
			0,
			m_width,
			m_height,
			parent,
			nullptr,
			GetModuleHandleW(nullptr),
			nullptr
		);
		if (!window) {
			m_lastError = "Could not create the OpenGL ES child window";
			error = m_lastError;
			return false;
		}
		m_window = window;
		surface =
			eglCreateWindowSurface(display, choice.config, reinterpret_cast<EGLNativeWindowType>(window), nullptr);
		if (surface == EGL_NO_SURFACE) {
			m_lastError = "Could not create the EGL window surface";
			error = m_lastError;
			return false;
		}
#else
		EGLint visualId = 0;
		eglGetConfigAttrib(display, choice.config, EGL_NATIVE_VISUAL_ID, &visualId);
		XVisualInfo visualInfo = {};
		visualInfo.visualid = static_cast<VisualID>(visualId);
		int visualCount = 0;
		XVisualInfo* visuals = XGetVisualInfo(xDisplay, VisualIDMask, &visualInfo, &visualCount);
		if (!visuals || visualCount == 0) {
			XFree(visuals);
			m_lastError = "No X visual matching the EGL config";
			error = m_lastError;
			return false;
		}
		Visual* visual = visuals[0].visual;
		int depth = visuals[0].depth;

		m_colormap = XCreateColormap(xDisplay, static_cast<Window>(m_parentWindow), visual, AllocNone);
		XSetWindowAttributes windowAttributes = {};
		windowAttributes.colormap = static_cast<Colormap>(m_colormap);
		windowAttributes.border_pixel = 0;
		windowAttributes.event_mask = 0;
		m_window = XCreateWindow(
			xDisplay,
			static_cast<Window>(m_parentWindow),
			0,
			0,
			m_width,
			m_height,
			0,
			depth,
			InputOutput,
			visual,
			CWColormap | CWBorderPixel | CWEventMask,
			&windowAttributes
		);
		XFree(visuals);
		if (!m_window) {
			m_lastError = "Could not create the OpenGL ES window";
			error = m_lastError;
			return false;
		}
		XMapWindow(xDisplay, m_window);
		XSync(xDisplay, False);

		surface =
			eglCreateWindowSurface(display, choice.config, reinterpret_cast<EGLNativeWindowType>(m_window), nullptr);
		if (surface == EGL_NO_SURFACE) {
			m_lastError = "Could not create the EGL window surface";
			error = m_lastError;
			return false;
		}
#endif
	}
	m_eglSurface = surface;

	if (!eglMakeCurrent(display, surface, surface, context)) {
		m_lastError = "Could not make the OpenGL ES context current";
		error = m_lastError;
		return false;
	}
	useEGLProcAddresses();
	if (!GL::loadFunctions(GL::platformGetProcAddress()) || !GL::loadGLESFunctions(GL::platformGetProcAddress())) {
		m_lastError = "Could not load OpenGL ES entry points";
		error = m_lastError;
		return false;
	}
	return true;
}

void GLContext::destroyEGL()
{
	EGLDisplay display = static_cast<EGLDisplay>(m_eglDisplay);
	if (display) {
		if (m_eglContext && eglGetCurrentContext() == static_cast<EGLContext>(m_eglContext)) {
			eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
		}
		if (m_eglContext) {
			eglDestroyContext(display, static_cast<EGLContext>(m_eglContext));
		}
		if (m_eglSurface && m_eglSurface != EGL_NO_SURFACE) {
			eglDestroySurface(display, static_cast<EGLSurface>(m_eglSurface));
		}
		eglTerminate(display);
	}
	m_eglContext = nullptr;
	m_eglSurface = nullptr;
	m_eglDisplay = nullptr;
	m_surfaceless = false;
	GL::setPlatformGetProcAddress(nullptr);
}

void GLContext::destroy()
{
	m_samples = 0;
	destroyEGL();

#ifdef _WIN32
	if (m_context) {
		if (wglGetCurrentContext() == static_cast<HGLRC>(m_context)) {
			wglMakeCurrent(nullptr, nullptr);
		}
		wglDeleteContext(static_cast<HGLRC>(m_context));
		m_context = nullptr;
	}
	if (m_deviceContext) {
		if (m_window) {
			ReleaseDC(static_cast<HWND>(m_window), static_cast<HDC>(m_deviceContext));
		}
		m_deviceContext = nullptr;
	}
	if (m_window) {
		DestroyWindow(static_cast<HWND>(m_window));
		m_window = nullptr;
	}
	m_parentWindow = nullptr;
#else
	Display* display = static_cast<Display*>(m_display);
	if (!display) {
		return;
	}

	if (m_context && glXGetCurrentContext() == static_cast<GLXContext>(m_context)) {
		glXMakeCurrent(display, None, nullptr);
	}

	if (m_context) {
		glXDestroyContext(display, static_cast<GLXContext>(m_context));
		m_context = nullptr;
	}

	if (m_drawable && m_drawable != m_window) {
		glXDestroyWindow(display, static_cast<GLXWindow>(m_drawable));
	}
	m_drawable = 0;

	if (m_window) {
		XDestroyWindow(display, m_window);
		m_window = 0;
	}

	if (m_colormap) {
		XFreeColormap(display, static_cast<Colormap>(m_colormap));
		m_colormap = 0;
	}

	XSync(display, False);
	XCloseDisplay(display);
	m_display = nullptr;
#endif
}

void GLContext::makeCurrent()
{
	if (m_eglContext) {
		if (isCurrent()) {
			return;
		}
		EGLDisplay display = static_cast<EGLDisplay>(m_eglDisplay);
		EGLSurface surface = static_cast<EGLSurface>(m_eglSurface);
		if (!eglMakeCurrent(display, surface, surface, static_cast<EGLContext>(m_eglContext))) {
			m_lastError = "Could not make the OpenGL ES context current";
		}
		return;
	}
#ifdef _WIN32
	if (!m_deviceContext || !m_context || isCurrent()) {
		return;
	}
	if (!wglMakeCurrent(static_cast<HDC>(m_deviceContext), static_cast<HGLRC>(m_context))) {
		m_lastError = "Could not make the OpenGL context current";
	}
#else
	if (!m_display || !m_context || !m_drawable || isCurrent()) {
		return;
	}
	if (!glXMakeCurrent(
			static_cast<Display*>(m_display), static_cast<GLXDrawable>(m_drawable), static_cast<GLXContext>(m_context)
		)) {
		m_lastError = "Could not make the OpenGL context current";
	}
#endif
}

void GLContext::swapBuffers()
{
	if (m_eglDisplay) {
		if (!m_offscreen && !m_surfaceless && m_eglSurface) {
			eglSwapBuffers(static_cast<EGLDisplay>(m_eglDisplay), static_cast<EGLSurface>(m_eglSurface));
		}
		return;
	}
#ifdef _WIN32
	if (!m_deviceContext) {
		return;
	}
	if (!SwapBuffers(static_cast<HDC>(m_deviceContext))) {
		m_lastError = "Could not swap the OpenGL buffers";
	}
#else
	if (!m_display || !m_drawable) {
		return;
	}
	glXSwapBuffers(static_cast<Display*>(m_display), static_cast<GLXDrawable>(m_drawable));
#endif
}

void GLContext::resize(int width, int height)
{
	m_width = clampDimension(width);
	m_height = clampDimension(height);
	if (m_offscreen && m_eglDisplay && m_eglContext && m_eglSurface && !m_surfaceless && m_eglConfig) {
		// EGL pbuffer surfaces have a fixed size; recreate at the new one
		// (previously resizes silently kept the old surface size).
		EGLDisplay display = static_cast<EGLDisplay>(m_eglDisplay);
		EGLContext context = static_cast<EGLContext>(m_eglContext);
		eglDestroySurface(display, static_cast<EGLSurface>(m_eglSurface));
		const EGLint pbufferAttributes[] = {EGL_WIDTH, m_width, EGL_HEIGHT, m_height, EGL_NONE};
		EGLSurface surface =
			eglCreatePbufferSurface(display, static_cast<EGLConfig>(m_eglConfig), pbufferAttributes);
		if (surface == EGL_NO_SURFACE) {
			m_eglSurface = nullptr;
			m_surfaceless = true;
			eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context);
		}
		else {
			m_eglSurface = surface;
			eglMakeCurrent(display, surface, surface, context);
		}
	}
#ifdef _WIN32
	if (m_window && (!m_eglDisplay || !m_offscreen)) {
		MoveWindow(static_cast<HWND>(m_window), 0, 0, m_width, m_height, TRUE);
	}
#else
	Display* display = static_cast<Display*>(m_display);
	if (display && m_window) {
		if (!XMoveResizeWindow(
				display, m_window, 0, 0, static_cast<unsigned int>(m_width), static_cast<unsigned int>(m_height)
			)) {
			m_lastError = "Could not resize the OpenGL window";
		}
		XSync(display, False);
	}
#endif
	if (isCurrent()) {
		glViewport(0, 0, m_width, m_height);
	}
}

bool GLContext::isCurrent() const
{
	if (m_eglContext) {
		return eglGetCurrentContext() == static_cast<EGLContext>(m_eglContext);
	}
#ifdef _WIN32
	return m_context && wglGetCurrentContext() == m_context;
#else
	if (!m_display || !m_context) {
		return false;
	}
	return glXGetCurrentContext() == static_cast<GLXContext>(m_context);
#endif
}

} // namespace RBX::Graphics
