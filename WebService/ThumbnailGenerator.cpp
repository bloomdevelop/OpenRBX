#include "ThumbnailGenerator.h"

#include "View.h"
#include "appdraw/AdornGL.h"
#include "gui/GuiDraw.h"
#include "renderlibnew/Chunk.h"
#include "script/Script.h"
#include "script/ScriptContext.h"
#include "util/ContentProvider.h"
#include "util/Name.h"
#include "util/RunStateOwner.h"
#include "util/base64.hpp"
#include "util/standardout.h"
#include "v8datamodel/DataModel.h"
#include "v8datamodel/Lighting.h"
#include "v8datamodel/ModelInstance.h"
#include "v8datamodel/Selection.h"
#include "v8datamodel/Workspace.h"

#include <G3D/BinaryOutput.h>
#include <G3D/GImage.h>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <rbxgraphics/Renderer.h>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <vector>

const char sThumbnailGenerator[] = "ThumbnailGenerator";

static std::mutex osContextMutex;

static RBX::Reflection::BoundFuncDesc<ThumbnailGenerator, std::string(std::string, int, int, bool), 4> clickFunction(
	&ThumbnailGenerator::click,
	"Click",
	"fileType",
	"width",
	"height",
	"hideSky",
	RBX::Reflection::FunctionDescriptor::NeedTrustedCaller
);

static RBX::Reflection::BoundFuncDesc<ThumbnailGenerator, std::string(std::string, std::string, int, int), 4>
	clickTextureFunction(
		&ThumbnailGenerator::clickTexture,
		"ClickTexture",
		"textureId",
		"fileType",
		"width",
		"height",
		RBX::Reflection::FunctionDescriptor::NeedTrustedCaller
	);

ThumbnailGenerator::ThumbnailGenerator() = default;

static std::string encodeBase64(const G3D::BinaryOutput& output)
{
	const int size = output.size();
	std::string data(static_cast<std::size_t>(size), '\0');
	if (size > 0) {
		std::memcpy(data.data(), output.getCArray(), static_cast<std::size_t>(size));
	}

	std::stringstream stream;
	int state = 0;
	base64<char>().put(data.begin(), data.end(), std::ostreambuf_iterator<char>(stream), state, base64<char>::noline());
	return stream.str();
}

static std::shared_ptr<RBX::Graphics::Renderer> createThumbnailRenderer(int cx, int cy)
{
	std::shared_ptr<RBX::Graphics::Renderer> renderer =
		RBX::Graphics::createOffscreenRenderer(cx, cy, RBX::Graphics::RendererBackend::OpenGL);
	if (!renderer) {
		throw std::runtime_error("ThumbnailGenerator: no offscreen OpenGL renderer available");
	}
	return renderer;
}

// readPixels is bottom-up RGBA8; G3D::GImage encodes top-down RGB or RGBA.
static G3D::GImage captureThumbnail(RBX::Graphics::Renderer& renderer, int cx, int cy, bool alphaChannel)
{
	std::vector<std::uint8_t> rgba(static_cast<std::size_t>(cx) * cy * 4);
	if (!renderer.readPixels(0, 0, cx, cy, rgba)) {
		throw std::runtime_error("ThumbnailGenerator: could not read offscreen pixels");
	}

	G3D::GImage image(cx, cy, alphaChannel ? 4 : 3);
	if (alphaChannel) {
		G3D::GImage::flipRGBAVertical(rgba.data(), image.byte(), cx, cy);
	}
	else {
		std::vector<std::uint8_t> rgb(static_cast<std::size_t>(cx) * cy * 3);
		for (int pixel = 0; pixel < cx * cy; ++pixel) {
			rgb[static_cast<std::size_t>(pixel) * 3 + 0] = rgba[static_cast<std::size_t>(pixel) * 4 + 0];
			rgb[static_cast<std::size_t>(pixel) * 3 + 1] = rgba[static_cast<std::size_t>(pixel) * 4 + 1];
			rgb[static_cast<std::size_t>(pixel) * 3 + 2] = rgba[static_cast<std::size_t>(pixel) * 4 + 2];
		}
		G3D::GImage::flipRGBVertical(rgb.data(), image.byte(), cx, cy);
	}
	return image;
}

static void waitForContent()
{
	while (!RBX::ContentProvider::singleton().isRequestQueueEmpty()) {
		std::this_thread::yield();
	}
}

std::string ThumbnailGenerator::clickTexture(std::string textureId, std::string fileType, int cx, int cy)
{
	try {
		RBX::StandardOut::singleton()->print(
			RBX::MESSAGE_INFO,
			"ThumbnailGenerator::clickTexture(%s, %s, %d, %d)",
			textureId.c_str(),
			fileType.c_str(),
			cx,
			cy
		);

		RBX::ContentProvider::singleton().getContent(textureId);

		G3D::BinaryOutput binaryOutput;
		binaryOutput.setEndian(G3D::G3D_LITTLE_ENDIAN);

		G3D::GImage::Format format = G3D::GImage::stringToFormat(fileType);

		// The offscreen renderer owns a GL context that must be current only on
		// one thread at a time, just like the old OSContext.
		std::scoped_lock lock(osContextMutex);

		std::shared_ptr<RBX::Graphics::Renderer> renderer = createThumbnailRenderer(cx, cy);
		renderer->begin2D(cx, cy);
		{
			RBX::AdornGL adorn(renderer, cx, cy);
			RBX::GuiDrawImage image;
			// Deterministic transparent background: the 2D pass blends over
			// whatever the offscreen target previously contained.
			renderer->drawRect(
				RBX::Graphics::Rect::xyxy(0.0f, 0.0f, static_cast<float>(cx), static_cast<float>(cy)),
				RBX::Graphics::Color4(0.0f, 0.0f, 0.0f, 0.0f),
				RBX::Graphics::BlendMode::None
			);
			if (image.setImage(&adorn, RBX::TextureId(textureId))) {
				RBX::Rect rect(0, 0, cx, cy);
				image.render2d(&adorn, true, rect, RBX::Widget::NOTHING);
			}
		}
		renderer->end2D();

		captureThumbnail(*renderer, cx, cy, true).encode(format, binaryOutput);

		std::string result = encodeBase64(binaryOutput);
		RBX::StandardOut::singleton()->print(RBX::MESSAGE_INFO, "ThumbnailGenerator::click() success");
		return result;
	}
	catch (std::exception& e) {
		RBX::StandardOut::singleton()->print(RBX::MESSAGE_ERROR, e.what());
		throw;
	}
}

std::string ThumbnailGenerator::click(std::string fileType, int cx, int cy, bool hideSky)
{
	try {
		RBX::StandardOut::singleton()->print(
			RBX::MESSAGE_INFO,
			"ThumbnailGenerator::click(%s, %d, %d, %s)",
			fileType.c_str(),
			cx,
			cy,
			hideSky ? "true" : "false"
		);

		G3D::BinaryOutput binaryOutput;
		binaryOutput.setEndian(G3D::G3D_LITTLE_ENDIAN);

		doClick(fileType, cx, cy, hideSky, nullptr);

		waitForContent();

		doClick(fileType, cx, cy, hideSky, &binaryOutput);

		std::string result = encodeBase64(binaryOutput);
		RBX::StandardOut::singleton()->print(RBX::MESSAGE_INFO, "ThumbnailGenerator::click() success");
		return result;
	}
	catch (std::exception& e) {
		RBX::StandardOut::singleton()->print(RBX::MESSAGE_ERROR, e.what());
		throw;
	}
}

void ThumbnailGenerator::doClick(std::string fileType, int cx, int cy, bool hideSky, G3D::BinaryOutput* binaryOutput)
{
	G3D::GImage::Format format = G3D::GImage::stringToFormat(fileType);
	bool alphaChannel = false;

	if (hideSky) {
		RBX::Lighting* lighting = RBX::ServiceProvider::create<RBX::Lighting>(this);
		lighting->suppressSky(true);
		if (format == G3D::GImage::PNG) {
			alphaChannel = true;
			lighting->setClearColor(G3D::Color4(0, 0, 0, 0));
		}
		else {
			lighting->setClearColor(G3D::Color4(1, 1, 1, 1));
		}

		RBX::ServiceProvider::find<RBX::Workspace>(this)->setImageServerView(G3D::Rect2D::xywh(0, 0, cx, cy));
	}

	std::scoped_lock lock(osContextMutex);

	std::shared_ptr<RBX::Graphics::Renderer> renderer = createThumbnailRenderer(cx, cy);
	renderer->begin2D(cx, cy);
	{
		std::unique_ptr<RBX::ViewNew::View> rbxView(
			new RBX::ViewNew::View(RBX::shared_from(static_cast<RBX::DataModel*>(getParent())))
		);
		rbxView->updateSettings(100, 100, false, 10);
		rbxView->setRenderer(renderer);
		rbxView->render(nullptr);
	}
	renderer->end2D();

	G3D::GImage image = captureThumbnail(*renderer, cx, cy, alphaChannel);

	if (binaryOutput) {
		image.encode(format, *binaryOutput);
	}
	else if (hideSky) {
		RBX::ServiceProvider::find<RBX::Workspace>(this)->setImageServerView(G3D::Rect2D::xywh(0, 0, cx, cy));
	}
}

template void RBX::Name::callDoDeclare<sThumbnailGenerator>();
template const RBX::Name& RBX::Name::doDeclare<sThumbnailGenerator>();
template void RBX::Name::callDoDeclare<RBX::sLighting>();
template const RBX::Name& RBX::Name::doDeclare<RBX::sLighting>();
template void RBX::Name::callDoDeclare<RBX::sRunService>();
template const RBX::Name& RBX::Name::doDeclare<RBX::sRunService>();
template void RBX::Name::callDoDeclare<RBX::sModel>();
template const RBX::Name& RBX::Name::doDeclare<RBX::sModel>();
template void RBX::Name::callDoDeclare<RBX::sSelection>();
template const RBX::Name& RBX::Name::doDeclare<RBX::sSelection>();
template void RBX::Name::callDoDeclare<RBX::sScriptContext>();
template const RBX::Name& RBX::Name::doDeclare<RBX::sScriptContext>();
template void RBX::Name::callDoDeclare<RBX::sScript>();
template const RBX::Name& RBX::Name::doDeclare<RBX::sScript>();
template void RBX::Name::callDoDeclare<RBX::sLocalScript>();
template const RBX::Name& RBX::Name::doDeclare<RBX::sLocalScript>();
template void RBX::Name::callDoDeclare<RBX::sWorkspace>();
template const RBX::Name& RBX::Name::doDeclare<RBX::sWorkspace>();

template const RBX::FactoryProduct<ThumbnailGenerator, RBX::Instance, sThumbnailGenerator>::Creator
	RBX::FactoryProduct<ThumbnailGenerator, RBX::Instance, sThumbnailGenerator>::creator;
template const RBX::FactoryProduct<RBX::Lighting, RBX::Instance, RBX::sLighting>::Creator
	RBX::FactoryProduct<RBX::Lighting, RBX::Instance, RBX::sLighting>::creator;
template const RBX::FactoryProduct<RBX::RunService, RBX::Instance, RBX::sRunService>::Creator
	RBX::FactoryProduct<RBX::RunService, RBX::Instance, RBX::sRunService>::creator;
template const RBX::FactoryProduct<RBX::ModelInstance, RBX::PVInstance, RBX::sModel>::Creator
	RBX::FactoryProduct<RBX::ModelInstance, RBX::PVInstance, RBX::sModel>::creator;
template const RBX::FactoryProduct<RBX::Selection, RBX::Instance, RBX::sSelection>::Creator
	RBX::FactoryProduct<RBX::Selection, RBX::Instance, RBX::sSelection>::creator;
template const RBX::FactoryProduct<RBX::ScriptContext, RBX::Instance, RBX::sScriptContext>::Creator
	RBX::FactoryProduct<RBX::ScriptContext, RBX::Instance, RBX::sScriptContext>::creator;
template const RBX::FactoryProduct<RBX::Script, RBX::Instance, RBX::sScript>::Creator
	RBX::FactoryProduct<RBX::Script, RBX::Instance, RBX::sScript>::creator;
template const RBX::FactoryProduct<RBX::LocalScript, RBX::Script, RBX::sLocalScript>::Creator
	RBX::FactoryProduct<RBX::LocalScript, RBX::Script, RBX::sLocalScript>::creator;
