#pragma once

#include <obs.hpp>

#include <QPointer>
#include <QWidget>

class QWindow;

#define GREY_COLOR_BACKGROUND 0xFF4C4C4C

class OBSQTDisplay : public QWidget {
	Q_OBJECT
	Q_PROPERTY(QColor displayBackgroundColor MEMBER backgroundColor READ GetDisplayBackgroundColor WRITE
			   SetDisplayBackgroundColor)

	OBSDisplay display;
	bool destroying = false;
	bool displayEnabled = true;
	QPointer<QWidget> watchedWindow;
	QPointer<QWindow> watchedNativeWindow;

	void WatchTopLevelWindow();
	void RegisterDisplay();
	void UnregisterDisplay();
	void MarkDisplayDirty();
	void ReleaseDisplay();

	static void SyncThrottleCallback();
	static void OnLowResourceModeChanged(bool enabled);
	static void ThrottleTickCallback(void *param, float seconds);

protected:
	virtual void paintEvent(QPaintEvent *event) override;
	virtual void moveEvent(QMoveEvent *event) override;
	virtual void resizeEvent(QResizeEvent *event) override;
	virtual void showEvent(QShowEvent *event) override;
	virtual void hideEvent(QHideEvent *event) override;
	virtual void changeEvent(QEvent *event) override;
	virtual bool eventFilter(QObject *obj, QEvent *event) override;
	virtual bool nativeEvent(const QByteArray &eventType, void *message, qintptr *result) override;

signals:
	void DisplayCreated(OBSQTDisplay *window);
	void DisplayResized();

public:
	OBSQTDisplay(QWidget *parent = nullptr, Qt::WindowFlags flags = Qt::WindowFlags());
	~OBSQTDisplay();

	virtual QPaintEngine *paintEngine() const override;

	inline obs_display_t *GetDisplay() const { return display; }
	void SetDisplayEnabled(bool enable);
	inline bool IsDisplayEnabled() const { return displayEnabled; }
	bool IsDisplaySurfaceVisible() const;
	void UpdateDisplayVisibility();

	uint32_t backgroundColor = GREY_COLOR_BACKGROUND;

	QColor GetDisplayBackgroundColor() const;
	void SetDisplayBackgroundColor(const QColor &color);
	void UpdateDisplayBackgroundColor();
	void CreateDisplay();
	void DestroyDisplay();

	void OnMove();
	void OnDisplayChange();
};
