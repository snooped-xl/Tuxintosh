// SPDX-License-Identifier: GPL-3.0-or-later

// The client end of the panel link (link/panel_link.h): frames in, input out.
#pragma once
#include <QImage>
#include <QByteArrayView>
#include <QObject>
#include <QTcpSocket>
#include <QTimer>
#include "panel_shared.h"
#include <memory>

// A read-only mapping can outlive the socket, including across a reconnect.
// A final QImage reference on a different thread only emits a Qt signal.
class PanelMapping : public QObject {
  Q_OBJECT
 public:
  panel_ipc::Receiver mapping;
  bool paired = false;
  bool gpuDisabled = false;
  bool gpuHeld[2]{};
  void disableGpu() {
    if (gpuDisabled) return;
    gpuDisabled = true;
    emit gpuReleased(0, 0, true);
    // Drop unread descriptors, leaving the CPU mapping intact. Ignore
    // notifications already on the TCP connection until the next CPU frame.
    mapping.peer.reset();
  }
 signals:
  void released(quint32 slot, quint32 sequence);
  void gpuReleased(quint32 slot, quint32 sequence, bool failed);
};

// GUI-thread lease. A superseded, unsubmitted picture can release immediately.
// The GL consumer retains a submitted lease until its upload fence signals.
struct PanelGpuFrame {
  std::shared_ptr<PanelMapping> owner;
  panel_ipc::GpuInfo info{};
  quint32 width = 0, height = 0;
  panel_ipc::FD fd;
  bool accepted = false;
  bool skipped = false;
  ~PanelGpuFrame() {
    if (!owner) return;
    if (!accepted && !skipped) owner->disableGpu();
    if (owner->gpuDisabled) return;
    owner->gpuHeld[info.slot / 2] = false;
    emit owner->gpuReleased(info.slot, info.seq, false);
  }
};

class PanelLink : public QObject {
  Q_OBJECT
 public:
  explicit PanelLink(QObject* parent = nullptr);
  ~PanelLink() override;
  // Connects to ikernel's panel port, and tries again until stop().
  void start(quint16 port);
  void stop();
  void enableNativeFrames(bool directImages = false) { native_ = true; directImages_ = directImages; }
  void enableSecondDisplay() { dual_ = native_ = true; }
  bool connected() const { return socket_.state() == QAbstractSocket::ConnectedState; }

  void sendTouch(quint32 finger, quint32 phase, float x, float y);
  void sendKey(quint32 page, quint32 usage, bool down);
  void sendPointer(float x, float y, quint32 buttons);
  // The absolute HID device covers the primary only. Share a single cursor
  // history across the two independent Qt windows, in guest pixel space.
  void sendDesktopPointer(bool right, QSize panel, float x, float y, quint32 buttons);
  void forgetDesktopPointer() { trackedPanel_ = {}; }
  void sendWheel(float vertical, float horizontal = 0);
  // Both displays of one desktop share the user's explicit release.
  bool captureWanted() const { return captureWanted_; }
  void setCaptureWanted(bool value) { captureWanted_ = value; }
  bool supportsRelative() const { return relative_ && connected(); }
  bool useHostMotion() const { return hostMotion_ && supportsRelative(); }
  void sendRelative(float dx, float dy, quint32 buttons);

 signals:
  void gpuFrame(const std::shared_ptr<PanelGpuFrame>& frame);
  void snapshot(const QImage& image, QRect damage, quint32 sequence, bool secondary);
  void frame(const QImage& image, quint32 sequence, bool secondary);
  // Direct connection in the GUI thread. The view copies the patch before read() resumes.
  void patch(QSize canvas, QRect area, QByteArrayView bytes, bool secondary);
  void power(bool on, quint32 refreshHz);
  void relativeAvailable();
  void connectedChanged(bool connected);

 private:
  void resetInput();
  bool beginMessage();
  void finishMessage();
  void read();
  void send(const quint32 words[5]);

  bool captureWanted_ = false;
  QTcpSocket socket_;
  std::shared_ptr<PanelMapping> shared_;
  QTimer handoff_;
  int attempts_ = 0;
  QTimer retry_;
  // One shared receive buffer plus one displayed image per panel.
  // A partially received picture never touches the image on display.
  QImage receiving_, displayed_[2];
  QByteArray patchBytes_;
  QRect area_;
  qsizetype payloadSize_ = 0, payloadRead_ = 0;
  quint32 sequence_ = 0;
  quint16 port_ = 0;
  bool wanted_ = false;
  bool directRead_ = false;
  bool native_ = false, directImages_ = false, negotiated_ = false;
  bool queriedRelative_ = false, relative_ = false, hostMotion_ = false;
  bool dual_ = false, secondary_ = false, pixelMotion_ = false;
  QSize trackedPanel_;
  QPoint trackedCursor_;
  void sendDelta(float dx, float dy, quint32 buttons, bool inPixels);
  QSize canvas_[2];
};
