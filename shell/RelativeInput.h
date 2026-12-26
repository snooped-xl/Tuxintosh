// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QObject>
#include <QElapsedTimer>
#include <QTimer>
#include <QSocketNotifier>
#include <functional>
#include <xcb/xcb.h>
class RelativeInput : public QObject {
 public:
  explicit RelativeInput(std::function<bool()> allowed, std::function<void()> release);
  ~RelativeInput();
  bool locked() const { return x_ && allowed_() && age_.elapsed()<750; }
  void cancel();
 private:
  bool begin();
  void incoming();
  void motion();
  void send(const QByteArray& message);
  std::function<bool()> allowed_;
  std::function<void()> release_;
  int fd_=-1;
  QByteArray dir_, me_, peer_, surface_;
  xcb_connection_t* x_=nullptr;
  QSocketNotifier* events_=nullptr;
  QElapsedTimer age_;
  QTimer timer_;
  uint8_t opcode_=0;
};
