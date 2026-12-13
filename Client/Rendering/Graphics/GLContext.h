#ifndef RBXGRAPHICS_GLCONTEXT_H
#define RBXGRAPHICS_GLCONTEXT_H

#include <string>

namespace RBX::Graphics {

/** Client API selected for a context. GLES2 is used when ES3 is unavailable. */
enum class GLContextApi
{
	Desktop,
	GLES2,
	GLES3,
};

/**
 Owns a native window and context embedded in a Qt widget.

 Desktop OpenGL uses GLX (Linux) or WGL (Windows). OpenGL ES uses EGL
 window surfaces and, for offscreen work, EGL pbuffers or surfaceless
 contexts (EGL on Windows as well). Requested ES3 contexts fall back to
 ES2 when the driver has no ES3 EGL config.
 */
class GLContext
{
public:
	GLContext();
	~GLContext();

	GLContext(const GLContext&) = delete;
	GLContext& operator=(const GLContext&) = delete;

	bool create(
		void* nativeParent,
		int width,
		int height,
		int samples,
		std::string& error,
		GLContextApi api = GLContextApi::Desktop,
		bool offscreen = false
	);
	void destroy();

	void makeCurrent();
	void swapBuffers();
	void resize(int width, int height);
	int width() const { return m_width; }
	int height() const { return m_height; }
	int samples() const { return m_samples; }
	GLContextApi api() const { return m_api; }
	bool offscreen() const { return m_offscreen; }
	bool usingEGL() const { return m_eglContext != nullptr; }

	bool surfaceless() const { return m_surfaceless; }
	bool isCurrent() const;

	const std::string& lastError() const { return m_lastError; }

private:
	int m_width = 0;
	int m_height = 0;
	int m_samples = 0;
	std::string m_lastError;
	GLContextApi m_api = GLContextApi::Desktop;
	bool m_offscreen = false;
	// EGL handles are kept opaque so this header needs no EGL headers.
	void* m_eglDisplay = nullptr;
	void* m_eglConfig = nullptr;
	void* m_eglSurface = nullptr;
	void* m_eglContext = nullptr;
	bool m_surfaceless = false;

#ifdef _WIN32
	void* m_parentWindow = nullptr;
	void* m_window = nullptr;
	void* m_deviceContext = nullptr;
	void* m_context = nullptr;
#else
	void* m_display = nullptr;
	unsigned long m_parentWindow = 0;
	unsigned long m_window = 0;
	unsigned long m_colormap = 0;
	void* m_context = nullptr;
	unsigned long m_drawable = 0;
#endif

	bool createEGL(void* nativeParent, int width, int height, int samples, std::string& error);
	void destroyEGL();
};

} // namespace RBX::Graphics

#endif // RBXGRAPHICS_GLCONTEXT_H
