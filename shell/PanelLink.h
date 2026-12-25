// SPDX-License-Identifier: GPL-3.0-or-later

// The client end of the panel link (link/panel_link.h): frames in, input out.
#pragma once
#include <QImage>
#include <QByteArrayView>
#include <QObject>
#include <QTcpSocket>
#include <QTimer>

class PanelLink : public QObject {
  Q_OBJECT
 public:
  explicit PanelLink(QObject* parent = nullptr);
  // Connects to ikernel's panel port, and tries again until stop().
  void start(quint16 port);
  void stop();
  void enableNativeFrames(bool directImages = false) { native_ = true; directImages_ = directImages; }
  bool connected() const { return socket_.state() == QAbstractSocket::ConnectedState; }

  void sendTouch(quint32 finger, quint32 phase, float x, float y);
  void sendKey(quint32 page, quint32 usage, bool down);
  void sendPointer(float x, float y, quint32 buttons);
  void sendWheel(float distance);

 signals:
  void frame(const QImage& image, quint32 sequence);
  // Direct connection in the GUI thread. The view copies the patch before read() resumes.
  void patch(QSize canvas, QRect area, QByteArrayView bytes);
  void power(bool on, quint32 refreshHz);
  void connectedChanged(bool connected);

 private:
  void resetInput();
  bool beginMessage();
  void read();
  void send(const quint32 words[5]);

  QTcpSocket socket_;
  QTimer retry_;
  // Incoming full pictures are read straight into one of two reusable images.
  // A partially received picture never touches the image on display.
  QImage receiving_, displayed_;
  QByteArray patchBytes_;
  QRect area_;
  qsizetype payloadSize_ = 0, payloadRead_ = 0;
  quint32 sequence_ = 0;
  quint16 port_ = 0;
  bool wanted_ = false;
  bool native_ = false, directImages_ = false, negotiated_ = false;
  QSize canvas_;
};
