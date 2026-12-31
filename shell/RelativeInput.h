// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QObject>
#include <QElapsedTimer>
#include <QTimer>
#include <QHash>
#include <QSocketNotifier>
#include <functional>
#include <xcb/xcb.h>
class RelativeInput : public QObject {
 public:
  explicit RelativeInput(std::function<bool()> allowed, std::function<void()> release);
  ~RelativeInput();
  // F6 feeds the guest unless a live Linux surface owns relative motion.
  bool startGuest(std::function<void(double, double)> callback,
                  std::function<void(uint32_t, bool)> button, bool hostMotion = false);
  bool guestActive() const { return x_ && bool(guest_); }
  void stopGuest();
  bool locked() const { return x_ && allowed_() && !peer_.isEmpty() && age_.elapsed()<750; }
  void cancel();
  std::function<void()> lockChanged;
 private:
  bool begin();
  void incoming();
  void motion();
  void dropPeer();
  struct Axes {
    bool absolute[2]{}, valid[2]{};
    double previous[2]{};
    double delta(int axis, double value);
  };
  QHash<uint16_t, Axes> axes_;
  Axes& device(uint16_t source);
  std::function<void(double, double)> guest_;
  std::function<void(uint32_t, bool)> button_;
  bool hostMotion_ = false;
  QByteArray buttonMap_;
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
