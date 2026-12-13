#include "RobloxWnd.h"

#include "LogManager.h"
#include "NativeInput.h"
#include "RenderSettings.h"
#include "Roblox.h"
#include "SystemMessageBox.h"
#include "View.h"
#include "Workspace.h"
#include "appdraw/AdornGL.h"
#include "network/Players.h"
#include "rbxgraphics/Renderer.h"
#include "reflection/enumconverter.h"
#include "renderlib/Profiler.h"
#include "renderlib/RenderStats.h"
#include "renderlibnew/Chunk.h"
#include "util/FrameInterpolator.h"
#include "util/RunStateOwner.h"
#include "util/Timer.h"
#include "util/Utilities.h"
#include "util/scopedassign.h"
#include "util/standardout.h"
#include "v8datamodel/Camera.h"
#include "v8datamodel/GlobalSettings.h"
#include "v8datamodel/Stats.h"
#include "v8datamodel/TimeState.h"
#include "v8datamodel/UserController.h"

#include <GLG3D/DXCaps.h>
#include <QCoreApplication>
#include <algorithm>
#include <cstdio>
#include <set>
#include <stdexcept>
#include <vector>

#ifndef _WIN32
#include "InputDevice.h"

#include <QGuiApplication>
#include <QMouseEvent>
#include <QResizeEvent>
#include <QTimer>
#include <QWheelEvent>
#include <qguiapplication_platform.h>
#endif

static RBX::Graphics::RendererBackend backendForMode(CRenderSettings::GraphicsMode mode)
{
	if (mode == CRenderSettings::c_graphicsModeGLES) {
		return RBX::Graphics::RendererBackend::GLES;
	}
	if (mode == CRenderSettings::c_graphicsModeVulkan) {
		static bool warned = false;
		if (!warned) {
			warned = true;
			RBX::StandardOut::singleton()->print(
				RBX::MESSAGE_WARNING, "Vulkan lacks full renderer parity; falling back to OpenGL"
			);
		}
		return RBX::Graphics::RendererBackend::OpenGL;
	}
	// Every legacy mode now resolves to the OpenGL backend.
	return RBX::Graphics::RendererBackend::OpenGL;
}

static std::mutex throttleMutex;

static std::set<CRobloxWnd*> idleWindows;

class RenderFrame
{
public:
	RenderFrame(RBX::DataModel* dataModel)
	{
		dataModel->timeState->frame();

		if (RBX::RunService* runService = dataModel->find<RBX::RunService>()) {
			RBX::FrameInterpolator::beginRender(
				runService->getStepCount(), runService->getStepTime(), runService->getPeriod()
			);
		}
	}

	~RenderFrame() { RBX::FrameInterpolator::endRender(); }
};

class ScopedStopwatch
{
public:
	ScopedStopwatch(G3D::Stopwatch& stopwatch) : m_stopwatch(&stopwatch) { stopwatch.tick(); }

	~ScopedStopwatch() { m_stopwatch->tock(); }

private:
	G3D::Stopwatch* m_stopwatch;
};

static void runViewValid(RBX::DataModel* dataModel, RBX::IRunView* runView)
{
	if (dataModel) {
		dataModel->create<RBX::RunService>()->runViewValid(runView);
	}
}

static void removeRunView(RBX::DataModel* dataModel, RBX::IRunView* runView)
{
	if (dataModel) {
		dataModel->create<RBX::RunService>()->removeRunView(runView);
	}
}

void CRobloxWnd::resizeRbxGfx(int cx, int cy)
{
	// cx/cy are physical (device) pixels: the renderer and its child
	// window work in device pixels, while Adorn/GUI layout is in
	// device-independent pixels.
	if (!m_renderer) {
		return;
	}
	m_renderer->resize(cx, cy);
	if (RBX::AdornGL* adorn = dynamic_cast<RBX::AdornGL*>(m_adorn.get())) {
		const double dpr = devicePixelRatioF();
		adorn->resize(
			std::max(1, static_cast<int>(std::lround(cx / dpr))),
			std::max(1, static_cast<int>(std::lround(cy / dpr)))
		);
	}
}

void CRobloxWnd::createRbxGfxView()
{
	std::unique_ptr<RBX::ViewNew::View> view(new RBX::ViewNew::View(m_dataModel));
	view->setRenderer(m_renderer);
	m_view = std::move(view);
	m_adorn.reset(new RBX::AdornGL(m_renderer, width(), height()));
}

void CRobloxWnd::buildGui()
{
	m_dataModel->buildGui(m_adorn.get());
}

#ifdef _WIN32
bool CRobloxWnd::nativeEvent(const QByteArray& eventType, void* message, qintptr* result)
{
	if (!m_created) {
		return QWidget::nativeEvent(eventType, message, result);
	}

	MSG* msg = static_cast<MSG*>(message);
	HWND hwnd = msg->hwnd;
	bool handled;

	if (msg->message == NativeInput::focusViewportMessage) {
		setFocus();
		*result = 0;
		return true;
	}

	if (m_userInput && m_userInput->isMouseAcquired()) {
		switch (msg->message) {
		case WM_MOUSEWHEEL:
			*result = SendMessageW(GetAncestor(hwnd, GA_ROOT), msg->message, msg->wParam, msg->lParam);
			return true;
		case WM_MOUSEMOVE:
		case WM_LBUTTONDOWN:
		case WM_LBUTTONUP:
		case WM_LBUTTONDBLCLK:
		case WM_RBUTTONDOWN:
		case WM_RBUTTONUP:
		case WM_RBUTTONDBLCLK:
		case WM_MBUTTONDOWN:
		case WM_MBUTTONUP:
		case WM_MBUTTONDBLCLK:
			*result = 0;
			return true;
		case WM_SETCURSOR:
			SetCursor(nullptr);
			*result = TRUE;
			return true;
		}
	}

	switch (msg->message) {
	case WM_CREATE:
		return false;
	case WM_DESTROY:
		OnDestroy();
		return false;
	case WM_ERASEBKGND:
		*result = TRUE;
		return true;
	case WM_PAINT:
		OnPaint();
		*result = 0;
		return true;
	case WM_SIZE:
		OnSize(LOWORD(msg->lParam), HIWORD(msg->lParam));
		return false;
	case WM_TIMER:
		OnTimer(static_cast<unsigned>(msg->wParam));
		*result = 0;
		return true;
	case WM_WINDOWPOSCHANGING:
	case WM_CLOSE:
		swapBuffers();
		return false;
	case WM_KEYDOWN:
	case WM_KEYUP:
	case WM_CHAR:
	case WM_SYSKEYDOWN:
	case WM_SYSKEYUP:
	case WM_SYSCHAR:
		if (m_userInput && msg->message == WM_KEYDOWN) {
			m_userInput->processMessage(msg->message, static_cast<int>(msg->wParam), msg->lParam);
		}
		*result = SendMessageW(GetAncestor(hwnd, GA_ROOT), msg->message, msg->wParam, msg->lParam);
		return true;
	case WM_LBUTTONDOWN:
	case WM_RBUTTONDOWN:
		setFocus();
		[[fallthrough]];
	case WM_MOUSEMOVE:
	case WM_MOUSEWHEEL:
		handled = true;
		*result = 0;
		break;
	case WM_LBUTTONUP:
	case WM_LBUTTONDBLCLK:
	case WM_RBUTTONUP:
	case WM_RBUTTONDBLCLK:
		handled = false;
		*result = 0;
		break;
	default:
		return false;
	}

	if (m_dataModel) {
		if (m_userInput) {
			m_userInput->processMessage(msg->message, static_cast<int>(msg->wParam), msg->lParam);
		}
		InvalidateRect(hwnd, nullptr, TRUE);
	}

	return handled;
}
#else
void CRobloxWnd::paintEvent(QPaintEvent* event)
{
	OnPaint();
}

void CRobloxWnd::resizeEvent(QResizeEvent* event)
{
	QWidget::resizeEvent(event);
	if (m_created) {
		// Qt sizes are device-independent; the renderer wants device pixels.
		const double dpr = devicePixelRatioF();
		OnSize(
			std::max(1, static_cast<int>(std::lround(event->size().width() * dpr))),
			std::max(1, static_cast<int>(std::lround(event->size().height() * dpr)))
		);
	}
}

void CRobloxWnd::processMouse(RBX::UIEvent::EventType eventType, QMouseEvent* event, bool handled)
{
	if (!m_created) {
		return;
	}
	if (m_userInput && m_userInput->isMouseAcquired()) {
		event->accept();
		if (event->type() != QEvent::MouseMove) {
			InputEvent::Button button = event->button() == Qt::LeftButton    ? InputEvent::LeftButton
										: event->button() == Qt::RightButton ? InputEvent::RightButton
																			 : InputEvent::OtherButton;
			InputDevice::postMouseButton(button, event->type() != QEvent::MouseButtonRelease);
		}
		return;
	}
	if (handled) {
		event->accept();
	}
	else {
		event->ignore();
	}
	if (m_dataModel) {
		if (m_userInput && eventType != RBX::UIEvent::NO_EVENT) {
			// Adorn/GUI coordinates are device-independent pixels, which is
			// what Qt reports here; do not scale to device pixels.
			QPointF position = event->position();
			m_userInput->mouseMessage(eventType, G3D::Vector2(position.x(), position.y()));
		}
		update();
	}
}

void CRobloxWnd::mousePressEvent(QMouseEvent* event)
{
	RBX::UIEvent::EventType eventType = RBX::UIEvent::NO_EVENT;
	if (event->button() == Qt::LeftButton) {
		eventType = RBX::UIEvent::MOUSE_LEFT_BUTTON_DOWN;
	}
	else if (event->button() == Qt::RightButton) {
		eventType = RBX::UIEvent::MOUSE_RIGHT_BUTTON_DOWN;
	}
	if (eventType != RBX::UIEvent::NO_EVENT && !(m_userInput && m_userInput->isMouseAcquired())) {
		setFocus();
	}
	processMouse(eventType, event, true);
}

void CRobloxWnd::mouseReleaseEvent(QMouseEvent* event)
{
	RBX::UIEvent::EventType eventType = RBX::UIEvent::NO_EVENT;
	if (event->button() == Qt::LeftButton) {
		eventType = RBX::UIEvent::MOUSE_LEFT_BUTTON_UP;
	}
	else if (event->button() == Qt::RightButton) {
		eventType = RBX::UIEvent::MOUSE_RIGHT_BUTTON_UP;
	}
	processMouse(eventType, event, false);
}

void CRobloxWnd::mouseDoubleClickEvent(QMouseEvent* event)
{
	processMouse(RBX::UIEvent::NO_EVENT, event, false);
}

void CRobloxWnd::mouseMoveEvent(QMouseEvent* event)
{
	processMouse(RBX::UIEvent::MOUSE_MOVE, event, true);
}

void CRobloxWnd::wheelEvent(QWheelEvent* event)
{
	if (!m_created) {
		event->ignore();
		return;
	}
	event->accept();
	if (m_userInput && m_userInput->isMouseAcquired()) {
		InputDevice::postMouseWheel(event->angleDelta().y() / 120.0f);
		return;
	}
	if (m_dataModel) {
		if (m_userInput) {
			// Adorn/GUI coordinates are device-independent pixels, which is
			// what Qt reports here; do not scale to device pixels.
			QPointF position = event->position();
			m_userInput->mouseWheel(event->angleDelta().y() > 0, G3D::Vector2(position.x(), position.y()));
		}
		update();
	}
}

void CRobloxWnd::keyPressEvent(QKeyEvent* event)
{
	if (m_userInput) {
		m_userInput->keyPressed();
	}
	event->ignore();
}

#endif

void CRobloxWnd::setActive(bool active)
{
	if (!active && m_userInput) {
		m_userInput->onDeactivate();
	}
}

void CRobloxWnd::focusInEvent(QFocusEvent* event)
{
	QWidget::focusInEvent(event);
	OnSetFocus();
}

void CRobloxWnd::focusOutEvent(QFocusEvent* event)
{
	QWidget::focusOutEvent(event);
	OnKillFocus();
}

void CRobloxWnd::OnSetFocus()
{
	if (m_userInput) {
		m_userInput->setFocused(true);
	}
}

void CRobloxWnd::AdjustThrottle(double frameRate)
{
	std::scoped_lock lock(throttleMutex);
	m_throttle = frameRate;
}

void CRobloxWnd::destroyGraphics()
{
	if (!m_renderer) {
		return;
	}
	m_adorn.reset();
	m_view.reset();
	// No shutdown() here: textures/meshes in the DataModel may still hold
	// shared refs to this renderer and release through it during their own
	// destruction. ~Renderer (last ref) shuts the backend down.
	m_renderer.reset();
}

void CRobloxWnd::swapBuffers()
{
	// The renderer presents the frame at the end of renderRbxGfx().
}

void CRobloxWnd::OnKillFocus()
{
	swapBuffers();
	if (m_userInput) {
		m_userInput->setFocused(false);
	}
}

CRobloxWnd::CRobloxWnd(bool alpha, QWidget* parent)
	: QWidget(parent), m_workspace(nullptr), m_firstFrame(true), m_alpha(alpha), m_rendering(false),
	  m_swapPending(false), m_swapImmediately(true), m_throttle(666.0),
	  m_profiler(new RBX::Profiling::CodeProfiler("Render")), m_created(false)
{
	m_graphicsMode = CRenderSettings::singleton().getLatchedGraphicsMode();

	setWindowFlag(Qt::MSWindowsOwnDC);
	setAttribute(Qt::WA_NativeWindow);
	setAttribute(Qt::WA_PaintOnScreen);
	setAttribute(Qt::WA_NoSystemBackground);
	setAttribute(Qt::WA_OpaquePaintEvent);
	setFocusPolicy(Qt::StrongFocus);
	setCursor(Qt::ArrowCursor);
#ifndef _WIN32
	setMouseTracking(true);
#endif
	resize(std::max(width(), 100), std::max(height(), 100));
}

CRobloxWnd::~CRobloxWnd()
{
	OnDestroy();
	setWorkspace(nullptr);
}

void CRobloxWnd::InvalidateRunView()
{
	if (m_created) {
#ifdef _WIN32
		InvalidateRgn(reinterpret_cast<HWND>(winId()), nullptr, FALSE);
#else
		QMetaObject::invokeMethod(this, [this]() { update(); }, Qt::QueuedConnection);
#endif
	}
}

void CRobloxWnd::applyThrottle()
{
	double frameRate;
	{
		std::scoped_lock lock(throttleMutex);
		if (m_throttle == 666.0) {
			return;
		}
		frameRate = m_throttle;
		m_throttle = 666.0;
	}

	if (m_view.get() == nullptr || m_dataModel == nullptr) {
		return;
	}

	RBX::DataModel::Lock lock(m_dataModel);

	float shadingQuality = m_view->getShadingQuality();
	float meshDetail = m_view->getMeshDetail();
	if (frameRate < -0.01) {
		shadingQuality *= 0.8f;
		meshDetail *= 0.8f;
	}
	else if (frameRate > 0.002) {
		shadingQuality = shadingQuality * 1.05f + 1.0f;
		meshDetail = meshDetail * 1.05f + 1.0f;
	}

	shadingQuality = std::min(shadingQuality, CRenderSettings::singleton().getMaxShadingQuality());
	shadingQuality = std::max(shadingQuality, CRenderSettings::singleton().getMinShadingQuality());
	meshDetail = std::min(meshDetail, CRenderSettings::singleton().getMaxMeshDetail());
	meshDetail = std::max(meshDetail, CRenderSettings::singleton().getMinMeshDetail());

	if (m_dataModel->getWorkspace() && m_dataModel->getWorkspace()->getCamera()) {
		const G3D::CoordinateFrame& cameraFrame = m_dataModel->getWorkspace()->getCamera()->getCameraCoordinateFrame();
		float distance =
			(cameraFrame.translation - m_dataModel->getWorkspace()->getCamera()->getCameraFocus().translation).length();
		m_view->updateSettings(shadingQuality, meshDetail, RBX::ViewBase::getShadowsEnabled(), distance);
	}
}

void CRobloxWnd::OnTimer(unsigned nIDEvent)
{
	switch (nIDEvent) {
	case 0:
		swapBuffers();
		applyThrottle();
		break;
	case 1:
		if (m_dataModel && m_userInput) {
			m_userInput->onTimer();
		}
		break;
	}
}

void CRobloxWnd::createRbxGfx(int cx, int cy)
{
	if (cx <= 0) {
		cx = width();
	}
	if (cy <= 0) {
		cy = height();
	}
	cx = std::max(cx, 1);
	cy = std::max(cy, 1);

	const RBX::Graphics::RendererBackend requested = backendForMode(m_graphicsMode);
	const RBX::Graphics::RendererBackend candidates[] = {
		requested,
		RBX::Graphics::RendererBackend::OpenGL,
		RBX::Graphics::RendererBackend::GLES,
	};
	for (std::size_t i = 0; i < 3; ++i) {
		const RBX::Graphics::RendererBackend backend = candidates[i];
		bool duplicate = false;
		for (std::size_t j = 0; j < i; ++j) {
			if (candidates[j] == backend) {
				duplicate = true;
				break;
			}
		}
		if (duplicate) {
			continue;
		}

		std::shared_ptr<RBX::Graphics::Renderer> renderer(RBX::Graphics::createRenderer(backend));
		if (!renderer) {
			continue;
		}
		const int samples =
			CRenderSettings::singleton().m_antialiasingMode == CRenderSettings::c_antialiasingModeOn ? 4 : 0;
		if (renderer->attach(reinterpret_cast<void*>(winId()), cx, cy, samples)) {
			if (!renderer->supportsFullParity()) {
				RBX::StandardOut::singleton()->print(
					RBX::MESSAGE_WARNING, "%s lacks full renderer parity; skipping", renderer->backendName().c_str()
				);
				renderer->shutdown();
				continue;
			}
			m_renderer = std::move(renderer);
			RBX::StandardOut::singleton()->print(
				RBX::MESSAGE_INFO, "Using %s renderer", m_renderer->backendName().c_str()
			);
			break;
		}
		RBX::StandardOut::singleton()->print(
			RBX::MESSAGE_WARNING, "%s failed to initialize", RBX::Graphics::backendName(backend)
		);
	}
	if (!m_renderer) {
		throw std::runtime_error("Graphics failed to initialize: no renderer backend available");
	}

	const int videoMemory = static_cast<int>(G3D::DXCaps::videoMemorySize());
	bool bevels;
	switch (CRenderSettings::singleton().m_bevelMode) {
	case CRenderSettings::c_bevelModeAutomatic:
		bevels = videoMemory >= 100000000;
		break;
	case CRenderSettings::c_bevelModeOn:
		bevels = true;
		break;
	default:
		bevels = false;
		break;
	}
	RBX::ViewNew::setBevelsEnabled(bevels);
}

bool CRobloxWnd::create()
{
#ifdef _WIN32
	HWND hwnd = reinterpret_cast<HWND>(winId());
	SetClassLongPtrA(hwnd, GCL_STYLE, CS_DBLCLKS | CS_HREDRAW | CS_VREDRAW | CS_OWNDC);
	RECT rect;
	GetClientRect(hwnd, &rect);
	int cy = rect.bottom - rect.top;
	int cx = rect.right - rect.left;
#else
	winId();
	const double dpr = devicePixelRatioF();
	int cy = std::max(1, static_cast<int>(std::lround(height() * dpr)));
	int cx = std::max(1, static_cast<int>(std::lround(width() * dpr)));
#endif

	try {
		createRbxGfx(cx, cy);
	}
	catch (std::exception& e) {
		SystemMessageBox::warning(nullptr, "Roblox", QStringLiteral("Unable to run Roblox.\n\n%1").arg(e.what()));
		return false;
	}

#ifdef _WIN32
	SetTimer(hwnd, 0, 200, nullptr);
	SetTimer(hwnd, 1, 100, nullptr);
#else
	m_frameTimer = new QTimer(this);
	connect(m_frameTimer, &QTimer::timeout, this, [this]() { OnTimer(0); });
	m_frameTimer->start(200);
	m_inputTimer = new QTimer(this);
	connect(m_inputTimer, &QTimer::timeout, this, [this]() { OnTimer(1); });
	m_inputTimer->start(100);
#endif
	idleWindows.insert(this);
	m_created = true;
#ifndef _WIN32
	{
		const double dpr = devicePixelRatioF();
		OnSize(
			std::max(1, static_cast<int>(std::lround(width() * dpr))),
			std::max(1, static_cast<int>(std::lround(height() * dpr)))
		);
	}
#endif
	return true;
}

void CRobloxWnd::OnSize(int cx, int cy)
{
	if (cx > 0 && cy > 0 && cx <= 0x2000 && cy <= 0x2000) {
		resizeRbxGfx(cx, cy);
	}
}

void CRobloxWnd::renderRbxGfx(bool draw2d)
{
	if (!m_renderer || !m_view || !m_dataModel) {
		return;
	}

	m_renderer->begin2D(width(), height());
	{
		ScopedStopwatch cpuTimer(m_view->getRenderStats().cpuRenderTotal);
		RBX::DataModel::Lock lock(m_dataModel);
		RenderFrame frame(m_dataModel.get());
		if (draw2d) {
			m_dataModel->renderPass2d(m_adorn.get(), this);
		}
		m_dataModel->renderPass3dAdorn(m_adorn.get());
		m_adorn->prepareRenderPass();
		m_view->render(nullptr);
		m_adorn->finishRenderPass();
		m_renderer->end2D();
	}
	m_renderer->swapBuffers();
	runViewValid(m_dataModel.get(), this);
}

void CRobloxWnd::render(bool draw2d)
{
	if (m_rendering) {
		return;
	}
	RBX::ScopedAssign<bool> rendering(m_rendering, true);
	if (!m_dataModel) {
		glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		if (m_renderer) {
			m_renderer->swapBuffers();
		}
	}
	else if (!m_view.get()) {
		runViewValid(m_dataModel.get(), this);
	}
	else {
		renderRbxGfx(draw2d);
	}
}

bool CRobloxWnd::paintRbxGfx()
{
	render(true);
	return true;
}

void CRobloxWnd::OnPaint()
{
	if (!m_created) {
#ifdef _WIN32
		HWND hwnd = reinterpret_cast<HWND>(winId());
		PAINTSTRUCT ps;
		BeginPaint(hwnd, &ps);
		EndPaint(hwnd, &ps);
#endif
		return;
	}

	bool painted = paintRbxGfx();
	if (!painted && m_dataModel) {
		runViewValid(m_dataModel.get(), this);
	}
}

bool CRobloxWnd::isIdleActive() const
{
	return idleWindows.contains(const_cast<CRobloxWnd*>(this)) && m_dataModel && isVisible() &&
		   !window()->isMinimized();
}

bool CRobloxWnd::hasActiveWindow()
{
	return std::any_of(idleWindows.begin(), idleWindows.end(), [](CRobloxWnd* window) {
		return window->isIdleActive();
	});
}

bool CRobloxWnd::renderIdle(double& wait)
{
	std::vector<CRobloxWnd*> windows(idleWindows.begin(), idleWindows.end());
	bool active = false;
	bool rendered = false;
	for (CRobloxWnd* window : windows) {
		if (!idleWindows.contains(window) || !window->isIdleActive()) {
			continue;
		}

		active = true;
		// Render every vsync: waiting for the 30 Hz sim step here stalls presentation
		// when the sim thread is late, producing dropped frames. Interpolation clamps.
#ifdef _WIN32
		RedrawWindow(reinterpret_cast<HWND>(window->winId()), nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
#else
		window->repaint();
#endif
		rendered = true;
	}

	wait = 0.0;
	if (active && !rendered) {
		double remaining = RBX::FrameInterpolator::getNextStepTime() - RBX::getRealTime();
		wait = remaining > 0.0 ? remaining : 0.0005;
	}

	return active;
}

std::string CRobloxWnd::getMetric(const std::string& metric) const
{
	if (metric == "graphicsMode") {
		return RBX::Reflection::EnumDesc<CRenderSettings::GraphicsMode>::singleton().convertToString(m_graphicsMode);
	}

	if (metric == "FRM") {
		return CRenderSettings::singleton().m_frameRateManagerMode == CRenderSettings::c_frameRateManagerModeOff ? "Off"
																												 : "On";
	}

	if (metric == "Shadows") {
		return !m_renderer ? "?" : (RBX::ViewBase::getShadowsEnabled() ? "On" : "Off");
	}

	if (metric == "antiAliasing") {
		return !m_renderer ? "N/A" : (m_renderer->samples() > 0 ? "On" : "Off");
	}

	if (metric == "bevels") {
		return !m_renderer ? "N/A" : (RBX::ViewNew::getBevelsEnabled() ? "On" : "Off");
	}

	if (metric == "videoMemory") {
		return RBX::StringConverter<int>::convertToString(static_cast<int>(G3D::DXCaps::videoMemorySize()));
	}

	if (metric == "GfxTime") {
		if (!m_renderer || !m_view) {
			return "?";
		}
		float ms = m_view->getRenderStats().cpuRenderTotal.elapsedTime() * 1000.0f;
		double fps = ms >= 1.0 ? 1000.0 / ms : 1000.0;

		char buffer[256];
		std::snprintf(buffer, sizeof(buffer), "%.1fms (%.1ffps)", ms, fps);
		return buffer;
	}

	return "";
}

CRobloxWnd::RenderStatsItem::RenderStatsItem(RenderStats* stats)
{
	m_stats = stats;
	createBoundChildItem("2D CPU Render", stats->render2D);

	RBX::Stats::Item* total = createBoundChildItem("3D CPU Total", stats->cpuRenderTotal);
	total->createBoundChildItem("CPU Shadow", stats->cpuShadow);
	total->createBoundChildItem("computeProxyArrays", stats->computeProxyArrays);
	total->createBoundChildItem("Sort", stats->sort);
	total->createBoundChildItem("Proxy count", stats->diffuseProxyCount);

	RBX::Stats::Item* triangles = total->createBoundChildItem("Total Triangles", stats->totalTriangles);
	triangles->createBoundChildItem("Ambient + Unshadowed", stats->unshadowedTriangles);
	triangles->createBoundChildItem("Mark Shadows", stats->markShadowsTriangles);
	triangles->createBoundChildItem("Shadowed Light", stats->shadowedLightTriangles);

	createBoundChildItem("SwapBuffer", stats->swapBuffer);

	m_aggregation = createChildItem("Aggregation");
	m_aggregation->createBoundChildItem("Total Chunks", RenderStats::chunkCount);
	m_aggregation->createBoundChildItem("Aggregated Chunks", RenderStats::aggregatedChunkCount);
	m_aggregation->createBoundChildItem("AggregateChunks", RenderStats::aggregateChunkCount);

	RBX::Stats::Item* memory = createChildItem("Memory");
	m_textureMemory = memory->createChildItem("Tex");
	m_varMemory = memory->createChildItem("VAR");
	m_videoMemory = memory->createChildItem("Video");

	RBX::Stats::Item* stateChanges = createChildItem("State Changes");
	m_majorStateChanges = stateChanges->createChildItem("Major");
	m_minorStateChanges = stateChanges->createChildItem("Minor");
}

void CRobloxWnd::RenderStatsItem::update()
{
	int chunkCount = RenderStats::chunkCount;
	if (chunkCount == 0) {
		m_aggregation->setValue(0.0, "n/a");
	}
	else if (RenderStats::aggregateChunkCount == 0) {
		m_aggregation->formatValue(0.0, "%.0f%%, %.2g", 0.0, 1.0);
	}
	else {
		float total = chunkCount;
		float rendered = RenderStats::aggregateChunkCount - RenderStats::aggregatedChunkCount + chunkCount;
		float ratio = (total - rendered) / (total - 1.0);
		m_aggregation->formatValue(ratio, "%.0f%%, %.2g", ratio * 100.0, total / rendered);
	}

	m_majorStateChanges->formatValue(
		m_stats->majorGLStateChanges, "%d/%d", m_stats->majorGLStateChanges, m_stats->majorStateChanges
	);
	m_minorStateChanges->formatValue(
		m_stats->minorGLStateChanges, "%d/%d", m_stats->minorGLStateChanges, m_stats->minorStateChanges
	);

	m_textureMemory->setValue(0.0, "n/a");
	m_varMemory->setValue(0.0, "n/a");
	m_videoMemory->formatMem(G3D::DXCaps::videoMemorySize());
}

void CRobloxWnd::setWorkspace(CWorkspace* workspace)
{
	if (workspace != m_workspace) {
		if (m_dataModel) {
			RBX::DataModel::Lock lock(m_dataModel);
			if (m_renderStatsItem) {
				m_renderStatsItem->setParent(nullptr);
				m_renderStatsItem.reset();
			}
			if (RBX::ControllerService* controllers = m_dataModel->find<RBX::ControllerService>()) {
				controllers->setHardwareDevice(nullptr);
			}
			m_view.reset();
			removeRunView(m_dataModel.get(), this);
			m_userInput.reset();
		}

		m_workspace = workspace;
		if (workspace) {
			m_dataModel = workspace->dataModel();
		}
		else {
			m_dataModel.reset();
		}

		if (m_dataModel) {
			m_userInput.reset(new UserInput(winId(), m_dataModel.get()));

			RBX::DataModel::Lock lock(m_dataModel);
			CRenderSettings::singleton().updateQualityProfile(false);
			createRbxGfxView();
			m_userInput->init(m_adorn.get());
			AdjustThrottle(0.0);
			applyThrottle();

			m_dataModel->create<RBX::ControllerService>()->setHardwareDevice(m_userInput.get());
			RBX::Stats::StatsService* stats = m_dataModel->create<RBX::Stats::StatsService>();

			m_renderStatsItem = RBX::Creatable<RBX::Instance>::create<RenderStatsItem>(&m_view->getRenderStats());
			m_renderStatsItem->setName("Render");
			m_renderStatsItem->setParent(stats);
			m_renderStatsItem->createBoundChildItem(*m_profiler);

			m_dataModel->create<RBX::RunService>()->addRunView(this);
		}
	}
	if (m_created) {
#ifdef _WIN32
		InvalidateRect(reinterpret_cast<HWND>(winId()), nullptr, TRUE);
#else
		update();
#endif
	}
}

void CRobloxWnd::OnDestroy()
{
	if (!m_created) {
		return;
	}
	m_created = false;

	idleWindows.erase(this);
	swapBuffers();
	setWorkspace(nullptr);
	destroyGraphics();
}
