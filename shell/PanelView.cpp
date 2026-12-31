// SPDX-License-Identifier: GPL-3.0-or-later

#include "PanelView.h"
#include "CursorWire.h"
#include <limits.h>

#include <QApplication>
#include <QCursor>
#include <QGuiApplication>
#include <QEvent>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFocusEvent>
#include <QFontDatabase>
#include <QLabel>
#include <QMimeData>
#include <QSocketNotifier>
#include <QUrl>
#include <QWheelEvent>
#include <QWindow>

#include "PanelLink.h"
#include "GpuPanel.h"
#include <QResizeEvent>
#include <cstring>
#include <cerrno>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>
#include "panel_link.h"

namespace {

constexpr quint32 kControl = 0xe0, kUpArrow = 0x52;  // USB keyboard usages

// Qt key to USB HID keyboard usage (usage page 7). 0: no usage.
quint32 hidUsage(int key) {
  if (key >= Qt::Key_A && key <= Qt::Key_Z) return 0x04 + static_cast<quint32>(key - Qt::Key_A);
  if (key >= Qt::Key_1 && key <= Qt::Key_9) return 0x1E + static_cast<quint32>(key - Qt::Key_1);
  if (key >= Qt::Key_F1 && key <= Qt::Key_F12) return 0x3A + static_cast<quint32>(key - Qt::Key_F1);
  switch (key) {
    case Qt::Key_0: return 0x27;
    case Qt::Key_Return: case Qt::Key_Enter: return 0x28;
    case Qt::Key_Escape: return 0x29;
    case Qt::Key_Backspace: return 0x2A;
    case Qt::Key_Tab: return 0x2B;
    case Qt::Key_Backtab: return 0x2B;  // Tab with Shift, which Qt gives its own name
    case Qt::Key_Space: return 0x2C;
    case Qt::Key_Minus: return 0x2D;
    case Qt::Key_Equal: return 0x2E;
    case Qt::Key_BracketLeft: return 0x2F;
    case Qt::Key_BracketRight: return 0x30;
    case Qt::Key_Backslash: return 0x31;
    case Qt::Key_Semicolon: return 0x33;
    case Qt::Key_Apostrophe: return 0x34;
    case Qt::Key_QuoteLeft: return 0x35;
    case Qt::Key_Comma: return 0x36;
    case Qt::Key_Period: return 0x37;
    case Qt::Key_Slash: return 0x38;
    case Qt::Key_Delete: return 0x4C;
    case Qt::Key_Home: return 0x4A;
    case Qt::Key_End: return 0x4D;
    case Qt::Key_PageUp: return 0x4B;
    case Qt::Key_PageDown: return 0x4E;
    case Qt::Key_Right: return 0x4F;
    case Qt::Key_Left: return 0x50;
    case Qt::Key_Down: return 0x51;
    case Qt::Key_Up: return 0x52;
    case Qt::Key_Control: return 0xE0;
    case Qt::Key_Shift: return 0xE1;
    case Qt::Key_Alt: return 0xE2;   // Option
    case Qt::Key_Super_L:
    case Qt::Key_Meta: return 0xE3;  // Command
    case Qt::Key_Super_R: return 0xE7;
    case Qt::Key_AltGr: return 0xE6;
    case Qt::Key_CapsLock: return 0x39;
    case Qt::Key_Insert: return 0x49;
    case Qt::Key_Print: return 0x46;
    case Qt::Key_ScrollLock: return 0x47;
    case Qt::Key_Pause: return 0x48;
    case Qt::Key_NumLock: return 0x53;
    case Qt::Key_Menu: return 0x65;
    default: return 0;
  }
}

// XKB evdev keycodes are the Linux physical key number plus eight. In
// capture mode use the physical keyboard, including shifted punctuation,
// the numeric keypad and separate left and right modifiers. The guest
// layout produces the text. Qt's logical key is the fallback elsewhere.
quint32 capturedUsage(const QKeyEvent* e) {
  static constexpr quint8 hid[] = {
    0, 0x29, 0x1e, 0x1f, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25,  // 0..9
    0x26, 0x27, 0x2d, 0x2e, 0x2a, 0x2b, 0x14, 0x1a, 0x08, 0x15,
    0x17, 0x1c, 0x18, 0x0c, 0x12, 0x13, 0x2f, 0x30, 0x28, 0xe0,
    0x04, 0x16, 0x07, 0x09, 0x0a, 0x0b, 0x0d, 0x0e, 0x0f, 0x33,
    0x34, 0x35, 0xe1, 0x31, 0x1d, 0x1b, 0x06, 0x19, 0x05, 0x11,
    0x10, 0x36, 0x37, 0x38, 0xe5, 0x55, 0xe2, 0x2c, 0x39, 0x3a,
    0x3b, 0x3c, 0x3d, 0x3e, 0x3f, 0x40, 0x41, 0x42, 0x43, 0x53,
    0x47, 0x5f, 0x60, 0x61, 0x56, 0x5c, 0x5d, 0x5e, 0x57, 0x59,
    0x5a, 0x5b, 0x62, 0x63, 0, 0, 0x64, 0x44, 0x45, 0,
    0, 0, 0, 0, 0, 0, 0x58, 0xe4, 0x54, 0x46,
    0xe6, 0, 0x4a, 0x52, 0x4b, 0x50, 0x4f, 0x4d, 0x51, 0x4e,
    0x49, 0x4c, 0, 0, 0, 0, 0, 0x67, 0, 0x48,
    0, 0x85, 0, 0, 0, 0xe3, 0xe7, 0x65
  };
  if (e->nativeScanCode() >= 8 && QGuiApplication::platformName() == QStringLiteral("xcb")) {
    const quint32 code = e->nativeScanCode() - 8;
    if (code < sizeof hid && hid[code]) return hid[code];
    if (code >= 183 && code <= 194) return 0x68 + code - 183;
  }
  return hidUsage(e->key());
}

// USB HID Consumer Control (usage page 0x0c) for hardware media/volume keys so
// macOS displays its native volume HUD and routes Play/Pause/Next/Prev to media apps.
quint32 consumerUsage(const QKeyEvent* e) {
  if (e->nativeScanCode() >= 8 && QGuiApplication::platformName() == QStringLiteral("xcb")) {
    switch (e->nativeScanCode() - 8) {
      case 113: return 0xe2;  // KEY_MUTE -> Mute
      case 114: return 0xea;  // KEY_VOLUMEDOWN -> Volume Decrement
      case 115: return 0xe9;  // KEY_VOLUMEUP -> Volume Increment
      case 163: return 0xb5;  // KEY_NEXTSONG -> Scan Next Track
      case 164:               // KEY_PLAYPAUSE
      case 200:               // KEY_PLAYCD
      case 201: return 0xcd;  // KEY_PAUSECD -> Play/Pause
      case 165: return 0xb6;  // KEY_PREVIOUSSONG -> Scan Previous Track
      case 166: return 0xb7;  // KEY_STOPCD -> Stop
      default: break;
    }
  }
  switch (e->key()) {
    case Qt::Key_VolumeMute: return 0xe2;
    case Qt::Key_VolumeDown: return 0xea;
    case Qt::Key_VolumeUp: return 0xe9;
    case Qt::Key_MediaTogglePlayPause:
    case Qt::Key_MediaPlay:
    case Qt::Key_MediaPause: return 0xcd;
    case Qt::Key_MediaNext: return 0xb5;
    case Qt::Key_MediaPrevious: return 0xb6;
    case Qt::Key_MediaStop: return 0xb7;
    default: return 0;
  }
}

// Apple uses the number row, even when Shift has changed Qt's logical key
// to a punctuation character. Do not interpret the keypad or a separate
// national-layout punctuation key as a screenshot request.
quint32 screenshotDigit(const QKeyEvent* e) {
  if (e->modifiers().testFlag(Qt::KeypadModifier)) return 0;
  const quint32 scan = e->nativeScanCode();
  if (scan >= 8 && QGuiApplication::platformName() == QStringLiteral("xcb"))
    return scan >= 12 && scan <= 14 ? 0x20 + scan - 12 : 0;
  switch (e->key()) {
    case Qt::Key_3: case Qt::Key_NumberSign: case Qt::Key_sterling: return 0x20;
    case Qt::Key_4: case Qt::Key_Dollar: return 0x21;
    case Qt::Key_5: case Qt::Key_Percent: return 0x22;
    default: return 0;
  }
}

Qt::KeyboardModifiers screenshotModifiers(const QKeyEvent* e, const QSet<quint32>& held) {
  auto mods = e->modifiers();
  if (held.contains(0xe3) || held.contains(0xe7)) mods |= Qt::MetaModifier;
  if (held.contains(0xe1) || held.contains(0xe5)) mods |= Qt::ShiftModifier;
  if (held.contains(0xe0) || held.contains(0xe4)) mods |= Qt::ControlModifier;
  if (held.contains(0xe2) || held.contains(0xe6)) mods |= Qt::AltModifier;
  constexpr auto required = Qt::MetaModifier | Qt::ShiftModifier;
  constexpr auto mask = required | Qt::AltModifier | Qt::GroupSwitchModifier | Qt::KeypadModifier;
  return (mods & mask) == required ? mods : Qt::NoModifier;
}

// A receiver can disappear even after open succeeds. Block SIGPIPE only on
// this thread and consume only a new signal from our own failed write.
bool writeCaptureRequest(int fd, const char (&request)[2]) {
  sigset_t block, previous, pending;
  sigemptyset(&block);
  sigaddset(&block, SIGPIPE);
  if (pthread_sigmask(SIG_BLOCK, &block, &previous) != 0) return false;
  bool sent = false;
  if (sigpending(&pending) == 0) {
    ssize_t n;
    do n = ::write(fd, request, sizeof request); while (n < 0 && errno == EINTR);
    if (n < 0 && errno == EPIPE && !sigismember(&pending, SIGPIPE)) {
      const timespec zero{};
      while (sigtimedwait(&block, nullptr, &zero) < 0 && errno == EINTR) {}
    }
    sent = n == sizeof request;
  }
  pthread_sigmask(SIG_SETMASK, &previous, nullptr);
  return sent;
}

// Use the launcher-provided per-session FIFO only. No arbitrary commands,
// paths or pixels pass over it. Fall back to physical HID when unavailable.
bool requestScreenshot(quint32 usage, bool control) {
  const QByteArray path = qgetenv("TUX_CAPTURE_PIPE");
  if (!path.startsWith('/')) return false;
  const int fd = ::open(path.constData(), O_WRONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC | O_NOCTTY);
  if (fd < 0) return false;
  struct stat st{};
  const char request[2] = {char('3' + (usage - 0x20)), control ? '1' : '0'};
  const bool sent = fstat(fd, &st) == 0 && S_ISFIFO(st.st_mode) &&
                    st.st_uid == geteuid() && !(st.st_mode & 0077) &&
                    writeCaptureRequest(fd, request);
  ::close(fd);
  return sent;
}

}  // namespace

PanelView::PanelView(PanelLink* link, bool unpaced, QWidget* parent, PanelView* primary)
    : QWidget(parent), peer_(primary), secondary_(primary != nullptr), unpaced_(unpaced), link_(link) {
  if (primary) {
    primary->peer_ = this;
    relative_ = primary->relative_;
  } else {
    relative_ = std::make_shared<RelativeInput>(
        [this] { return captureAllowed() || (peer_ && peer_->captureAllowed()); },
        [this] {
          if (peer_ && peer_->capture_.active()) peer_->releaseInput();
          else releaseInput();
        });
    relative_->lockChanged = [view = QPointer<PanelView>(this)] {
      if (view && view->guestCursor_) view->applyCursor();
    };
    watchCursor();
  }
  setAcceptDrops(true);
  captureTimer_.setSingleShot(true);
  connect(&captureTimer_, &QTimer::timeout, this, &PanelView::acquireInput);
  holdTimer_.setSingleShot(true);
  holdTimer_.setTimerType(Qt::PreciseTimer);
  connect(&holdTimer_, &QTimer::timeout, this, [this] {
    if (!f6Down_ || !f6Held_.isValid() || !capture_.active() || !canCapture()) return;
    const qint64 remaining = unlockMs - f6Held_.elapsed();
    if (remaining > 0) holdTimer_.start(int(remaining));
    // A key-up may be queued while a frame is in flight. Check the
    // physical state before declaring a hold, then defer to key-up.
    else if (capture_.keyStillDown(f6Scan_)) finishHold();
  });
  connect(link_, &PanelLink::relativeAvailable, this, &PanelView::startRelative);
  missionTimer_.setSingleShot(true);
  missionTimer_.setTimerType(Qt::PreciseTimer);
  connect(&missionTimer_, &QTimer::timeout, this, &PanelView::advanceMissionControl);
  noticeTimer_.setSingleShot(true);
  connect(&noticeTimer_, &QTimer::timeout, this, [this] {
    if (notice_) notice_->hide();
  });
  connect(link_, &PanelLink::connectedChanged, this, [this](bool on) {
    if (!on) releaseInput();
    else requestCapture();
  });
  setFocusPolicy(Qt::StrongFocus);
  setAttribute(Qt::WA_InputMethodEnabled, false);
  setMouseTracking(true);
  setMinimumSize(320, 200);
  sampleTimer_.setTimerType(Qt::PreciseTimer);
  connect(&sampleTimer_, &QTimer::timeout, this, &PanelView::samplePerformance);
  gpu_ = GpuPanel::create(this);
  // The raster fallback also understands native damage. Keep the legacy
  // path as the default for software unless throughput testing was requested.
  if (gpu_ || unpaced_) link_->enableNativeFrames(gpu_ != nullptr);
  if (!gpu_) return;
  if (!secondary_) connect(link_, &PanelLink::gpuFrame, gpu_, &GpuPanel::receiveGpu);
  connect(gpu_, &QOpenGLWidget::frameSwapped, this, &PanelView::framePresented);
  if (timing_.staging())
    connect(gpu_, &QOpenGLWidget::aboutToCompose, this, [this] { timing_.composing(); });
  connect(gpu_, &GpuPanel::renderer, this, &PanelView::rendererChanged);
  connect(gpu_, &GpuPanel::failed, this, [this] {
    if (!gpu_) return;
    if (gpu_->showingGpu()) image_ = {};
    gpu_->hide();
    gpu_->deleteLater();
    gpu_ = nullptr;
    // An existing native link may still send BGRX. QPainter requires opaque alpha.
    if (image_.format() == QImage::Format_RGB32) {
      for (int y = 0; y < image_.height(); ++y) {
        QRgb* p = reinterpret_cast<QRgb*>(image_.scanLine(y));
        if (!p) break;  // Detaching a borrowed image can fail under pressure.
        for (int x = 0; x < image_.width(); ++x) p[x] |= 0xff000000u;
      }
    }
    emit rendererChanged(QString());
    update();
  }, Qt::QueuedConnection);
}

QSize PanelView::sizeHint() const { return image_.isNull() ? QSize(1280, 800) : image_.size(); }

void PanelView::setPerformanceOverlay(bool enabled) {
  if (sampleTimer_.isActive() == enabled) return;
  if (!enabled) {
    sampleTimer_.stop();
    const QRect old = overlay_->geometry();
    overlay_->hide();
    // Also expose the OpenGL child when the guest has stopped sending frames.
    if (gpu_) gpu_->update(old);
    else update(old);
    return;
  }
  if (!overlay_) {
    overlay_ = new QLabel(this);
    overlay_->setAttribute(Qt::WA_TransparentForMouseEvents);
    overlay_->setFocusPolicy(Qt::NoFocus);
    QFont font = QFontDatabase::systemFont(QFontDatabase::FixedFont);
    font.setPixelSize(13);
    overlay_->setFont(font);
    overlay_->setStyleSheet(QStringLiteral(
        "QLabel { color: #f7f8fa; background: rgba(12, 15, 20, 180); border-radius: 6px; padding: 4px 9px; }"));
  }
  // Start a fresh sample on every enable, excluding all time the label was hidden.
  delivered_ = sampled_ = painted_ = presented_ = 0;
  drawn_ = rendered_ = intervals_ = 0;
  intervalNs_ = sampleNs_ = 0;
  lastPresentNs_ = -1;
  clock_.start();
  sampleTimer_.start(1000);
  overlay_->setText(tr("Measuring…"));
  positionOverlay();
}

void PanelView::positionOverlay() {
  if (!sampleTimer_.isActive()) return;
  if (!on_ || image_.isNull() || overlay_->text().isEmpty()) {
    overlay_->hide();
    return;
  }
  // Anchor to the scaled picture, not a letterbox bar or the outer window.
  const QRectF picture = pictureRect();
  overlay_->adjustSize();
  overlay_->move(qRound(picture.left()) + 12,
                 qMax(qRound(picture.top()), qRound(picture.bottom()) - overlay_->height() - 12));
  overlay_->show();
  overlay_->raise();
}

// One delivery is a validated picture or damage message. Several can be
// coalesced into one draw. Count that draw once, only when it reaches a swap.
// Resizing, exposing the window and repainting the label do not add frames.
void PanelView::framePainted() {
  if (gpu_) timing_.painted(image_.width(), image_.height());
  if (!sampleTimer_.isActive() || painted_ == delivered_) return;
  painted_ = delivered_;
  ++drawn_;
}

void PanelView::framePresented() {
  if (timing_.pending() && gpu_ && on_ && !image_.isNull()) {
    const QWindow* top = window()->windowHandle();
    timing_.swapped(secondary_, isVisible() && top && top->isExposed() &&
                    top->windowState() != Qt::WindowMinimized);
  }
  if (!sampleTimer_.isActive() || !on_ || image_.isNull() || presented_ == painted_) return;
  presented_ = painted_;
  ++rendered_;
  const qint64 now = clock_.nsecsElapsed();
  if (lastPresentNs_ >= 0) {
    intervalNs_ += now - lastPresentNs_;
    ++intervals_;
  }
  lastPresentNs_ = now;
}

void PanelView::samplePerformance() {
  const qint64 now = clock_.nsecsElapsed();
  const qint64 elapsed = now - sampleNs_;
  if (elapsed <= 0) return;
  sampleNs_ = now;
  const quint64 received = delivered_ - sampled_;
  sampled_ = delivered_;
  const double fps = rendered_ * 1e9 / elapsed;
  const double drawFps = drawn_ * 1e9 / elapsed;
  const double incoming = received * 1e9 / elapsed;
  const double ms = intervals_ ? intervalNs_ / (1e6 * intervals_) : 0;
  const QString target = targetHz_ ? QString::number(targetHz_) : QStringLiteral("--");
  const bool idle = !received && !drawn_ && !rendered_;
  const QString text = idle
      ? QStringLiteral("Idle   %1 Hz").arg(target)
      : QStringLiteral("%1 FPS   %2 in   %3 Hz   %4 ms")
            .arg(fps, 0, 'f', 1).arg(incoming, 0, 'f', 1).arg(target)
            .arg(intervals_ ? QString::number(ms, 'f', 1) : QStringLiteral("--"));
  if (text != overlay_->text()) {
    overlay_->setText(text);
    positionOverlay();
  }
  qInfo().noquote() << QStringLiteral("Tuxintosh performance t_ms=%1 elapsed_ms=%2 rendered=%3 delivered=%4 "
                                     "rendered_fps=%5 delivered_fps=%6 target_hz=%7 frame_ms=%8 renderer=%9 "
                                     "draws=%10 draw_fps=%11 idle=%12 unpaced=%13")
                           .arg(now / 1000000).arg(elapsed / 1e6, 0, 'f', 2).arg(rendered_).arg(received)
                           .arg(fps, 0, 'f', 2).arg(incoming, 0, 'f', 2).arg(targetHz_)
                           .arg(intervals_ ? QString::number(ms, 'f', 3) : QStringLiteral("na"))
                           .arg(gpu_ ? QStringLiteral("OpenGL") : QStringLiteral("QPainter"))
                           .arg(drawn_).arg(drawFps, 0, 'f', 2).arg(int(idle)).arg(int(unpaced_));
  if (!rendered_) lastPresentNs_ = -1;
  drawn_ = rendered_ = intervals_ = 0;
  intervalNs_ = 0;
}

void PanelView::setFrame(const QImage& image, QRect area) {
  // A failed GL context can leave a native connection delivering BGRX.
  // The raster path needs opaque alpha even when the packet is a full picture.
  if (!gpu_ && image.format() == QImage::Format_RGB32) {
    setPatch(image.size(), image.rect(),
             QByteArrayView(reinterpret_cast<const char*>(image.constBits()), image.sizeInBytes()));
    return;
  }
  if (gpu_) timing_.received();
  const bool resized = image.size() != image_.size();
  image_ = image;
  repaintArea(resized || area.isEmpty() ? image_.rect() : area, resized);
}

void PanelView::setPatch(QSize canvas, QRect area, QByteArrayView bytes) {
  const bool resized = image_.size() != canvas;
  if (resized || image_.format() != QImage::Format_RGB32) {
    if (area != QRect(QPoint(), canvas)) return;
    image_ = QImage(canvas, QImage::Format_RGB32);
  }
  if (image_.isNull()) return;
  if (gpu_) timing_.received();
  const int stride = 4 * area.width();
  // A read-only shared image detaches on the first small patch.
  auto* line = image_.scanLine(area.y());
  if (!line) return;
  auto* dst = line + 4 * area.x();
  const qsizetype pitch = image_.bytesPerLine();
  if (pitch == stride) {
    memcpy(dst, bytes.data(), bytes.size());
  } else {
    for (int y = 0; y < area.height(); ++y)
      memcpy(dst + y * pitch, bytes.data() + y * stride, stride);
  }
  if (!gpu_) {
    for (int y = 0; y < area.height(); ++y) {
      QRgb* row = reinterpret_cast<QRgb*>(dst + y * pitch);
      for (int x = 0; x < area.width(); ++x) row[x] |= 0xff000000u;
    }
  }
  repaintArea(area, resized);
}

void PanelView::repaintArea(QRect area, bool resized) {
  if (sampleTimer_.isActive()) ++delivered_;
  if (resized) {
    requestCapture();
    updateGeometry();
    positionOverlay();
    refreshHostCursor();
  }
  if (!gpu_) {
    if (unpaced_ && isVisible()) repaint();
    else update();
    return;
  }
  if (gpu_->geometry() != rect()) gpu_->setGeometry(rect());
  gpu_->changed(area);
  if (gpu_->isHidden()) {
    gpu_->show();
    if (sampleTimer_.isActive()) overlay_->raise();
    if (!gpu_->isValid() && isVisible()) emit gpu_->failed();
  }
}

void PanelView::resizeEvent(QResizeEvent* e) {
  QWidget::resizeEvent(e);
  if (gpu_) gpu_->setGeometry(rect());
  positionOverlay();
  refreshHostCursor();
}

void PanelView::setPower(bool on) {
  if (!on && gpu_) gpu_->saveDirect();
  if (on && !on_) requestCapture();
  on_ = on;
  if (!on) { timing_.clear(); releaseInput(); }
  refreshHostCursor();
  positionOverlay();
  if (gpu_) gpu_->update();
  else update();
}

void PanelView::clear() {
  timing_.clear();
  releaseInput();
  if (gpu_) gpu_->hide();
  image_ = QImage();
  setOverGuest(false);
  painted_ = presented_ = delivered_;
  lastPresentNs_ = -1;
  positionOverlay();
  update();
}

QRectF PanelView::pictureRect() const {
  if (image_.isNull()) return QRectF();
  const QSizeF s = QSizeF(image_.size()).scaled(QSizeF(size()), Qt::KeepAspectRatio);
  return QRectF(QPointF((width() - s.width()) / 2, (height() - s.height()) / 2), s);
}

// The guest bridge opens its end only when a compatible reader exists.
// Until it confirms that the software cursor is hidden, retain XI2 input
// and the cursor in the panel image.
void PanelView::watchCursor() {
  const QByteArray dir = qgetenv("TUX_BRIDGE_DIR");
  if (!dir.startsWith('/') || qgetenv("TUX_HOST_CURSOR") == "0" ||
      qEnvironmentVariableIntValue("TUX_DUAL_DISPLAY") ||
      qEnvironmentVariableIntValue("TUX_RAW_MOUSE") ||
      qEnvironmentVariableIntValue("TUX_ABSOLUTE_MOUSE")) return;
  const int fd = open((dir + "/cursor").constData(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
  if (fd < 0) return;
  struct stat st{};
  if (fstat(fd, &st) || !S_ISFIFO(st.st_mode) || st.st_uid != geteuid() ||
      st.st_nlink != 1 || (st.st_mode & 0777) != 0600) {
    ::close(fd);
    return;
  }
  static_assert(sizeof(TXCursor) <= PIPE_BUF);
  auto* notify = new QSocketNotifier(fd, QSocketNotifier::Read, this);
  connect(notify, &QObject::destroyed, [fd] { ::close(fd); });
  connect(notify, &QSocketNotifier::activated, this, [this, notify, fd] {
    TXCursor packet{};
    const auto n = ::read(fd, &packet, sizeof packet);
    if (n < 0 && (errno == EINTR || errno == EAGAIN)) return;
    if (n != sizeof packet || packet.magic != TXCursorMagic ||
        packet.width > TXCursorSide || packet.height > TXCursorSide ||
        packet.hotX >= packet.width || packet.hotY >= packet.height) {
      notify->setEnabled(false);
      notify->deleteLater();
      guestCursor_.reset();
      applyCursor();
      startRelative();
      // Reopen after EOF so a restarted bridge can hand off again.
      if (n == 0) QTimer::singleShot(100, this, &PanelView::watchCursor);
      return;
    }
    const QImage image(reinterpret_cast<const uchar*>(packet.pixels), packet.width, packet.height,
                       TXCursorSide * 4, QImage::Format_ARGB32_Premultiplied);
    const bool first = !guestCursor_;
    guestCursor_.emplace(QPixmap::fromImage(image.copy()), packet.hotX, packet.hotY);
    if (first) {
      relative_->stopGuest();
      qInfo("Tuxintosh native host cursor active");
    }
    applyCursor();
  });
}

void PanelView::applyCursor() {
  if (!overGuest_) unsetCursor();
  else if (guestCursor_ && !relative_->locked()) setCursor(*guestCursor_);
  else setCursor(Qt::BlankCursor);
}

void PanelView::setOverGuest(bool on) {
  if (overGuest_ == on) return;
  overGuest_ = on;
  applyCursor();
}

bool PanelView::desktopActive() const {
  return isActiveWindow() || (peer_ && peer_->isActiveWindow());
}

bool PanelView::captureAllowed() const {
  return capture_.active() && on_ && isActiveWindow() && hasFocus();
}

void PanelView::refreshHostCursor() {
  setOverGuest(on_ && !image_.isNull() && isVisible() && desktopActive() &&
                      (capture_.active() || pictureRect().contains(mapFromGlobal(QCursor::pos()))));
}

bool PanelView::event(QEvent* e) {
  switch (e->type()) {
    case QEvent::ShortcutOverride:
      if (capture_.active() || static_cast<QKeyEvent*>(e)->key() == Qt::Key_F5 ||
          static_cast<QKeyEvent*>(e)->key() == Qt::Key_F6 ||
          (screenshotModifiers(static_cast<QKeyEvent*>(e), keysDown_) &&
           screenshotDigit(static_cast<QKeyEvent*>(e)))) {
        e->accept();
        return true;
      }
      break;
    case QEvent::FocusIn:
    case QEvent::Show:
    case QEvent::WindowActivate:
      requestCapture();
      [[fallthrough]];
    case QEvent::Enter:
      refreshHostCursor();
      break;
    case QEvent::WindowDeactivate:
    case QEvent::Hide:
      releaseInput();
      [[fallthrough]];
    case QEvent::Leave:
      setOverGuest(capture_.active());
      break;
    default:
      break;
  }
  return QWidget::event(e);
}

void PanelView::paintEvent(QPaintEvent*) {
  QPainter p(this);
  p.fillRect(rect(), Qt::black);
  if (image_.isNull()) {
    if (immersive_) return;
    p.setPen(QColor(160, 160, 160));
    p.drawText(rect(), Qt::AlignCenter, tr("No picture. Start the kernel."));
    return;
  }
  if (gpu_ || !on_) return;
  p.setRenderHint(QPainter::SmoothPixmapTransform);
  p.drawImage(pictureRect(), image_);
  // The raster path has no frameSwapped signal. Count the completed paint.
  p.end();
  framePainted();
  framePresented();
}

// The mouse goes to the guest as a position on the picture and the buttons that are down.
// A press that started on the picture keeps the pointer until its release, so a drag can
// leave the picture. Other positions outside the picture are not sent.
void PanelView::pointer(QMouseEvent* e) {
  const QRectF r = pictureRect();
  if (r.isEmpty()) return;
  quint32 buttons = 0;
  if (e->buttons() & Qt::LeftButton) buttons |= kPointerLeft;
  if (e->buttons() & Qt::RightButton) buttons |= kPointerRight;
  if (e->buttons() & Qt::MiddleButton) buttons |= kPointerMiddle;
  if (buttons || pointerButtons_) {
    superCandidate_ = 0;
    endMissionControl(true);
  }
  if (relative_->guestActive()) {
    // Use one XI2 stream for both buttons and motion. Qt may deliver its
    // compressed moves and button changes before or after an entire drag.
    return;
  }
  if (relative_->locked()) {
    if (buttons != pointerButtons_) {
      if (peer_ && link_->supportsRelative()) link_->sendRelative(0, 0, buttons);
      else link_->sendPointer(pointerX_, pointerY_, buttons);
    }
    pointerButtons_=buttons;
    return;
  }
  // Qt keeps sending a drag to its original window until button release.
  // Resolve the global point against both viewports, including any bars.
  QPointF pos = e->position();
  QRectF viewport = r;
  bool right = secondary_;
  bool on = viewport.contains(pos);
  if (!on && peer_ && peer_->isVisible()) {
    const auto other = peer_->mapFromGlobal(e->globalPosition());
    const auto otherRect = peer_->pictureRect();
    if (otherRect.contains(other)) {
      pos = other;
      viewport = otherRect;
      right = peer_->secondary_;
      on = true;
    }
  }
  setOverGuest(on && on_ && desktopActive());
  if (!on && !(inside_ && (buttons || pointerButtons_))) {
    inside_ = false;
    return;
  }
  inside_ = true;
  const float x = static_cast<float>(qBound(0.0, (pos.x() - viewport.x()) / viewport.width(), 1.0));
  const float y = static_cast<float>(qBound(0.0, (pos.y() - viewport.y()) / viewport.height(), 1.0));
  pointerX_ = x;
  pointerY_ = y;
  pointerButtons_ = buttons;
  if (peer_) link_->sendDesktopPointer(right, image_.size(), x, y, buttons);
  else link_->sendPointer(x, y, buttons);
}

void PanelView::mousePressEvent(QMouseEvent* e) {
  setFocus();
  if (!capture_.active() && link_->captureWanted()) requestCapture();
  pointer(e);
}

void PanelView::mouseMoveEvent(QMouseEvent* e) { pointer(e); }

void PanelView::mouseReleaseEvent(QMouseEvent* e) { pointer(e); }

void PanelView::wheel(float x, float y) {
  if (!on_ || image_.isNull() || (!x && !y)) return;
  superCandidate_ = 0;
  endMissionControl(true);
  link_->sendWheel(-y, -x);
}

void PanelView::wheelEvent(QWheelEvent* e) {
  e->accept();
  if (capture_.active() || !pictureRect().contains(e->position())) return;
  const QPoint a = e->angleDelta(), p = e->pixelDelta();
  // Keep zoom gestures and the separate F6 grab path at one step per notch.
  const bool shortcut = e->modifiers() & (Qt::ControlModifier | Qt::MetaModifier | Qt::AltModifier);
  const float lines = shortcut ? 1.f : qBound(1, QApplication::wheelScrollLines(), 10);
  if (!a.isNull()) wheel(a.x() * lines / 120.f, a.y() * lines / 120.f);
  else wheel(p.x() / 40.f, p.y() / 40.f);
}

// HostCapture requests a core X11 grab. Qt's XI2 backend drops core wheel
// buttons during it, even though the server sent them to our XID. Consume
// only the grabbed window's 4-7 pair, once per press. The X server has
// already mapped the physical buttons, including high-resolution wheels.
bool PanelView::nativeEventFilter(const QByteArray& type, void* message, qintptr*) {
  if (!capture_.active() || type != "xcb_generic_event_t" || !message) return false;
  const auto* event = static_cast<const xcb_generic_event_t*>(message);
  const auto kind = event->response_type & 0x7f;
  if (kind == XCB_FOCUS_OUT) {
    const auto* focus = static_cast<const xcb_focus_out_event_t*>(message);
    // Qt may suppress focus transitions during a keyboard grab. Ignore
    // the grab's own notifications, but yield promptly to a real window.
    if (focus->event == window()->effectiveWinId() && focus->detail != XCB_NOTIFY_DETAIL_INFERIOR &&
        (focus->mode == XCB_NOTIFY_MODE_NORMAL || focus->mode == XCB_NOTIFY_MODE_WHILE_GRABBED))
      releaseInput();
    return false;
  }
  if (kind != XCB_BUTTON_PRESS && kind != XCB_BUTTON_RELEASE) return false;
  const auto* button = static_cast<const xcb_button_press_event_t*>(message);
  if (button->event != window()->effectiveWinId() || button->detail < 4 || button->detail > 7)
    return false;
  if (kind == XCB_BUTTON_PRESS && isActiveWindow() && hasFocus()) {
    const auto n = button->detail;
    wheel((n == 6) - (n == 7), (n == 4) - (n == 5));
  }
  return true;
}

void PanelView::captureNotice(const QString& text) {
  if (!notice_) {
    notice_ = new QLabel(this);
    notice_->setAttribute(Qt::WA_TransparentForMouseEvents);
    notice_->setFocusPolicy(Qt::NoFocus);
    notice_->setStyleSheet(QStringLiteral("QLabel { color: white; background: rgba(22,22,25,220); "
                                          "font-size: 14px; border-radius: 9px; padding: 9px 17px; }"));
  }
  notice_->setText(text);
  notice_->adjustSize();
  notice_->move((width() - notice_->width()) / 2, 44);
  notice_->show();
  notice_->raise();
  noticeTimer_.start(1900);
}

// Send the native Mission Control shortcut on an isolated Super tap.
// Command is forwarded immediately, so real Command chords (including
// Command-Space) keep their physical order. Give the guest time to see
// Command lift before switching to Control and pressing the up arrow.
void PanelView::advanceMissionControl() {
  if (!capture_.active() || !hasFocus() || !isActiveWindow() || !on_ || !link_->connected()) {
    endMissionControl(false);
    return;
  }
  switch (missionStep_) {
    case MissionStep::Idle: return;
    case MissionStep::PressControl:
      link_->sendKey(7, kControl, true);
      missionStep_ = MissionStep::PressUp;
      break;
    case MissionStep::PressUp:
      link_->sendKey(7, kUpArrow, true);
      missionStep_ = MissionStep::ReleaseUp;
      break;
    case MissionStep::ReleaseUp:
      link_->sendKey(7, kUpArrow, false);
      missionStep_ = MissionStep::ReleaseControl;
      break;
    case MissionStep::ReleaseControl:
      endMissionControl(false);
      return;
  }
  missionTimer_.start(32);
}

void PanelView::endMissionControl(bool finishTap) {
  if (missionStep_ == MissionStep::Idle) return;
  missionTimer_.stop();
  // Flush the remaining chord before unrelated input. On blur, disconnect
  // or handoff, only lift keys whose presses actually reached the Mac.
  if (finishTap && missionStep_ == MissionStep::PressControl) {
    link_->sendKey(7, kControl, true);
    missionStep_ = MissionStep::PressUp;
  }
  if (finishTap && missionStep_ == MissionStep::PressUp) {
    link_->sendKey(7, kUpArrow, true);
    missionStep_ = MissionStep::ReleaseUp;
  }
  if (missionStep_ == MissionStep::ReleaseUp) link_->sendKey(7, kUpArrow, false);
  if (missionStep_ != MissionStep::PressControl) link_->sendKey(7, kControl, false);
  missionStep_ = MissionStep::Idle;
}

void PanelView::key(QKeyEvent* e, bool down) {
  const int key = e->key();
  if (!e->isAutoRepeat()) endMissionControl(key != Qt::Key_F6);
  if (key == Qt::Key_F5 || key == Qt::Key_F6) {
    e->accept();
    if (e->isAutoRepeat()) return;
    superCandidate_ = 0;
    if (key == Qt::Key_F6) {
      handleF6(e, down);
      return;
    }
    if (down && !f5Down_) {
      const bool show = !sampleTimer_.isActive();
      setPerformanceOverlay(show);
      if (peer_) peer_->setPerformanceOverlay(show);
    }
    f5Down_ = down;
    return;
  }
  if (e->isAutoRepeat()) return;  // the guest makes its own repeats
  if (const quint32 cusage = consumerUsage(e)) {
    superCandidate_ = 0;
    if (down) {
      if (consumerKeysDown_.contains(cusage)) link_->sendKey(0x0c, cusage, false);
      consumerKeysDown_.insert(cusage);
      link_->sendKey(0x0c, cusage, true);
    } else if (consumerKeysDown_.remove(cusage)) {
      link_->sendKey(0x0c, cusage, false);
    }
    e->accept();
    return;
  }
  // Always prefer physical evdev scancodes on XCB even if the grab is
  // momentarily inactive, so shifted punctuation and key-up tracking never desync.
  quint32 usage = capturedUsage(e);
  if (!usage) usage = hidUsage(key);
  const auto mods = down ? screenshotModifiers(e, keysDown_) : Qt::NoModifier;
  if (mods || screenshotKeys_ || (!down && !usage)) {
    if (const quint32 digit = screenshotDigit(e)) {
      const quint8 bit = quint8(1U << (digit - 0x20));
      if (screenshotKeys_ & bit) {
        if (!down) screenshotKeys_ &= ~bit;
        return;
      }
      if (mods) {
        superCandidate_ = 0;
        if (keysDown_.contains(digit)) return;
        if (on_ && hasFocus() && isActiveWindow() && link_->connected() &&
            requestScreenshot(digit, mods.testFlag(Qt::ControlModifier))) {
          screenshotKeys_ |= bit;  // consume matching release, even after modifiers lift
          return;
        }
        usage = digit;
      } else if (!down && keysDown_.contains(digit)) {
        usage = digit;
      }
    }
  }
  if (down && (!usage || !keysDown_.contains(usage))) superCandidate_ = 0;
  if (!usage) return;
  if (down) {
    if (keysDown_.contains(usage)) {
      // A prior key-up was lost (e.g. XWayland focus transition). Release the
      // stale state and still deliver this fresh press instead of dropping it.
      link_->sendKey(7, usage, false);
    }
    if (capture_.active() && (usage == 0xe3 || usage == 0xe7) &&
        keysDown_.isEmpty() && !pointerButtons_ && !f5Down_ && !f6Down_) {
      superCandidate_ = usage;
      superHeld_.start();
    }
    keysDown_.insert(usage);
  } else {
    if (!keysDown_.remove(usage)) return;
    const bool tap = superCandidate_ == usage && capture_.active() &&
                     superHeld_.isValid() && superHeld_.elapsed() <= 700;
    superCandidate_ = 0;
    if (tap) {
      link_->sendKey(7, usage, false);
      missionStep_ = MissionStep::PressControl;
      missionTimer_.start(24);
      return;
    }
  }
  link_->sendKey(7, usage, down);
}

void PanelView::setImmersive() {
  immersive_ = true;
  link_->setCaptureWanted(true);
  requestCapture();
}

bool PanelView::canCapture() const {
  return isVisible() && isEnabled() && isActiveWindow() && hasFocus() &&
         on_ && !image_.isNull() && link_->connected();
}

void PanelView::requestCapture() {
  if (!link_->captureWanted() || capture_.active() || captureTimer_.isActive()) return;
  grabAttempts_ = 0;
  captureTimer_.start(25); // let the focus transition and any previous grab finish
}

void PanelView::acquireInput() {
  if (!link_->captureWanted() || capture_.active() || !canCapture()) return;
  // Avoid changing key mappings during an existing keypress or drag.
  if (f6Down_ || pointerButtons_ || !keysDown_.isEmpty()) {
    captureTimer_.start(120);
    return;
  }
  const bool relative = link_->supportsRelative() && !qEnvironmentVariableIntValue("TUX_ABSOLUTE_MOUSE");
  if ((peer_ && peer_->capture_.active()) || !capture_.begin(this, !peer_ || relative)) {
    if (++grabAttempts_ < 10) captureTimer_.start(120);
    else captureNotice(tr("Input capture unavailable  ·  Tap F6 to retry"));
    return;
  }
  startRelative();
  if (peer_ && relative && !relative_->guestActive()) {
    // The server accepts relative packets but XI2 failed. Allow seam crossing.
    capture_.end();
    if (!capture_.begin(this, false)) {
      captureNotice(tr("Input capture unavailable  ·  Linux controls active"));
      return;
    }
  }
  QCoreApplication::instance()->installNativeEventFilter(this);
  setOverGuest(true);
  if (showGrabHint_) {
    showGrabHint_ = false;
    captureNotice(tr("macOS has control  ·  Hold F6 for 10 seconds to release"));
  }
}

void PanelView::startRelative() {
  // Negotiation can arrive after the first frame and auto-grab.
  if (guestCursor_ || !capture_.active() || relative_->guestActive() || !link_->supportsRelative() ||
      qEnvironmentVariableIntValue("TUX_ABSOLUTE_MOUSE")) return;
  relative_->startGuest([this](double dx, double dy) {
    if (link_->useHostMotion()) {
      // Map a desktop pixel to the same distance in the guest
      // image as ordinary absolute input, including letterboxing.
      const QRectF r = pictureRect();
      if (r.isEmpty()) return;
      const double scale = image_.width() / (r.width() * devicePixelRatioF());
      dx *= scale;
      dy *= scale;
    }
    link_->sendRelative(float(dx), float(dy), pointerButtons_);
  }, [this](uint32_t code, bool down) {
    const quint32 bit = code == 1 ? kPointerLeft : code == 2 ? kPointerMiddle : kPointerRight;
    const quint32 buttons = down ? pointerButtons_ | bit : pointerButtons_ & ~bit;
    if (buttons == pointerButtons_) return;
    superCandidate_ = 0;
    endMissionControl(true);
    pointerButtons_ = buttons;
    link_->sendRelative(0, 0, buttons);
  }, link_->useHostMotion());
}

void PanelView::handleF6(QKeyEvent* event, bool down) {
  if (f6Down_ == down) return;
  if (down) {
    f6Down_ = true;
    f6Scan_ = event->nativeScanCode();
    f6Time_ = quint32(event->timestamp());
    f6Held_.start();
    if (capture_.active()) holdTimer_.start(unlockMs);
    return;
  }
  // X11 can split a repeat release/press across Qt event batches. In
  // that case isAutoRepeat() is false even though F6 is still depressed.
  if (canCapture() && capture_.keyStillDown(f6Scan_)) return;
  f6Down_ = false;
  holdTimer_.stop();
  if (!f6Held_.isValid() || !canCapture()) return;
  if (!capture_.active()) {
    f6Held_.invalidate();
    link_->setCaptureWanted(true);
    showGrabHint_ = true;
    requestCapture();
    return;
  }
  // Use X event timestamps (unsigned subtraction handles wrap) if a
  // busy UI dispatches both key events before the timer can run.
  const auto elapsed = quint32(event->timestamp()) - f6Time_;
  if (f6Time_ && event->timestamp() ? elapsed >= unlockMs : f6Held_.elapsed() >= unlockMs) {
    finishHold();
    return;
  }
  f6Held_.invalidate();
  // Defer the HID pair until release so a host escape never reaches macOS.
  link_->sendKey(7, 0x3f, true);
  link_->sendKey(7, 0x3f, false);
}

void PanelView::finishHold() {
  link_->setCaptureWanted(false);
  const bool stillDown = f6Down_;
  releaseInput();
  // Keep swallowing repeats until the real release. The invalidated
  // hold clock distinguishes that final key-up from a fresh re-grab.
  f6Down_ = stillDown;
  captureNotice(tr("Linux controls restored  ·  Tap F6 to return"));
}

void PanelView::releaseInput() {
  captureTimer_.stop();
  holdTimer_.stop();
  f6Held_.invalidate();
  endMissionControl(false);
  const bool captured = capture_.active();
  if (captured && QCoreApplication::instance()) QCoreApplication::instance()->removeNativeEventFilter(this);
  const bool relative = captured && relative_->guestActive();
  if (captured) relative_->cancel();
  capture_.end();
  if (captured) refreshHostCursor();
  f5Down_ = f6Down_ = false;
  superCandidate_ = 0;
  if (notice_) notice_->hide();
  for (const quint32 usage : std::as_const(keysDown_)) link_->sendKey(7, usage, false);
  keysDown_.clear();
  for (const quint32 usage : std::as_const(consumerKeysDown_)) link_->sendKey(0x0c, usage, false);
  consumerKeysDown_.clear();
  screenshotKeys_ = 0;
  if (pointerButtons_) {
    if (relative || (peer_ && link_->supportsRelative())) link_->sendRelative(0, 0, 0);
    else link_->sendPointer(pointerX_, pointerY_, 0);
  }
  if (captured || !desktopActive() || !on_) link_->forgetDesktopPointer();
  pointerButtons_ = 0;
  inside_ = false;
}

void PanelView::focusOutEvent(QFocusEvent* e) {
  releaseInput();
  QWidget::focusOutEvent(e);
}

// Qt uses Tab and Shift-Tab to move the focus to the next widget, and a widget that agrees
// never gets the key. The guest needs it: the shell completes a name with Tab. So the
// picture keeps the focus, and Qt then gives the key to keyPressEvent.
bool PanelView::focusNextPrevChild(bool) { return false; }

void PanelView::keyPressEvent(QKeyEvent* e) { key(e, true); }
void PanelView::keyReleaseEvent(QKeyEvent* e) { key(e, false); }

// Files that the user drags from the desktop of the host onto the picture. The window
// copies them into the system (MainWindow::dropFiles).
namespace {
QStringList localFiles(const QMimeData* data) {
  QStringList paths;
  if (!data->hasUrls()) return paths;
  for (const QUrl& url : data->urls())
    if (url.isLocalFile()) paths << url.toLocalFile();
  return paths;
}
}  // namespace

void PanelView::dragEnterEvent(QDragEnterEvent* e) {
  if (!localFiles(e->mimeData()).isEmpty()) {
    e->setDropAction(Qt::CopyAction);
    e->accept();
  }
}

void PanelView::dragMoveEvent(QDragMoveEvent* e) {
  if (!localFiles(e->mimeData()).isEmpty()) {
    e->setDropAction(Qt::CopyAction);
    e->accept();
  }
}

void PanelView::dropEvent(QDropEvent* e) {
  const QStringList paths = localFiles(e->mimeData());
  if (paths.isEmpty()) return;
  e->setDropAction(Qt::CopyAction);
  e->accept();
  emit filesDropped(paths);
}
