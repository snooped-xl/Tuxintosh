// SPDX-License-Identifier: GPL-3.0-or-later

#include "PanelLink.h"

#include <QtEndian>
#include <cstring>
#include <algorithm>

#include "panel_link.h"

PanelLink::PanelLink(QObject* parent) : QObject(parent) {
  retry_.setInterval(250);
  connect(&retry_, &QTimer::timeout, this, [this] {
    if (wanted_ && socket_.state() == QAbstractSocket::UnconnectedState)
      socket_.connectToHost(QStringLiteral("127.0.0.1"), port_);
  });
  connect(&socket_, &QTcpSocket::connected, this, [this] {
    socket_.setSocketOption(QAbstractSocket::LowDelayOption, 1);
    resetInput();
    emit connectedChanged(true);
  });
  connect(&socket_, &QTcpSocket::disconnected, this, [this] { emit connectedChanged(false); });
  connect(&socket_, &QTcpSocket::readyRead, this, &PanelLink::read);
}

void PanelLink::start(quint16 port) {
  port_ = port;
  wanted_ = true;
  retry_.start();
}

void PanelLink::stop() {
  wanted_ = false;
  retry_.stop();
  socket_.abort();
  resetInput();
}

void PanelLink::resetInput() {
  receiving_ = displayed_ = QImage();
  patchBytes_.clear();
  negotiated_ = false;
  canvas_ = {};
  area_ = {};
  payloadRead_ = payloadSize_ = 0;
}

// Consume only complete headers. Leave fragmented headers in Qt's socket
// buffer, then read the payload into its final storage over as many readyRead
// calls as necessary. A single notification can also carry several packets.
bool PanelLink::beginMessage() {
  if (socket_.bytesAvailable() < kPanelServerHeader) return false;
  char header[2 * kPanelServerHeader];
  const qint64 got = socket_.peek(header, sizeof header);
  if (got < kPanelServerHeader) return false;
  quint32 h[4];
  qFromLittleEndian<quint32>(header, 4, h);
  const bool bgrx = h[0] == kPanelBgrx;
  const int headerSize = bgrx ? 2 * kPanelServerHeader : kPanelServerHeader;
  if (got < headerSize) return false;
  if (socket_.skip(headerSize) != headerSize) { socket_.abort(); return false; }
  if (!bgrx && h[0] != kPanelFrame) {
    if (h[0] == kPanelPower) {
      if (native_ && !negotiated_ && h[3] == kPanelBgrx) {
        const quint32 request[5] = {kPanelBgrx, 1, 0, 0, 0};
        send(request);
        negotiated_ = true;
      }
      emit power(h[1] != 0, h[2]);
    }
    return true;
  }

  const quint32 limit = bgrx ? 8192 : 16384;
  if (!h[1] || !h[2] || h[1] > limit || h[2] > limit || (bgrx && !negotiated_)) {
    socket_.abort();
    return false;
  }
  const QSize screen(h[1], h[2]);
  const QRect full(QPoint(), screen);
  area_ = {};
  if (bgrx) {
    quint32 a[4];
    qFromLittleEndian<quint32>(header + kPanelServerHeader, 4, a);
    if (a[0] >= h[1] || a[1] >= h[2] || !a[2] || !a[3] ||
        a[2] > h[1]-a[0] || a[3] > h[2]-a[1]) { socket_.abort(); return false; }
    const QRect patch(a[0], a[1], a[2], a[3]);
    if (canvas_ != screen && patch != full) { socket_.abort(); return false; }
    if (canvas_.isEmpty()) qInfo() << "Apfelkern native BGRX display updates" << screen;
    canvas_ = screen;
    if (!directImages_ || patch != full) area_ = patch;
  } else {
    canvas_ = {};
  }
  sequence_ = h[3];
  payloadRead_ = 0;
  if (area_.isEmpty()) {
    const auto format = bgrx ? QImage::Format_RGB32 : QImage::Format_RGBX8888;
    if (receiving_.size() != screen || receiving_.format() != format || !receiving_.isDetached())
      receiving_ = QImage(screen, format);
    if (receiving_.isNull()) { socket_.abort(); return false; }
    payloadSize_ = receiving_.sizeInBytes();
  } else {
    // Leave the view as the sole owner. Otherwise scanLine() would copy the
    // entire previous frame to change even a single pixel.
    displayed_ = {};
    payloadSize_ = static_cast<qsizetype>(area_.width()) * area_.height() * 4;
    patchBytes_.resize(payloadSize_);
  }
  return true;
}

void PanelLink::read() {
  while (socket_.bytesAvailable() > 0) {
    if (!payloadSize_) {
      if (!beginMessage()) return;
      if (!payloadSize_) continue;
    }
    char* dst = area_.isEmpty() ? reinterpret_cast<char*>(receiving_.bits()) : patchBytes_.data();
    const qint64 n = socket_.read(dst + payloadRead_,
                                 std::min<qint64>(socket_.bytesAvailable(), payloadSize_ - payloadRead_));
    if (n <= 0) return;
    payloadRead_ += n;
    if (payloadRead_ != payloadSize_) continue;
    payloadRead_ = payloadSize_ = 0;
    if (area_.isEmpty()) {
      receiving_.swap(displayed_);
      emit frame(displayed_, sequence_);
    } else {
      emit patch(canvas_, area_, QByteArrayView(patchBytes_));
    }
  }
}

void PanelLink::send(const quint32 words[5]) {
  if (!connected()) return;
  quint32 le[5];
  for (int i = 0; i < 5; ++i) le[i] = qToLittleEndian(words[i]);
  socket_.write(reinterpret_cast<const char*>(le), sizeof le);
}

void PanelLink::sendTouch(quint32 finger, quint32 phase, float x, float y) {
  quint32 m[5] = {kPanelTouch, finger, phase, 0, 0};
  memcpy(&m[3], &x, 4);
  memcpy(&m[4], &y, 4);
  send(m);
}

void PanelLink::sendPointer(float x, float y, quint32 buttons) {
  quint32 m[5] = {kPanelPointer, 0, 0, buttons, 0};
  memcpy(&m[1], &x, 4);
  memcpy(&m[2], &y, 4);
  send(m);
}

void PanelLink::sendKey(quint32 page, quint32 usage, bool down) {
  const quint32 m[5] = {kPanelKey, page, usage, down ? 1u : 0u, 0};
  send(m);
}

void PanelLink::sendWheel(float distance) {
  quint32 m[5] = {kPanelWheel, 0, 0, 0, 0};
  memcpy(&m[1], &distance, 4);
  send(m);
}
