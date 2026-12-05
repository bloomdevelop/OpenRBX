#include "GLContext.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "GLFunctions.h"
#else
#include "GLFunctions.h"
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#endif

namespace RBX::Graphics {

namespace {

// X11 passes window dimensions as 16-bit values; keep both backends in range.
constexpr int maxContextDimension = 32767;

int clampDimension(int size)
{
	return std::clamp(size, 1, maxContextDimension);
}

// GL_SAMPLES_ARB; queried through the platform loader (GL 1.1 entry points are
// not reliably returned by glXGetProcAddress everywhere, so no direct call).
int querySamples()
{
#ifdef _WIN32
	using GetIntegervProc = void(APIENTRY*)(unsigned int, int*);
	auto getIntegerv =
		reinterpret_cast<GetIntegervProc>(wglGetProcAddress("glGetIntegerv"));
#else
	using GetIntegervProc = void (*)(unsigned int, int*);
	auto getIntegerv = reinterpret_cast<GetIntegervProc>(
		glXGetProcAddressARB(reinterpret_cast<const GLubyte*>("glGetIntegerv")));
#endif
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
const wchar_t* windowClassName = L"RBXGraphicsWindow";
bool classRegistered = false;

void ensureWindowClass()
{
	if (classRegistered) {
		return;
	}

	WNDCLASSEXW windowClass = {};
	windowClass.cbSize = sizeof(windowClass);
	windowClass.style = CS_OWNDC;
	windowClass.lpfnWndProc = DefWindowProcW;
	windowClass.hInstance = GetModuleHandleW(nullptr);
	windowClass.lpszClassName = windowClassName;
	RegisterClassExW(&windowClass);
	classRegistered = true;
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
using ChoosePixelFormatArbProc =
	BOOL(WINAPI*)(HDC, const int*, const FLOAT*, UINT, int*, UINT);
} // namespace

GLContext::GLContext() = default;

GLContext::~GLContext()
{
	destroy();
}

bool GLContext::create(void* nativeParent, int width, int height, int samples, std::string& error)
{
	destroy();

	m_width = clampDimension(width);
	m_height = clampDimension(height);
	m_parentWindow = nativeParent;

	ensureWindowClass();

	HWND parent = static_cast<HWND>(m_parentWindow);
	HWND window = CreateWindowExW(
		0,
		windowClassName,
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
		auto chooseArb = reinterpret_cast<ChoosePixelFormatArbProc>(
			wglGetProcAddress("wglChoosePixelFormatARB"));
		if (chooseArb) {
			const int attributes[] = {
				wglDrawToWindowArb, TRUE, wglSupportOpenGLArb, TRUE, wglDoubleBufferArb, TRUE,
				wglPixelTypeArb, wglTypeRgbaArb, wglColorBitsArb, 24, wglAlphaBitsArb, 8,
				wglDepthBitsArb, 24, wglStencilBitsArb, 8, wglSampleBuffersArb, TRUE,
				wglSamplesArb, samples, 0,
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
	using CreateContextAttribsProc = HGLRC(WINAPI*)(HDC, HGLRC, const int*);
	HGLRC context = nullptr;
	HGLRC tempContext = wglCreateContext(deviceContext);
	if (tempContext && wglMakeCurrent(deviceContext, tempContext)) {
		auto createAttribs = reinterpret_cast<CreateContextAttribsProc>(
			wglGetProcAddress("wglCreateContextAttribsARB"));
		if (createAttribs) {
			const int attribs[] = {
				wglContextMajorVersionArb, 4, wglContextMinorVersionArb, 6,
				wglContextProfileMaskArb, wglCompatibilityProfileBitArb, 0,
			};
			context = createAttribs(deviceContext, nullptr, attribs);
		}
		wglMakeCurrent(nullptr, nullptr);
		wglDeleteContext(tempContext);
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

	if (!GL::loadFunctions(GL::platformGetProcAddress())) {
		m_lastError = "Could not load OpenGL entry points";
		error = m_lastError;
		destroy();
		return false;
	}

	m_samples = querySamples();
	return true;
}

void GLContext::destroy()
{
	m_samples = 0;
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
}

void GLContext::makeCurrent()
{
	if (!m_deviceContext || !m_context || isCurrent()) {
		return;
	}
	if (!wglMakeCurrent(static_cast<HDC>(m_deviceContext), static_cast<HGLRC>(m_context))) {
		m_lastError = "Could not make the OpenGL context current";
	}
}

void GLContext::swapBuffers()
{
	if (!m_deviceContext) {
		return;
	}
	if (!SwapBuffers(static_cast<HDC>(m_deviceContext))) {
		m_lastError = "Could not swap the OpenGL buffers";
	}
}

void GLContext::resize(int width, int height)
{
	m_width = clampDimension(width);
	m_height = clampDimension(height);
	if (m_window) {
		MoveWindow(static_cast<HWND>(m_window), 0, 0, m_width, m_height, TRUE);
	}
	if (isCurrent()) {
		glViewport(0, 0, m_width, m_height);
	}
}

bool GLContext::isCurrent() const
{
	return m_context && wglGetCurrentContext() == m_context;
}

#else

GLContext::GLContext() = default;

GLContext::~GLContext()
{
	destroy();
}

bool GLContext::create(void* nativeParent, int width, int height, int samples, std::string& error)
{
	destroy();

	if (!nativeParent) {
		m_lastError = "No native parent window for the OpenGL context";
		error = m_lastError;
		return false;
	}

	m_width = clampDimension(width);
	m_height = clampDimension(height);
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
		GLX_X_RENDERABLE, True, GLX_DRAWABLE_TYPE, GLX_WINDOW_BIT, GLX_RENDER_TYPE, GLX_RGBA_BIT,
		GLX_X_VISUAL_TYPE, GLX_TRUE_COLOR, GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8,
		GLX_ALPHA_SIZE, 8, GLX_DEPTH_SIZE, 24, GLX_STENCIL_SIZE, 8, GLX_DOUBLEBUFFER, True,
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
			GLX_X_RENDERABLE, True, GLX_DRAWABLE_TYPE, GLX_WINDOW_BIT, GLX_RENDER_TYPE, GLX_RGBA_BIT,
			GLX_X_VISUAL_TYPE, GLX_TRUE_COLOR, GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8,
			GLX_ALPHA_SIZE, 8, GLX_DEPTH_SIZE, 24, GLX_STENCIL_SIZE, 8, GLX_DOUBLEBUFFER, True, None,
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
		glXGetProcAddressARB(reinterpret_cast<const GLubyte*>("glXCreateContextAttribsARB")));
	if (createAttribs) {
		const int attribs[] = {
			glxContextMajorVersionArb, 4, glxContextMinorVersionArb, 6,
			glxContextProfileMaskArb, glxCompatibilityProfileBitArb, None,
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

	if (!GL::loadFunctions(GL::platformGetProcAddress())) {
		m_lastError = "Could not load OpenGL entry points";
		error = m_lastError;
		destroy();
		return false;
	}

	m_samples = querySamples();
	return true;
}

void GLContext::destroy()
{
	m_samples = 0;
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
}

void GLContext::makeCurrent()
{
	if (!m_display || !m_context || !m_drawable || isCurrent()) {
		return;
	}
	if (!glXMakeCurrent(
			static_cast<Display*>(m_display),
			static_cast<GLXDrawable>(m_drawable),
			static_cast<GLXContext>(m_context)
		)) {
		m_lastError = "Could not make the OpenGL context current";
	}
}

void GLContext::swapBuffers()
{
	if (!m_display || !m_drawable) {
		return;
	}
	glXSwapBuffers(static_cast<Display*>(m_display), static_cast<GLXDrawable>(m_drawable));
}

void GLContext::resize(int width, int height)
{
	m_width = clampDimension(width);
	m_height = clampDimension(height);
	if (m_display && m_window) {
		if (!XMoveResizeWindow(
				static_cast<Display*>(m_display), m_window, 0, 0, static_cast<unsigned int>(m_width),
				static_cast<unsigned int>(m_height)
			)) {
			m_lastError = "Could not resize the OpenGL window";
		}
		XSync(static_cast<Display*>(m_display), False);
	}
	if (isCurrent()) {
		glViewport(0, 0, m_width, m_height);
	}
}

bool GLContext::isCurrent() const
{
	if (!m_display || !m_context) {
		return false;
	}
	return glXGetCurrentContext() == static_cast<GLXContext>(m_context);
}

#endif

} // namespace RBX::Graphics
