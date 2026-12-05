#ifndef RBXGRAPHICS_GLCONTEXT_H
#define RBXGRAPHICS_GLCONTEXT_H

#include <string>

namespace RBX::Graphics {

/**
 Owns a native OpenGL window and context embedded in a Qt widget.

 Linux uses GLX and Windows uses WGL. The context is a compatibility profile
 so that the renderer also runs on old hardware; the backend can be upgraded
 to a core profile later without changing the public renderer API.
 */
class GLContext
{
public:
	GLContext();
	~GLContext();

	GLContext(const GLContext&) = delete;
	GLContext& operator=(const GLContext&) = delete;

	bool create(void* nativeParent, int width, int height, int samples, std::string& error);
	void destroy();

	void makeCurrent();
	void swapBuffers();
	void resize(int width, int height);

	int width() const { return m_width; }
	int height() const { return m_height; }
	int samples() const { return m_samples; }

	bool isCurrent() const;

	const std::string& lastError() const { return m_lastError; }

private:
	int m_width = 0;
	int m_height = 0;
	int m_samples = 0;
	std::string m_lastError;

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
};

} // namespace RBX::Graphics

#endif // RBXGRAPHICS_GLCONTEXT_H
