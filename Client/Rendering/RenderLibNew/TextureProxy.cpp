#include "renderlibnew/TextureProxy.h"

#include "util/standardout.h"

#include <G3D/GImage.h>
#include <algorithm>
#include <rbxgraphics/Renderer.h>

namespace RBX::RenderNew {

void TextureProxy::shadePixel(const G3D::Color3uint8& base, G3D::Color3uint8& lighting)
{
	for (int i = 0; i < 3; i++) {
		const int shade = lighting[i];
		float color = base[i];

		if (shade > 130) {
			float a = std::min(float((shade - 128.0) / 128.0), 1.0f);
			color = (1.0 - a) * color + 255.0 * a;
		}
		else if (shade < 126) {
			float a = shade / 128.0;
			a = 0.5 + a * 0.5;
			color = color * a;
		}

		lighting[i] = std::min(255, std::max(0, G3D::iRound(255.0 * pow(color / 255.0, 1.0))));
	}
}

TextureProxyRef TextureProxy::shade(const G3D::Color3& baseColor, const TextureProxyRef& baseTex)
{
	TextureProxy* answer = new TextureProxy(baseTex);

	answer->root = baseTex;
	answer->shadeColor = baseColor;
	answer->shadeTexture = this;

	return answer;
}

TextureProxy::~TextureProxy()
{
	if (m_glTexture && m_glRenderer) {
		m_glRenderer->releaseTexture(m_glTexture);
	}
}

bool TextureProxy::prepareGLTexture(const std::shared_ptr<RBX::Graphics::Renderer>& renderer)
{
	if (m_glTexture && m_glRenderer && m_glRenderer != renderer) {
		// The texture belongs to another context/device; free it there before rebuilding.
		m_glRenderer->releaseTexture(m_glTexture);
		m_glTexture.reset();
		m_glRenderer.reset();
	}
	m_glRenderer = renderer;
	return static_cast<bool>(m_glTexture);
}

std::shared_ptr<RBX::Graphics::Texture> TextureProxy::resolveGL(
	const std::shared_ptr<RBX::Graphics::Renderer>& renderer
)
{
	if (!renderer) {
		return m_glTexture;
	}
	if (prepareGLTexture(renderer)) {
		return m_glTexture;
	}

	try {
		if (!shadeTexture.isNull()) {
			G3D::GImage image(shadeTexture->filename, G3D::GImage::AUTODETECT);
			if (image.channels == 3 || image.channels == 4) {
				G3D::Color3uint8 colorTable[256];
				for (int i = 0; i < 256; ++i) {
					colorTable[i] = G3D::Color3uint8(i, i, i);
					shadePixel(G3D::Color3uint8(shadeColor), colorTable[i]);
				}

				for (int y = 0; y < image.height; ++y) {
					for (int x = 0; x < image.width; ++x) {
						if (image.channels == 3) {
							G3D::Color3uint8& pixel = image.pixel3(x, y);
							pixel = colorTable[pixel.r];
						}
						else {
							// Shade RGB from the red channel like the legacy path, keep alpha.
							G3D::Color4uint8& pixel = image.pixel4(x, y);
							const G3D::Color3uint8 shaded = colorTable[pixel.r];
							pixel.r = shaded.r;
							pixel.g = shaded.g;
							pixel.b = shaded.b;
						}
					}
				}

				RBX::Graphics::TextureDesc desc;
				desc.width = image.width;
				desc.height = image.height;
				desc.format =
					image.channels == 4 ? RBX::Graphics::TextureFormat::RGBA8 : RBX::Graphics::TextureFormat::RGB8;
				desc.channels = image.channels;
				// GImage rows are top-down, as in the legacy loader; no vertical flip.
				desc.pixels = image.byte();
				desc.generateMipmaps = true;
				desc.repeat = m_repeat;
				m_glTexture = renderer->createTexture(desc);
			}
			else {
				m_glTexture = renderer->loadTexture(shadeTexture->filename, m_repeat, true);
			}
		}
		else {
			m_glTexture = renderer->loadTexture(filename, m_repeat, true);
		}

		if (m_glTexture) {
			root = nullptr;
			shadeTexture = nullptr;
		}
		// Terminal either way, like resolve(): retrying a missing file every frame is a load storm.
		loaded = true;
	}
	catch (const std::exception& e) {
		loaded = true;
		StandardOut::singleton()->print(MESSAGE_WARNING, "Failed to load texture %s: %s", filename.c_str(), e.what());
	}
	catch (...) {
		loaded = true;
		StandardOut::singleton()->print(MESSAGE_WARNING, "Failed to load texture %s", filename.c_str());
	}

	return m_glTexture;
}

G3D::Vector2 TextureProxy::getSize()
{
	G3D::Vector2 size;

	if (m_glTexture) {
		size.x = static_cast<float>(m_glTexture->width());
		size.y = static_cast<float>(m_glTexture->height());
	}
	else {
		size.y = 0;
		size.x = 0;
	}

	return size;
}

TextureProxyRef TextureProxy::alphaOnlyVersion()
{
	return new TextureProxy(this);
}

} // namespace RBX::RenderNew
