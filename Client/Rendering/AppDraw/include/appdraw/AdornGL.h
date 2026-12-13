#ifndef APPDRAW_ADORNGL_H
#define APPDRAW_ADORNGL_H

#include "rbxgraphics/Adorn.h"

#include <G3D/CoordinateFrame.h>
#include <memory>
#include <string>
#include <vector>

namespace RBX {

namespace Graphics {
class Mesh;
class Renderer;
class Texture;
} // namespace Graphics

namespace RenderNew {
class TextureProxy;
}

class AdornGL : public Adorn
{
public:
	AdornGL(const std::shared_ptr<Graphics::Renderer>& renderer, int width, int height);
	~AdornGL() override;

	void resize(int width, int height);

	G3D::ReferenceCountedPointer<TextureProxyBase> createTextureProxy(const std::string& name) override;
	G3D::Rect2D getViewport() const override;
	int getWidth() const override;
	int getHeight() const override;

	void setTexture(int stage, G3D::ReferenceCountedPointer<TextureProxyBase> texture) override;
	G3D::Rect2D getTextureSize(G3D::ReferenceCountedPointer<TextureProxyBase> texture) const override;

	void line2d(const G3D::Vector2& from, const G3D::Vector2& to, const G3D::Color4& color) const override;
	void outlineRect2d(const G3D::Rect2D& rect, float thickness, const G3D::Color4& color) const override;
	void rect2d(const G3D::Rect2D& rect, const G3D::Color4& color) const override;

	G3D::Vector2 get2DStringBounds(const std::string& s, double size, Spacing spacing) const override;
	G3D::Vector2 drawFont2D(
		const std::string& s,
		const G3D::Vector2& position,
		double size,
		const G3D::Color4& color,
		const G3D::Color4& outline,
		XAlign xAlign,
		YAlign yAlign,
		Spacing spacing
	) const override;

	void setObjectToWorldMatrix(const G3D::CoordinateFrame& coord) override;
	void setColor(const G3D::Color4& color) override;

	void box(const G3D::AABox& box, const G3D::Color4& solid, const G3D::Color4& wire) override;
	void sphere(const G3D::Sphere& sphere, const G3D::Color4& solid, const G3D::Color4& wire) override;
	void explosion(const G3D::Sphere& sphere, const G3D::Color4& solid, const G3D::Color4& wire) override;
	void cylinderAlongX(float radius, float length, const G3D::Color4& solid, const G3D::Color4& wire) override;
	void ray(const G3D::Ray& ray, const G3D::Color4& color, float scale) override;
	void lineSegment(const G3D::LineSegment& segment, const G3D::Color4& color, float scale) override;
	void axes(const G3D::Color4& x, const G3D::Color4& y, const G3D::Color4& z, float scale) override;
	void quad(
		const G3D::Vector3& v0,
		const G3D::Vector3& v1,
		const G3D::Vector3& v2,
		const G3D::Vector3& v3,
		const G3D::Color4& color
	) override;

private:
	class Font;

	std::shared_ptr<Graphics::Renderer> m_renderer;
	int m_width;
	int m_height;
	G3D::CoordinateFrame m_objectToWorld;
	std::shared_ptr<Graphics::Texture> m_texture;
	std::shared_ptr<Font> m_font;
	G3D::Color4 m_color;

	std::shared_ptr<Graphics::Mesh> m_unitCube;
	std::shared_ptr<Graphics::Mesh> m_unitSphere;
	std::shared_ptr<Graphics::Mesh> m_unitCylinder;

	void ensureShapes();
	std::shared_ptr<Graphics::Mesh> shapeCube();
	std::shared_ptr<Graphics::Mesh> shapeSphere();
	std::shared_ptr<Graphics::Mesh> shapeCylinder();
};

} // namespace RBX

#endif // APPDRAW_ADORNGL_H
