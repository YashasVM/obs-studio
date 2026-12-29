#include "OBSQTDisplay.hpp"

#include <OBSApp.hpp>
#include <utility/display-helpers.hpp>
#include <utility/SurfaceEventFilter.hpp>

#if !defined(_WIN32) && !defined(__APPLE__)
#include <obs-nix-platform.h>
#endif

#include <QEvent>
#include <QWindow>
#ifdef ENABLE_WAYLAND
#include <QApplication>
#endif

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#endif

#include <mutex>
#include <vector>

#include "moc_OBSQTDisplay.cpp"

namespace {
/* Target ~10 fps in low resource mode: 95 ms catches every 3rd frame at 30 fps
 * (100 ms) and every 6th frame at 60 fps (100 ms) without slipping to 7.5 fps. */
constexpr float kLowResDisplayIntervalSec = 0.095f;

struct DisplayThrottleEntry {
	OBSQTDisplay *widget = nullptr;
	obs_display_t *display = nullptr;
	bool userEnabled = true;
	bool surfaceVisible = false;
	bool dirty = true;
	float accumSec = 0.0f;
};

/* Protects displayRegistry across the Qt GUI thread and libobs graphics thread. */
std::mutex displayRegistryMutex;
std::vector<DisplayThrottleEntry> displayRegistry;

/* Owned exclusively by the Qt GUI thread. */
bool tickCallbackRegistered = false;
bool lowResSignalConnected = false;
} // namespace

static inline long long color_to_int(const QColor &color)
{
	auto shift = [&](unsigned val, int shift) {
		return ((val & 0xff) << shift);
	};

	return shift(color.red(), 0) | shift(color.green(), 8) | shift(color.blue(), 16) | shift(color.alpha(), 24);
}

static inline QColor rgba_to_color(uint32_t rgba)
{
	return QColor::fromRgb(rgba & 0xFF, (rgba >> 8) & 0xFF, (rgba >> 16) & 0xFF, (rgba >> 24) & 0xFF);
}

static bool QTToGSWindow(QWindow *window, gs_window &gswindow)
{
	bool success = true;

#ifdef _WIN32
	gswindow.hwnd = (HWND)window->winId();
#elif __APPLE__
	gswindow.view = (id)window->winId();
#else
	switch (obs_get_nix_platform()) {
	case OBS_NIX_PLATFORM_X11_EGL:
		gswindow.id = window->winId();
		gswindow.display = obs_get_nix_platform_display();
		break;
#ifdef ENABLE_WAYLAND
	case OBS_NIX_PLATFORM_WAYLAND: {
		gswindow.display = (void *)window->winId();
		success = gswindow.display != nullptr;
		break;
	}
#endif
	default:
		success = false;
		break;
	}
#endif
	return success;
}

OBSQTDisplay::OBSQTDisplay(QWidget *parent, Qt::WindowFlags flags) : QWidget(parent, flags)
{
	setAttribute(Qt::WA_PaintOnScreen);
	setAttribute(Qt::WA_StaticContents);
	setAttribute(Qt::WA_NoSystemBackground);
	setAttribute(Qt::WA_OpaquePaintEvent);
	setAttribute(Qt::WA_DontCreateNativeAncestors);
	setAttribute(Qt::WA_NativeWindow);

	auto windowVisible = [this](bool visible) {
		if (!visible) {
#if !defined(_WIN32) && !defined(__APPLE__)
			ReleaseDisplay();
#else
			UpdateDisplayVisibility();
#endif
			return;
		}

		if (!display) {
			CreateDisplay();
		} else {
			QSize size = GetPixelSize(this);
			obs_display_resize(display, size.width(), size.height());
			MarkDisplayDirty();
			UpdateDisplayVisibility();
		}
	};

	auto screenChanged = [this](QScreen *) {
		CreateDisplay();

		QSize size = GetPixelSize(this);
		obs_display_resize(display, size.width(), size.height());
		WatchTopLevelWindow();
		MarkDisplayDirty();
		UpdateDisplayVisibility();
	};

	connect(windowHandle(), &QWindow::visibleChanged, this, windowVisible);
	connect(windowHandle(), &QWindow::screenChanged, this, screenChanged);

	windowHandle()->installEventFilter(new SurfaceEventFilter(this));
}

OBSQTDisplay::~OBSQTDisplay()
{
	if (watchedWindow) {
		watchedWindow->removeEventFilter(this);
	}
	if (watchedNativeWindow) {
		watchedNativeWindow->removeEventFilter(this);
	}
	ReleaseDisplay();
}

void OBSQTDisplay::DestroyDisplay()
{
	ReleaseDisplay();
	destroying = true;
}

void OBSQTDisplay::RegisterDisplay()
{
	if (!display) {
		return;
	}

	if (!lowResSignalConnected && App()) {
		lowResSignalConnected = true;
		connect(App(), &OBSApp::LowResourceModeChanged, qApp, &OBSQTDisplay::OnLowResourceModeChanged);
	}

	bool visible = IsDisplaySurfaceVisible();
	{
		std::lock_guard<std::mutex> lock(displayRegistryMutex);
		bool found = false;
		for (DisplayThrottleEntry &entry : displayRegistry) {
			if (entry.widget == this) {
				entry.display = display;
				entry.userEnabled = displayEnabled;
				entry.surfaceVisible = visible;
				entry.dirty = true;
				entry.accumSec = 0.0f;
				found = true;
				break;
			}
		}
		if (!found) {
			displayRegistry.push_back({this, display, displayEnabled, visible, true, 0.0f});
		}
	}

	SyncThrottleCallback();
}

void OBSQTDisplay::UnregisterDisplay()
{
	{
		std::lock_guard<std::mutex> lock(displayRegistryMutex);
		for (auto it = displayRegistry.begin(); it != displayRegistry.end(); ++it) {
			if (it->widget == this) {
				displayRegistry.erase(it);
				break;
			}
		}
	}

	SyncThrottleCallback();
}

void OBSQTDisplay::ReleaseDisplay()
{
	if (!display) {
		return;
	}

	UnregisterDisplay();
	display = nullptr;
}

void OBSQTDisplay::MarkDisplayDirty()
{
	if (!display) {
		return;
	}

	std::lock_guard<std::mutex> lock(displayRegistryMutex);
	for (DisplayThrottleEntry &entry : displayRegistry) {
		if (entry.widget == this) {
			entry.dirty = true;
			break;
		}
	}
}

void OBSQTDisplay::SyncThrottleCallback()
{
	bool hasDisplays = false;
	{
		std::lock_guard<std::mutex> lock(displayRegistryMutex);
		hasDisplays = !displayRegistry.empty();
	}

	bool wantCallback = hasDisplays && App() && App()->IsLowResourceMode() && obs_initialized();

	if (wantCallback && !tickCallbackRegistered) {
		{
			std::lock_guard<std::mutex> lock(displayRegistryMutex);
			for (DisplayThrottleEntry &entry : displayRegistry) {
				entry.dirty = true;
				entry.accumSec = 0.0f;
			}
		}
		obs_add_tick_callback(OBSQTDisplay::ThrottleTickCallback, nullptr);
		tickCallbackRegistered = true;
	} else if (!wantCallback && tickCallbackRegistered) {
		if (obs_initialized()) {
			obs_remove_tick_callback(OBSQTDisplay::ThrottleTickCallback, nullptr);
		}
		tickCallbackRegistered = false;

		std::lock_guard<std::mutex> lock(displayRegistryMutex);
		for (DisplayThrottleEntry &entry : displayRegistry) {
			if (entry.display) {
				obs_display_set_enabled(entry.display, entry.userEnabled && entry.surfaceVisible);
			}
		}
	}
}

void OBSQTDisplay::OnLowResourceModeChanged(bool)
{
	SyncThrottleCallback();
}

void OBSQTDisplay::ThrottleTickCallback(void *, float seconds)
{
	std::lock_guard<std::mutex> lock(displayRegistryMutex);
	size_t mostOverdueIdx = displayRegistry.size();
	float mostOverdueSec = 0.0f;

	for (size_t i = 0; i < displayRegistry.size(); ++i) {
		DisplayThrottleEntry &entry = displayRegistry[i];
		if (!entry.display) {
			continue;
		}

		const bool wantActive = entry.userEnabled && entry.surfaceVisible;
		if (!wantActive) {
			entry.accumSec = 0.0f;
			entry.dirty = false;
			obs_display_set_enabled(entry.display, false);
			continue;
		}

		entry.accumSec += seconds;
		if (!entry.dirty && entry.accumSec >= kLowResDisplayIntervalSec && entry.accumSec > mostOverdueSec) {
			mostOverdueSec = entry.accumSec;
			mostOverdueIdx = i;
		}
	}

	for (size_t i = 0; i < displayRegistry.size(); ++i) {
		DisplayThrottleEntry &entry = displayRegistry[i];
		if (!entry.display || !(entry.userEnabled && entry.surfaceVisible)) {
			continue;
		}

		const bool drawThisFrame = entry.dirty || (i == mostOverdueIdx);
		if (drawThisFrame) {
			entry.accumSec = 0.0f;
			entry.dirty = false;
		}

		obs_display_set_enabled(entry.display, drawThisFrame);
	}
}

void OBSQTDisplay::WatchTopLevelWindow()
{
	QWidget *top = window();
	if (top == this) {
		top = nullptr;
	}
	if (top != watchedWindow) {
		if (watchedWindow) {
			watchedWindow->removeEventFilter(this);
		}
		watchedWindow = top;
		if (watchedWindow) {
			watchedWindow->installEventFilter(this);
		}
	}

	QWindow *topWin = top ? top->windowHandle() : nullptr;
	if (topWin != watchedNativeWindow) {
		if (watchedNativeWindow) {
			watchedNativeWindow->removeEventFilter(this);
		}
		watchedNativeWindow = topWin;
		if (watchedNativeWindow) {
			watchedNativeWindow->installEventFilter(this);
		}
	}
}

bool OBSQTDisplay::IsDisplaySurfaceVisible() const
{
	QWidget *top = window();
	QWindow *handle = windowHandle();
	QWindow *topHandle = (top && top != this) ? top->windowHandle() : nullptr;
	return isVisible() && top && top->isVisible() && !top->isMinimized() && handle && handle->isExposed() &&
	       (!topHandle || topHandle->isExposed());
}

void OBSQTDisplay::SetDisplayEnabled(bool enable)
{
	displayEnabled = enable;
	UpdateDisplayVisibility();
}

void OBSQTDisplay::UpdateDisplayVisibility()
{
	if (!display) {
		return;
	}

	bool visible = IsDisplaySurfaceVisible();
	{
		std::lock_guard<std::mutex> lock(displayRegistryMutex);
		for (DisplayThrottleEntry &entry : displayRegistry) {
			if (entry.widget == this) {
				bool wasActive = entry.userEnabled && entry.surfaceVisible;
				bool nowActive = displayEnabled && visible;
				entry.userEnabled = displayEnabled;
				entry.surfaceVisible = visible;
				if (nowActive && !wasActive) {
					entry.dirty = true;
				}
				break;
			}
		}
	}

	if (!tickCallbackRegistered) {
		obs_display_set_enabled(display, displayEnabled && visible);
	}
}

QColor OBSQTDisplay::GetDisplayBackgroundColor() const
{
	return rgba_to_color(backgroundColor);
}

void OBSQTDisplay::SetDisplayBackgroundColor(const QColor &color)
{
	uint32_t newBackgroundColor = (uint32_t)color_to_int(color);

	if (newBackgroundColor != backgroundColor) {
		backgroundColor = newBackgroundColor;
		UpdateDisplayBackgroundColor();
	}
}

void OBSQTDisplay::UpdateDisplayBackgroundColor()
{
	obs_display_set_background_color(display, backgroundColor);
}

void OBSQTDisplay::CreateDisplay()
{
	if (display) {
		return;
	}

	if (destroying) {
		return;
	}

	if (!windowHandle()->isExposed()) {
		return;
	}

	QSize size = GetPixelSize(this);

	gs_init_data info = {};
	info.cx = size.width();
	info.cy = size.height();
	info.format = GS_BGRA;
	info.zsformat = GS_ZS_NONE;

	if (!QTToGSWindow(windowHandle(), info.window)) {
		return;
	}

	display = obs_display_create(&info, backgroundColor);
	RegisterDisplay();
	UpdateDisplayVisibility();

	emit DisplayCreated(this);
}

void OBSQTDisplay::showEvent(QShowEvent *event)
{
	QWidget::showEvent(event);
	WatchTopLevelWindow();
	UpdateDisplayVisibility();
}

void OBSQTDisplay::hideEvent(QHideEvent *event)
{
	QWidget::hideEvent(event);
	UpdateDisplayVisibility();
}

void OBSQTDisplay::changeEvent(QEvent *event)
{
	QWidget::changeEvent(event);
	switch (event->type()) {
	case QEvent::ParentChange:
		WatchTopLevelWindow();
		UpdateDisplayVisibility();
		break;
	case QEvent::WindowStateChange:
		UpdateDisplayVisibility();
		break;
	default:
		break;
	}
}

bool OBSQTDisplay::eventFilter(QObject *obj, QEvent *event)
{
	if (obj == watchedWindow || obj == watchedNativeWindow) {
		switch (event->type()) {
		case QEvent::WindowStateChange:
		case QEvent::Show:
		case QEvent::Hide:
		case QEvent::Expose:
			WatchTopLevelWindow();
			UpdateDisplayVisibility();
			break;
		default:
			break;
		}
	}
	return QWidget::eventFilter(obj, event);
}

void OBSQTDisplay::paintEvent(QPaintEvent *event)
{
	CreateDisplay();
	if (display) {
		WatchTopLevelWindow();
		UpdateDisplayVisibility();
	}

	QWidget::paintEvent(event);
}

void OBSQTDisplay::moveEvent(QMoveEvent *event)
{
	QWidget::moveEvent(event);

	OnMove();
}

bool OBSQTDisplay::nativeEvent(const QByteArray &, void *message, qintptr *)
{
#ifdef _WIN32
	const MSG &msg = *static_cast<MSG *>(message);
	switch (msg.message) {
	case WM_DISPLAYCHANGE:
		OnDisplayChange();
	}
#else
	UNUSED_PARAMETER(message);
#endif

	return false;
}

void OBSQTDisplay::resizeEvent(QResizeEvent *event)
{
	QWidget::resizeEvent(event);

	CreateDisplay();

	if (isVisible() && display) {
		QSize size = GetPixelSize(this);
		obs_display_resize(display, size.width(), size.height());
		MarkDisplayDirty();
	}

	emit DisplayResized();
}

QPaintEngine *OBSQTDisplay::paintEngine() const
{
	return nullptr;
}

void OBSQTDisplay::OnMove()
{
	if (display) {
		obs_display_update_color_space(display);
	}
}

void OBSQTDisplay::OnDisplayChange()
{
	if (display) {
		obs_display_update_color_space(display);
	}
}
