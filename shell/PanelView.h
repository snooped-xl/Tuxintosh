// SPDX-License-Identifier: GPL-3.0-or-later

// The screen of the guest: draws the frames of the panel link and turns the mouse and the
// keyboard into the link's input messages.
#pragma once
#include "HostCapture.h"
#include "PanelTiming.h"
#include "RelativeInput.h"
#include <QAbstractNativeEventFilter>
#include <QCursor>
#include <QElapsedTimer>
#include <optional>
#include <QImage>
#include <QPointer>
#include <memory>
#include <QSet>
#include <QStringList>
#include <QTimer>
#include <QWidget>

class PanelLink;
class GpuPanel;
class QLabel;

class QDragEnterEvent;
class QDragMoveEvent;
class QDropEvent;

class PanelView : public QWidget, private QAbstractNativeEventFilter {
  Q_OBJECT
 public:
  explicit PanelView(PanelLink* link, bool unpaced, QWidget* parent = nullptr, PanelView* primary = nullptr);
  void setFrame(const QImage& image, QRect area = {});
  void setPatch(QSize canvas, QRect area, QByteArrayView bytes);
  void setPower(bool on);
  void setImmersive();
  void enablePerformanceOverlay() { setPerformanceOverlay(true); }
  void setTargetHz(quint32 hz) { targetHz_ = hz; }
  void clear();
  void releaseInput();
  QSize sizeHint() const override;

 signals:
  // Files of the host that the user dropped on the picture.
  void rendererChanged(const QString& name);
  void filesDropped(const QStringList& paths);

 protected:
  bool event(QEvent*) override;
  void dragEnterEvent(QDragEnterEvent*) override;
  void dragMoveEvent(QDragMoveEvent*) override;
  void dropEvent(QDropEvent*) override;
  void resizeEvent(QResizeEvent*) override;
  void paintEvent(QPaintEvent*) override;
  void mousePressEvent(QMouseEvent*) override;
  void mouseMoveEvent(QMouseEvent*) override;
  void mouseReleaseEvent(QMouseEvent*) override;
  void wheelEvent(QWheelEvent*) override;
  bool nativeEventFilter(const QByteArray&, void*, qintptr*) override;
  void keyPressEvent(QKeyEvent*) override;
  void keyReleaseEvent(QKeyEvent*) override;
  void focusOutEvent(QFocusEvent*) override;
  bool focusNextPrevChild(bool next) override;

 private:
  QRectF pictureRect() const;
  void refreshHostCursor();
  void watchCursor();
  void applyCursor();
  void setOverGuest(bool on);
  void pointer(QMouseEvent* event);
  void wheel(float x, float y);
  void key(QKeyEvent* event, bool down);

  friend class GpuPanel;
  void repaintArea(QRect area, bool resized);
  void setPerformanceOverlay(bool enabled);
  void positionOverlay();
  void samplePerformance();
  void framePainted();
  void framePresented();
  QLabel* overlay_ = nullptr;
  QTimer sampleTimer_;
  void captureNotice(const QString& text);
  bool canCapture() const;
  void requestCapture();
  void acquireInput();
  void startRelative();
  void handleF6(QKeyEvent* event, bool down);
  void finishHold();
  static constexpr int unlockMs = 10000;
  QTimer captureTimer_, holdTimer_;
  QElapsedTimer f6Held_;
  quint32 f6Scan_ = 0, f6Time_ = 0;
  int grabAttempts_ = 0;
  bool showGrabHint_ = true;
  HostCapture capture_;
  // Only the primary creates a capture socket and subscribes to XI2. Both
  // views use that endpoint, with a single active grab on the focused view.
  QPointer<PanelView> peer_;
  bool secondary_ = false;
  std::shared_ptr<RelativeInput> relative_;
  bool desktopActive() const;
  bool captureAllowed() const;
  QTimer noticeTimer_;
  QLabel* notice_ = nullptr;
  // A solo Super tap invokes Mission Control only during input capture.
  void advanceMissionControl();
  void endMissionControl(bool finishTap);
  QElapsedTimer superHeld_;
  quint32 superCandidate_ = 0;
  QTimer missionTimer_;
  enum class MissionStep { Idle, PressControl, PressUp, ReleaseUp, ReleaseControl };
  MissionStep missionStep_ = MissionStep::Idle;
  quint8 screenshotKeys_ = 0;
  float pointerX_ = 0, pointerY_ = 0;
  quint32 pointerButtons_ = 0;
  bool f6Down_ = false;
  bool f5Down_ = false;
  bool overGuest_ = false;
  std::optional<QCursor> guestCursor_;
  PanelTiming timing_;
  QElapsedTimer clock_;
  qint64 sampleNs_ = 0, lastPresentNs_ = -1, intervalNs_ = 0;
  quint64 delivered_ = 0, sampled_ = 0, painted_ = 0, presented_ = 0;
  quint32 drawn_ = 0, rendered_ = 0, intervals_ = 0, targetHz_ = 0;
  bool unpaced_ = false;
  bool immersive_ = false;
  GpuPanel* gpu_ = nullptr;
  PanelLink* link_;
  QImage image_;
  QSet<quint32> keysDown_;  // the usages of the keys that the guest holds as pressed
  QSet<quint32> consumerKeysDown_;  // held USB HID Consumer Control (page 0x0c) usages
  bool on_ = true;
  bool inside_ = false;  // the last pointer position was on the picture
};
