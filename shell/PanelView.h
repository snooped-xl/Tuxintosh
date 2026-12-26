// SPDX-License-Identifier: GPL-3.0-or-later

// The screen of the guest: draws the frames of the panel link and turns the mouse and the
// keyboard into the link's input messages.
#pragma once
#include "HostCapture.h"
#include "RelativeInput.h"
#include <QElapsedTimer>
#include <QImage>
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

class PanelView : public QWidget {
  Q_OBJECT
 public:
  explicit PanelView(PanelLink* link, bool unpaced, QWidget* parent = nullptr);
  void setFrame(const QImage& image);
  void setPatch(QSize canvas, QRect area, QByteArrayView bytes);
  void setPower(bool on);
  void setImmersive() { immersive_ = true; }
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
  void keyPressEvent(QKeyEvent*) override;
  void keyReleaseEvent(QKeyEvent*) override;
  void focusOutEvent(QFocusEvent*) override;
  bool focusNextPrevChild(bool next) override;

 private:
  QRectF pictureRect() const;
  void refreshHostCursor();
  void setHostCursorHidden(bool hidden);
  void pointer(QMouseEvent* event);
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
  HostCapture capture_;
  RelativeInput relative_{[this]{return capture_.active() && on_ && isActiveWindow() && hasFocus();},[this]{releaseInput();}};
  QTimer noticeTimer_;
  QLabel* notice_ = nullptr;
  // An unchorded Super release completes the guest Command-Space shortcut.
  // Keep the delayed key-up events cancellable on blur, disconnect and F6.
  void advanceSpotlight();
  void endSpotlight(bool finishTap);
  QElapsedTimer spotlightHeld_;
  QTimer spotlightTimer_;
  enum class SpotlightStep { PressSpace, ReleaseSpace, ReleaseCommand };
  SpotlightStep spotlightStep_ = SpotlightStep::PressSpace;
  quint32 spotlightCandidate_ = 0, spotlightCommand_ = 0;
  float pointerX_ = 0, pointerY_ = 0;
  quint32 pointerButtons_ = 0;
  bool f6Down_ = false;
  bool f5Down_ = false;
  bool hostCursorHidden_ = false;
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
  bool on_ = true;
  bool inside_ = false;  // the last pointer position was on the picture
};
