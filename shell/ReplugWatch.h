// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QApplication>
#include <QMainWindow>
#include <QPointer>
#include <QScreen>
#include <QTimer>
#include <QWindow>

#include "DisplayRepair.h"

namespace tuxintosh::display {

// XWayland may keep the second fullscreen surface on the first monitor
// after a cable is reconnected. Reuse that surface. A Close event on it
// would request shutdown of the whole Mac.
class ReplugWatch final : public QObject {
 public:
  ReplugWatch(QMainWindow& window, QMainWindow& secondary, QScreen* left, QScreen* right)
      : QObject(&window), primary_(window), secondary_(&secondary),
        left_(left), right_(right), repair_(output(left), output(right)) {
    timer_.setInterval(200);
    connect(&timer_, &QTimer::timeout, this, &ReplugWatch::sample);
    watch(left);
    watch(right);
    connect(qApp, &QGuiApplication::screenRemoved, this, [this](QScreen* screen) {
      timer_.stop();
      if (screen != right_) return repair_.disable();
      right_.clear();
      repair_.lostRight();
    });
    connect(qApp, &QGuiApplication::screenAdded, this, [this](QScreen* screen) {
      if (!left_ || right_ || screen == left_ || !repair_.addedRight()) {
        timer_.stop();
        return repair_.disable();
      }
      right_ = screen;
      watch(screen);
      timer_.start();
    });
  }

 private:
  static Output output(QScreen* screen) {
    const QRect g = screen->geometry();
    return {g.x(), g.y(), g.width(), g.height(), screen->devicePixelRatio(), screen->refreshRate()};
  }
  void watch(QScreen* screen) {
    auto changed = [this] { repair_.changed(); };
    connect(screen, &QScreen::geometryChanged, this, changed);
    connect(screen, &QScreen::refreshRateChanged, this, changed);
  }
  static bool ready(const QMainWindow& w) {
    return w.windowHandle() && w.isVisible() && w.isFullScreen() && !w.isMinimized() &&
           w.centralWidget() && w.centralWidget()->isEnabled();
  }
  void sample() {
    using Action = DisplayRepair::Action;
    if (!left_ || !right_ || !secondary_ || QGuiApplication::screens().size() != 2 ||
        !ready(primary_) || !ready(*secondary_)) {
      timer_.stop();
      return;
    }
    auto& window = *secondary_;
    const bool aligned = left_->virtualSiblings().contains(right_) && primary_.screen() == left_ &&
                         primary_.frameGeometry() == left_->geometry();
    const bool safe = !QApplication::activeModalWidget() && !QApplication::activePopupWidget() &&
                      !QApplication::mouseButtons();
    const bool misplaced = window.screen() == left_ && window.frameGeometry() == left_->geometry();
    const bool correct = window.screen() == right_ && window.frameGeometry() == right_->geometry();
    const auto action = repair_.sample(output(left_), output(right_), aligned, safe && misplaced, correct);
    if (action == Action::MoveRight) {
      // Both screens are virtual siblings. Keep this window mapped. Using
      // setWindowState avoids showFullScreen's request for activation.
      const auto state = window.windowState() & ~Qt::WindowActive;
      const QPointer<QScreen> target = right_;
      window.setWindowState(state & ~Qt::WindowFullScreen);
      if (target && window.windowHandle()) {
        window.windowHandle()->setScreen(target);
        if (target) window.setGeometry(target->geometry());
      }
      window.setWindowState(state);
      qInfo() << "Tuxintosh requested display 2 placement after reconnect";
    } else if (action != Action::Wait) {
      timer_.stop();
      if (action == Action::Unconfirmed)
        qWarning() << "Tuxintosh could not confirm display 2. Use Ctrl+Alt+Escape to restart macOS.";
    }
  }

  QMainWindow& primary_;
  QPointer<QMainWindow> secondary_;
  QPointer<QScreen> left_, right_;
  DisplayRepair repair_;
  QTimer timer_;
};

}  // namespace tuxintosh::display
