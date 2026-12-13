#include "appdraw/AdornGL.h"

#include "renderlibnew/TextureProxy.h"
#include "util/ContentProvider.h"
#include "util/standardout.h"

#include <G3D/AABox.h>
#include <G3D/BinaryInput.h>
#include <G3D/LineSegment.h>
#include <G3D/Ray.h>
#include <G3D/Sphere.h>
#include <G3D/Vector2.h>
#include <G3D/Vector3.h>
#include <G3D/g3dmath.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <rbxgraphics/Renderer.h>

namespace RBX {

namespace {

Graphics::Mat4 toMat4(const G3D::CoordinateFrame& frame)
{
	const G3D::Matrix3& r = frame.rotation;
	return Graphics::Mat4::fromBasis(
		Graphics::Vec3(r[0][0], r[1][0], r[2][0]),
		Graphics::Vec3(r[0][1], r[1][1], r[2][1]),
		Graphics::Vec3(r[0][2], r[1][2], r[2][2]),
		Graphics::Vec3(frame.translation.x, frame.translation.y, frame.translation.z)
	);
}

Graphics::Mat4 localTransform(const G3D::Vector3& translation, const G3D::Vector3& scale)
{
	Graphics::Mat4 result;
	result.m[0] = scale.x;
	result.m[5] = scale.y;
	result.m[10] = scale.z;
	result.m[12] = translation.x;
	result.m[13] = translation.y;
	result.m[14] = translation.z;
	return result;
}

Graphics::Color4 toColor(const G3D::Color4& color)
{
	return Graphics::Color4(color.r, color.g, color.b, color.a);
}

Graphics::Material adornMaterial(const G3D::Color4& color, Graphics::BlendMode blend, bool depthWrite = false)
{
	Graphics::Material material;
	material.color = toColor(color);
	material.unlit = true;
	material.useVertexColor = false;
	material.blend = blend;
	material.depthWrite = depthWrite;
	// Alpha blending at full opacity is a no-op visually; writing depth keeps
	// later parts from painting over opaque adornments submitted before them.
	if (blend == Graphics::BlendMode::Alpha && color.a >= 1.0f) {
		material.blend = Graphics::BlendMode::None;
		material.depthWrite = true;
	}
	material.depthTest = true;
	return material;
}

Graphics::Vertex makeVertex(float x, float y, float z, float nx, float ny, float nz, float u, float v)
{
	Graphics::Vertex vertex;
	vertex.x = x;
	vertex.y = y;
	vertex.z = z;
	vertex.nx = nx;
	vertex.ny = ny;
	vertex.nz = nz;
	vertex.u = u;
	vertex.v = v;
	vertex.color = 0xffffffffu;
	return vertex;
}

void addQuad(
	std::vector<Graphics::Vertex>& vertices,
	std::vector<std::uint32_t>& indices,
	const G3D::Vector3& a,
	const G3D::Vector3& b,
	const G3D::Vector3& c,
	const G3D::Vector3& d
)
{
	std::uint32_t base = static_cast<std::uint32_t>(vertices.size());
	G3D::Vector3 normal = (b - a).cross(c - a).direction();

	vertices.push_back(makeVertex(a.x, a.y, a.z, normal.x, normal.y, normal.z, 0.0f, 0.0f));
	vertices.push_back(makeVertex(b.x, b.y, b.z, normal.x, normal.y, normal.z, 1.0f, 0.0f));
	vertices.push_back(makeVertex(c.x, c.y, c.z, normal.x, normal.y, normal.z, 1.0f, 1.0f));
	vertices.push_back(makeVertex(d.x, d.y, d.z, normal.x, normal.y, normal.z, 0.0f, 1.0f));

	indices.push_back(base + 0);
	indices.push_back(base + 1);
	indices.push_back(base + 2);
	indices.push_back(base + 0);
	indices.push_back(base + 2);
	indices.push_back(base + 3);
}

void addWireSegment(
	std::vector<Graphics::Vertex>& vertices,
	std::vector<std::uint32_t>& indices,
	std::uint32_t color,
	const G3D::Vector3& a,
	const G3D::Vector3& b
)
{
	std::uint32_t base = static_cast<std::uint32_t>(vertices.size());
	Graphics::Vertex first = makeVertex(a.x, a.y, a.z, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f);
	Graphics::Vertex second = makeVertex(b.x, b.y, b.z, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f);
	first.color = color;
	second.color = color;
	vertices.push_back(first);
	vertices.push_back(second);
	indices.push_back(base);
	indices.push_back(base + 1);
}

void addSphereWire(std::vector<Graphics::Vertex>& vertices, std::vector<std::uint32_t>& indices, std::uint32_t color)
{
	const int segments = 16;
	const int rings = 12;
	for (int ring = 1; ring < rings; ++ring) {
		float phi = static_cast<float>(ring) / rings * G3D::pi();
		for (int s = 0; s < segments; ++s) {
			float theta0 = static_cast<float>(s) / segments * G3D::twoPi();
			float theta1 = static_cast<float>(s + 1) / segments * G3D::twoPi();
			addWireSegment(
				vertices,
				indices,
				color,
				G3D::Vector3(std::sin(phi) * std::cos(theta0), std::cos(phi), std::sin(phi) * std::sin(theta0)),
				G3D::Vector3(std::sin(phi) * std::cos(theta1), std::cos(phi), std::sin(phi) * std::sin(theta1))
			);
		}
	}
	for (int s = 0; s < segments; ++s) {
		float theta = static_cast<float>(s) / segments * G3D::twoPi();
		for (int ring = 0; ring < rings; ++ring) {
			float phi0 = static_cast<float>(ring) / rings * G3D::pi();
			float phi1 = static_cast<float>(ring + 1) / rings * G3D::pi();
			addWireSegment(
				vertices,
				indices,
				color,
				G3D::Vector3(std::sin(phi0) * std::cos(theta), std::cos(phi0), std::sin(phi0) * std::sin(theta)),
				G3D::Vector3(std::sin(phi1) * std::cos(theta), std::cos(phi1), std::sin(phi1) * std::sin(theta))
			);
		}
	}
}

void addCylinderWire(std::vector<Graphics::Vertex>& vertices, std::vector<std::uint32_t>& indices, std::uint32_t color)
{
	const int segments = 16;
	for (int s = 0; s < segments; ++s) {
		float theta0 = static_cast<float>(s) / segments * G3D::twoPi();
		float theta1 = static_cast<float>(s + 1) / segments * G3D::twoPi();
		G3D::Vector3 left0(-0.5f, std::cos(theta0), std::sin(theta0));
		G3D::Vector3 left1(-0.5f, std::cos(theta1), std::sin(theta1));
		G3D::Vector3 right0(0.5f, std::cos(theta0), std::sin(theta0));
		G3D::Vector3 right1(0.5f, std::cos(theta1), std::sin(theta1));
		addWireSegment(vertices, indices, color, left0, left1);
		addWireSegment(vertices, indices, color, right0, right1);
		addWireSegment(vertices, indices, color, left0, right0);
	}
}

} // namespace

class AdornGL::Font
{
public:
	bool load(const std::string& filename, Graphics::Renderer* renderer);
	G3D::Vector2 bounds(const std::string& text, double size, Adorn::Spacing spacing) const;
	G3D::Vector2 draw(
		Graphics::Renderer* renderer,
		int screenHeight,
		const std::string& text,
		const G3D::Vector2& position,
		double size,
		const G3D::Color4& color,
		const G3D::Color4& outline,
		Adorn::XAlign xAlign,
		Adorn::YAlign yAlign,
		Adorn::Spacing spacing
	) const;

private:
	mutable Graphics::TextureRef m_texture;
	int m_subWidth[128] = {};
	int m_charWidth = 0;
	int m_charHeight = 0;
	int m_baseline = 0;
};

bool AdornGL::Font::load(const std::string& filename, Graphics::Renderer* renderer)
{
	try {
		G3D::BinaryInput in(filename, G3D::G3D_LITTLE_ENDIAN, true);
		in.readUInt32();
		for (int i = 0; i < 128; ++i) {
			m_subWidth[i] = in.readUInt16();
		}
		m_baseline = in.readUInt16();
		int textureWidth = in.readUInt16();
		m_charWidth = textureWidth / 16;
		m_charHeight = textureWidth / 16;
		if (m_charWidth <= 0 || m_charHeight <= 0) {
			return false;
		}

		int width = G3D::ceilPow2(m_charWidth * 16);
		int height = G3D::ceilPow2(m_charHeight * 8);
		const G3D::uint8* data = in.getCArray() + in.getPosition();

		Graphics::TextureDesc desc;
		desc.width = width;
		desc.height = height;
		desc.format = Graphics::TextureFormat::Alpha8;
		desc.pixels = data;
		if (in.getLength() - in.getPosition() < width * height) {
			return false;
		}
		desc.generateMipmaps = true;
		desc.nearest = false;
		desc.repeat = false;
		m_texture = renderer->createTexture(desc);
		return m_texture != nullptr;
	}
	catch (const std::exception& e) {
		StandardOut::singleton()->print(MESSAGE_WARNING, "Could not load font %s: %s", filename.c_str(), e.what());
		return false;
	}
	catch (...) {
		StandardOut::singleton()->print(MESSAGE_WARNING, "Could not load font %s", filename.c_str());
		return false;
	}
}

G3D::Vector2 AdornGL::Font::bounds(const std::string& text, double size, Adorn::Spacing spacing) const
{
	double height = size * 1.5;
	double scale = m_charWidth * height / m_charHeight / m_charWidth;
	double width = 0.0;
	if (spacing == Adorn::PROPORTIONAL_SPACING) {
		for (unsigned char c : text) {
			width += m_subWidth[c & 0x7f] * scale;
		}
	}
	else {
		width = m_subWidth['M'] * text.size() * 0.85 * scale;
	}
	return G3D::Vector2(static_cast<float>(width), static_cast<float>(height));
}

G3D::Vector2 AdornGL::Font::draw(
	Graphics::Renderer* renderer,
	int screenHeight,
	const std::string& text,
	const G3D::Vector2& position,
	double size,
	const G3D::Color4& color,
	const G3D::Color4& outline,
	Adorn::XAlign xAlign,
	Adorn::YAlign yAlign,
	Adorn::Spacing spacing
) const
{
	if (!m_texture) {
		return G3D::Vector2();
	}

	float x = position.x;
	float y = position.y;
	float height = static_cast<float>(size * 1.5);
	float width = m_charWidth * height / m_charHeight;
	float scaleX = width / m_charWidth;
	float scaleY = height / m_charHeight;
	float advance = m_subWidth['M'] * 0.85f * scaleX;

	switch (xAlign) {
	case Adorn::XALIGN_RIGHT:
		x -= bounds(text, size, spacing).x;
		break;
	case Adorn::XALIGN_CENTER:
		x -= bounds(text, size, spacing).x * 0.5f;
		break;
	default:
		break;
	}

	switch (yAlign) {
	case Adorn::YALIGN_TOP:
		y -= height;
		break;
	case Adorn::YALIGN_BASELINE:
		y -= m_baseline * height / m_charHeight;
		break;
	case Adorn::YALIGN_CENTER:
		y -= height * 0.5f;
		break;
	default:
		break;
	}

	const float textureWidth = static_cast<float>(m_texture->width());
	const float textureHeight = static_cast<float>(m_texture->height());
	float startX = x;

	for (unsigned char raw : text) {
		char c = static_cast<char>(raw & 0x7f);
		if (c != ' ') {
			int row = c >> 4;
			int col = c & 0xf;
			float offset = spacing == Adorn::PROPORTIONAL_SPACING
							   ? (m_charWidth - m_subWidth[static_cast<int>(c)]) * scaleX * 0.5f
							   : 0.0f;
			float left = x - offset;
			float x0 = left;
			float x1 = left + width;
			float y0 = y + scaleY;
			float y1 = y + height - scaleY;

			float u0 = m_charWidth * col / textureWidth;
			float v0 = (m_charHeight * row + 1) / textureHeight;
			float u1 = (m_charWidth * (col + 1) - 1) / textureWidth;
			float v1 = (m_charHeight * (row + 1) - 2) / textureHeight;

			// Convert the font's y-up glyph space to the renderer's y-down pixels.
			float screenTop = screenHeight - 1 - y1;
			float screenBottom = screenHeight - 1 - y0;

			if (outline.a > 0.05f) {
				for (int dy = -1; dy <= 1; dy += 2) {
					for (int dx = -1; dx <= 1; dx += 2) {
						renderer->drawGlyph(
							m_texture,
							x0 + dx,
							screenTop + dy,
							x1 - x0,
							screenBottom - screenTop,
							u0,
							v0,
							u1,
							v1,
							toColor(outline)
						);
					}
				}
			}

			renderer->drawGlyph(
				m_texture, x0, screenTop, x1 - x0, screenBottom - screenTop, u0, v0, u1, v1, toColor(color)
			);
		}

		x += spacing == Adorn::PROPORTIONAL_SPACING ? m_subWidth[static_cast<int>(c)] * scaleX : advance;
	}

	return G3D::Vector2(x - startX, height);
}

AdornGL::AdornGL(const std::shared_ptr<Graphics::Renderer>& renderer, int width, int height)
	: m_renderer(renderer), m_width(width), m_height(height), m_color(G3D::Color4(1.0f, 1.0f, 1.0f, 1.0f))
{
	m_font = std::make_shared<Font>();
	bool fontLoaded = false;
	try {
		fontLoaded = m_font->load(ContentProvider::singleton().getAssetFile("Fonts\\comics.fnt"), renderer.get());
	}
	catch (...) {
		fontLoaded = false;
	}
	if (!fontLoaded) {
		m_font.reset();
	}
}

AdornGL::~AdornGL() = default;

void AdornGL::resize(int width, int height)
{
	m_width = width;
	m_height = height;
}

G3D::ReferenceCountedPointer<TextureProxyBase> AdornGL::createTextureProxy(const std::string& name)
{
	auto proxy = new RBX::RenderNew::TextureProxy(name);
	// GUI images are sampled once, magnified: REPEAT would bleed the
	// opposite edge into border texels.
	proxy->setRepeat(false);
	return proxy;
}

G3D::Rect2D AdornGL::getViewport() const
{
	return G3D::Rect2D::xywh(0.0f, 0.0f, static_cast<float>(m_width), static_cast<float>(m_height));
}

int AdornGL::getWidth() const
{
	return m_width;
}

int AdornGL::getHeight() const
{
	return m_height;
}

void AdornGL::setTexture(int stage, G3D::ReferenceCountedPointer<TextureProxyBase> texture)
{
	(void) stage;
	if (texture.isNull()) {
		m_texture.reset();
		return;
	}
	m_texture = texture->resolveGL(m_renderer);
}

G3D::Rect2D AdornGL::getTextureSize(G3D::ReferenceCountedPointer<TextureProxyBase> texture) const
{
	if (texture.isNull()) {
		return G3D::Rect2D();
	}
	std::shared_ptr<Graphics::Texture> resolved = texture->resolveGL(m_renderer);
	if (!resolved) {
		return G3D::Rect2D();
	}
	return G3D::Rect2D::xywh(0.0f, 0.0f, static_cast<float>(resolved->width()), static_cast<float>(resolved->height()));
}

void AdornGL::line2d(const G3D::Vector2& from, const G3D::Vector2& to, const G3D::Color4& color) const
{
	Graphics::Color4 graphicsColor = toColor(color);
	float dx = to.x - from.x;
	float dy = to.y - from.y;
	bool horizontal = std::abs(dx) >= std::abs(dy);
	float majorFrom = horizontal ? from.x : from.y;
	float majorDelta = horizontal ? dx : dy;
	float minorFrom = horizontal ? from.y : from.x;
	float minorDelta = horizontal ? dy : dx;

	if (minorDelta == 0.0f) {
		Graphics::Rect rect =
			horizontal
				? Graphics::Rect::xyxy(std::min(from.x, to.x), from.y, std::max(from.x, to.x) + 1.0f, from.y + 1.0f)
				: Graphics::Rect::xyxy(from.x, std::min(from.y, to.y), from.x + 1.0f, std::max(from.y, to.y) + 1.0f);
		m_renderer->drawRect(rect, graphicsColor, Graphics::BlendMode::Alpha);
		return;
	}

	int steps = std::max(1, static_cast<int>(std::ceil(std::abs(majorDelta))));
	for (int i = 0; i < steps; ++i) {
		float t0 = static_cast<float>(i) / steps;
		float t1 = static_cast<float>(i + 1) / steps;
		float a0 = majorFrom + majorDelta * t0;
		float a1 = majorFrom + majorDelta * t1;
		float b0 = minorFrom + minorDelta * t0;
		float b1 = minorFrom + minorDelta * t1;
		Graphics::Rect rect =
			horizontal
				? Graphics::Rect::xyxy(std::min(a0, a1), std::min(b0, b1), std::max(a0, a1), std::max(b0, b1) + 1.0f)
				: Graphics::Rect::xyxy(std::min(b0, b1), std::min(a0, a1), std::max(b0, b1) + 1.0f, std::max(a0, a1));
		m_renderer->drawRect(rect, graphicsColor, Graphics::BlendMode::Alpha);
	}
}

void AdornGL::outlineRect2d(const G3D::Rect2D& rect, float thickness, const G3D::Color4& color) const
{
	// OGRE ignores thickness and always draws a 1px perimeter; match it.
	(void) thickness;
	thickness = 1.0f;
	Graphics::Color4 graphicsColor = toColor(color);
	m_renderer->drawRect(
		Graphics::Rect::xywh(rect.x0(), rect.y0(), rect.width(), thickness), graphicsColor, Graphics::BlendMode::Alpha
	);
	m_renderer->drawRect(
		Graphics::Rect::xywh(rect.x0(), rect.y1() - thickness, rect.width(), thickness),
		graphicsColor,
		Graphics::BlendMode::Alpha
	);
	m_renderer->drawRect(
		Graphics::Rect::xywh(rect.x0(), rect.y0(), thickness, rect.height()), graphicsColor, Graphics::BlendMode::Alpha
	);
	m_renderer->drawRect(
		Graphics::Rect::xywh(rect.x1() - thickness, rect.y0(), thickness, rect.height()),
		graphicsColor,
		Graphics::BlendMode::Alpha
	);
}

void AdornGL::rect2d(const G3D::Rect2D& rect, const G3D::Color4& color) const
{
	Graphics::Rect destination = Graphics::Rect::xyxy(rect.x0(), rect.y0(), rect.x1(), rect.y1());
	if (m_texture) {
		m_renderer->drawSprite(
			m_texture,
			destination,
			Graphics::Rect::xyxy(0.0f, 0.0f, 1.0f, 1.0f),
			toColor(color),
			Graphics::BlendMode::Alpha
		);
	}
	else {
		m_renderer->drawRect(destination, toColor(color), Graphics::BlendMode::Alpha);
	}
}

G3D::Vector2 AdornGL::get2DStringBounds(const std::string& s, double size, Spacing spacing) const
{
	if (!m_font) {
		return G3D::Vector2();
	}
	return m_font->bounds(s, size, spacing);
}

G3D::Vector2 AdornGL::drawFont2D(
	const std::string& s,
	const G3D::Vector2& position,
	double size,
	const G3D::Color4& color,
	const G3D::Color4& outline,
	XAlign xAlign,
	YAlign yAlign,
	Spacing spacing
) const
{
	if (!m_font) {
		return G3D::Vector2();
	}
	float y = m_height - 1 - position.y;
	return m_font->draw(
		m_renderer.get(), m_height, s, G3D::Vector2(position.x, y), size, color, outline, xAlign, yAlign, spacing
	);
}

void AdornGL::setObjectToWorldMatrix(const G3D::CoordinateFrame& coord)
{
	m_objectToWorld = coord;
}

void AdornGL::setColor(const G3D::Color4& color)
{
	m_color = color;
}

void AdornGL::ensureShapes()
{
	if (!m_unitCube) {
		std::vector<Graphics::Vertex> vertices;
		std::vector<std::uint32_t> indices;
		const float s = 0.5f;
		addQuad(vertices, indices, {-s, -s, s}, {s, -s, s}, {s, s, s}, {-s, s, s});
		addQuad(vertices, indices, {s, -s, -s}, {-s, -s, -s}, {-s, s, -s}, {s, s, -s});
		addQuad(vertices, indices, {-s, -s, -s}, {-s, -s, s}, {-s, s, s}, {-s, s, -s});
		addQuad(vertices, indices, {s, -s, s}, {s, -s, -s}, {s, s, -s}, {s, s, s});
		addQuad(vertices, indices, {-s, s, s}, {s, s, s}, {s, s, -s}, {-s, s, -s});
		addQuad(vertices, indices, {-s, -s, -s}, {s, -s, -s}, {s, -s, s}, {-s, -s, s});
		Graphics::MeshData cubeData;
		cubeData.vertices = std::move(vertices);
		cubeData.indices = std::move(indices);
		m_unitCube = m_renderer->createMesh(cubeData);
	}

	if (!m_unitSphere) {
		std::vector<Graphics::Vertex> vertices;
		std::vector<std::uint32_t> indices;
		const int segments = 16;
		const int rings = 12;
		for (int ring = 0; ring <= rings; ++ring) {
			float v = static_cast<float>(ring) / rings;
			float phi = v * G3D::pi();
			for (int segment = 0; segment <= segments; ++segment) {
				float u = static_cast<float>(segment) / segments;
				float theta = u * G3D::twoPi();
				float nx = std::sin(phi) * std::cos(theta);
				float ny = std::cos(phi);
				float nz = std::sin(phi) * std::sin(theta);
				vertices.push_back(makeVertex(nx, ny, nz, nx, ny, nz, u, v));
			}
		}
		for (int ring = 0; ring < rings; ++ring) {
			for (int segment = 0; segment < segments; ++segment) {
				std::uint32_t a = ring * (segments + 1) + segment;
				std::uint32_t b = a + 1;
				std::uint32_t c = a + segments + 1;
				std::uint32_t d = c + 1;
				indices.push_back(a);
				indices.push_back(b);
				indices.push_back(c);
				indices.push_back(b);
				indices.push_back(d);
				indices.push_back(c);
			}
		}
		Graphics::MeshData sphereData;
		sphereData.vertices = std::move(vertices);
		sphereData.indices = std::move(indices);
		m_unitSphere = m_renderer->createMesh(sphereData);
	}

	if (!m_unitCylinder) {
		std::vector<Graphics::Vertex> vertices;
		std::vector<std::uint32_t> indices;
		const int segments = 16;
		for (int i = 0; i <= segments; ++i) {
			float t = static_cast<float>(i) / segments;
			float angle = t * G3D::twoPi();
			float y = std::cos(angle);
			float z = std::sin(angle);
			vertices.push_back(makeVertex(-0.5f, y, z, 0.0f, y, z, t, 0.0f));
			vertices.push_back(makeVertex(0.5f, y, z, 0.0f, y, z, t, 1.0f));
		}
		for (int i = 0; i < segments; ++i) {
			std::uint32_t a = i * 2;
			indices.push_back(a);
			indices.push_back(a + 2);
			indices.push_back(a + 1);
			indices.push_back(a + 1);
			indices.push_back(a + 2);
			indices.push_back(a + 3);
		}
		// Caps.
		std::uint32_t centerLeft = static_cast<std::uint32_t>(vertices.size());
		vertices.push_back(makeVertex(-0.5f, 0.0f, 0.0f, -1.0f, 0.0f, 0.0f, 0.5f, 0.5f));
		std::uint32_t centerRight = static_cast<std::uint32_t>(vertices.size());
		vertices.push_back(makeVertex(0.5f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.5f, 0.5f));
		for (int i = 0; i < segments; ++i) {
			std::uint32_t a = i * 2;
			indices.push_back(centerLeft);
			indices.push_back(a + 2);
			indices.push_back(a);
			indices.push_back(centerRight);
			indices.push_back(a + 1);
			indices.push_back(a + 3);
		}
		Graphics::MeshData cylinderData;
		cylinderData.vertices = std::move(vertices);
		cylinderData.indices = std::move(indices);
		m_unitCylinder = m_renderer->createMesh(cylinderData);
	}
}

std::shared_ptr<Graphics::Mesh> AdornGL::shapeCube()
{
	ensureShapes();
	return m_unitCube;
}

std::shared_ptr<Graphics::Mesh> AdornGL::shapeSphere()
{
	ensureShapes();
	return m_unitSphere;
}

std::shared_ptr<Graphics::Mesh> AdornGL::shapeCylinder()
{
	ensureShapes();
	return m_unitCylinder;
}

void AdornGL::box(const G3D::AABox& box, const G3D::Color4& solid, const G3D::Color4& wire)
{
	// The unit cube spans -0.5..0.5, so the scale is the full box size.
	Graphics::Mat4 transform = toMat4(m_objectToWorld) * localTransform(box.center(), box.high() - box.low());
	// OGRE draws boxes with m_unlitMaterial (no blending set, SBT_REPLACE), so
	// the solid alpha is ignored there: forcefield/selection bars at a=0.5
	// render opaque. Match that instead of alpha-blending.
	G3D::Color4 opaque = solid;
	opaque.a = 1.0f;
	m_renderer->drawMesh(shapeCube(), adornMaterial(opaque, Graphics::BlendMode::Alpha), transform);

	if (wire.a > 0.0f) {
		std::vector<Graphics::Vertex> vertices;
		std::vector<std::uint32_t> indices;
		const G3D::Vector3 corners[8] = {
			box.low(),
			G3D::Vector3(box.high().x, box.low().y, box.low().z),
			G3D::Vector3(box.high().x, box.high().y, box.low().z),
			G3D::Vector3(box.low().x, box.high().y, box.low().z),
			G3D::Vector3(box.low().x, box.low().y, box.high().z),
			G3D::Vector3(box.high().x, box.low().y, box.high().z),
			box.high(),
			G3D::Vector3(box.low().x, box.high().y, box.high().z),
		};
		const std::uint32_t edges[24] = {0, 1, 1, 2, 2, 3, 3, 0, 4, 5, 5, 6, 6, 7, 7, 4, 0, 4, 1, 5, 2, 6, 3, 7};
		std::uint32_t color = Graphics::packColor(toColor(wire));
		for (const G3D::Vector3& corner : corners) {
			Graphics::Vertex vertex = makeVertex(corner.x, corner.y, corner.z, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f);
			vertex.color = color;
			vertices.push_back(vertex);
		}
		indices.assign(edges, edges + 24);
		m_renderer->drawLines(vertices, indices, toMat4(m_objectToWorld));
	}
}

void AdornGL::sphere(const G3D::Sphere& sphere, const G3D::Color4& solid, const G3D::Color4& wire)
{
	Graphics::Mat4 transform = toMat4(m_objectToWorld) *
							   localTransform(sphere.center, G3D::Vector3(sphere.radius, sphere.radius, sphere.radius));
	m_renderer->drawMesh(shapeSphere(), adornMaterial(solid, Graphics::BlendMode::Alpha), transform);

	if (wire.a > 0.0f) {
		std::vector<Graphics::Vertex> vertices;
		std::vector<std::uint32_t> indices;
		addSphereWire(vertices, indices, Graphics::packColor(toColor(wire)));
		m_renderer->drawLines(vertices, indices, transform);
	}
}

void AdornGL::explosion(const G3D::Sphere& sphere, const G3D::Color4& solid, const G3D::Color4& wire)
{
	Graphics::Mat4 transform = toMat4(m_objectToWorld) *
							   localTransform(sphere.center, G3D::Vector3(sphere.radius, sphere.radius, sphere.radius));
	m_renderer->drawMesh(shapeSphere(), adornMaterial(solid, Graphics::BlendMode::Additive), transform);

	if (wire.a > 0.0f) {
		std::vector<Graphics::Vertex> vertices;
		std::vector<std::uint32_t> indices;
		addSphereWire(vertices, indices, Graphics::packColor(toColor(wire)));
		m_renderer->drawLines(vertices, indices, transform);
	}
}

void AdornGL::cylinderAlongX(float radius, float length, const G3D::Color4& solid, const G3D::Color4& wire)
{
	Graphics::Mat4 transform =
		toMat4(m_objectToWorld) * localTransform(G3D::Vector3(0.0f, 0.0f, 0.0f), G3D::Vector3(length, radius, radius));
	m_renderer->drawMesh(shapeCylinder(), adornMaterial(solid, Graphics::BlendMode::Alpha), transform);

	if (wire.a > 0.0f) {
		std::vector<Graphics::Vertex> vertices;
		std::vector<std::uint32_t> indices;
		addCylinderWire(vertices, indices, Graphics::packColor(toColor(wire)));
		m_renderer->drawLines(vertices, indices, transform);
	}
}

void AdornGL::ray(const G3D::Ray& ray, const G3D::Color4& color, float scale)
{
	// Same proportions as the OGRE arrow mesh: shaft r=0.05, cone head r=0.15
	// over the last 0.3, total scaled length = |direction| / 1.3 along +Z.
	const float length = ray.direction.magnitude() / 1.3f;
	if (length <= 0.0f) {
		return;
	}
	const G3D::Vector3 axis = ray.direction.direction();
	const G3D::Vector3 reference =
		axis.y > -0.9f && axis.y < 0.9f ? G3D::Vector3(0.0f, 1.0f, 0.0f) : G3D::Vector3(1.0f, 0.0f, 0.0f);
	const G3D::Vector3 side1 = axis.cross(reference).direction();
	const G3D::Vector3 side2 = axis.cross(side1);
	const float radialScale = std::isfinite(scale) && scale > 0.0f ? scale : length * 0.5f;
	const float shaftRadius = 0.05f * radialScale;
	const float coneRadius = 0.15f * radialScale;
	const G3D::Vector3 shaftEnd = ray.origin + axis * length;
	const G3D::Vector3 tip = ray.origin + axis * (length * 1.3f);

	std::vector<Graphics::Vertex> vertices;
	std::vector<std::uint32_t> indices;
	auto addVertex = [&](const G3D::Vector3& position, const G3D::Vector3& normal) {
		vertices.push_back(makeVertex(position.x, position.y, position.z, normal.x, normal.y, normal.z, 0.0f, 0.0f));
		return static_cast<std::uint32_t>(vertices.size() - 1);
	};
	auto ringPoint = [&](const G3D::Vector3& center, float radius, float angle, G3D::Vector3& normal) {
		normal = (side1 * std::cos(angle) + side2 * std::sin(angle)).direction();
		return center + normal * radius;
	};

	const int segments = 12;
	std::vector<std::uint32_t> shaftStart, shaftEndRing, coneBase;
	for (int i = 0; i < segments; ++i) {
		const float angle = 2.0f * G3D::pi() * static_cast<float>(i) / static_cast<float>(segments);
		G3D::Vector3 normal;
		shaftStart.push_back(addVertex(ringPoint(ray.origin, shaftRadius, angle, normal), normal));
		shaftEndRing.push_back(addVertex(ringPoint(shaftEnd, shaftRadius, angle, normal), normal));
		coneBase.push_back(addVertex(ringPoint(shaftEnd, coneRadius, angle, normal), normal));
	}
	const std::uint32_t tipIndex = addVertex(tip, axis);
	const std::uint32_t baseCenter = addVertex(ray.origin, axis * -1.0f);

	for (int i = 0; i < segments; ++i) {
		const int next = (i + 1) % segments;
		indices.insert(indices.end(), {shaftStart[i], shaftStart[next], shaftEndRing[i]});
		indices.insert(indices.end(), {shaftStart[next], shaftEndRing[next], shaftEndRing[i]});
		indices.insert(indices.end(), {coneBase[i], coneBase[next], tipIndex});
		indices.insert(indices.end(), {shaftEndRing[i], coneBase[next], shaftEndRing[next]});
		indices.insert(indices.end(), {shaftEndRing[i], coneBase[i], coneBase[next]});
		indices.insert(indices.end(), {baseCenter, shaftStart[next], shaftStart[i]});
	}

	const Graphics::Color4 graphicsColor = toColor(color);
	m_renderer->drawTriangles(
		vertices,
		indices,
		toMat4(m_objectToWorld),
		graphicsColor,
		graphicsColor.a >= 1.0f ? Graphics::BlendMode::None : Graphics::BlendMode::Alpha
	);
}

void AdornGL::lineSegment(const G3D::LineSegment& segment, const G3D::Color4& color, float scale)
{
	std::vector<Graphics::Vertex> vertices;
	std::vector<std::uint32_t> indices = {0, 1};
	std::uint32_t packed = Graphics::packColor(toColor(color));
	G3D::Vector3 start = segment.point(0);
	G3D::Vector3 end = segment.point(1);
	Graphics::Vertex a = makeVertex(start.x, start.y, start.z, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f);
	Graphics::Vertex b = makeVertex(end.x, end.y, end.z, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f);
	a.color = packed;
	b.color = packed;
	vertices.push_back(a);
	vertices.push_back(b);
	m_renderer->drawLines(vertices, indices, toMat4(m_objectToWorld));
	(void) scale;
}

void AdornGL::axes(const G3D::Color4& x, const G3D::Color4& y, const G3D::Color4& z, float scale)
{
	lineSegment(
		G3D::LineSegment::fromTwoPoints(G3D::Vector3(0.0f, 0.0f, 0.0f), G3D::Vector3(scale, 0.0f, 0.0f)), x, 1.0f
	);
	lineSegment(
		G3D::LineSegment::fromTwoPoints(G3D::Vector3(0.0f, 0.0f, 0.0f), G3D::Vector3(0.0f, scale, 0.0f)), y, 1.0f
	);
	lineSegment(
		G3D::LineSegment::fromTwoPoints(G3D::Vector3(0.0f, 0.0f, 0.0f), G3D::Vector3(0.0f, 0.0f, scale)), z, 1.0f
	);
}

void AdornGL::quad(
	const G3D::Vector3& v0,
	const G3D::Vector3& v1,
	const G3D::Vector3& v2,
	const G3D::Vector3& v3,
	const G3D::Color4& color
)
{
	std::vector<Graphics::Vertex> vertices;
	std::vector<std::uint32_t> indices;
	addQuad(vertices, indices, v0, v1, v2, v3);
	m_renderer->drawTriangles(vertices, indices, toMat4(m_objectToWorld), toColor(color), Graphics::BlendMode::Alpha);
}

} // namespace RBX
