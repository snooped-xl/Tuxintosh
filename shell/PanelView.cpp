// SPDX-License-Identifier: GPL-3.0-or-later

#include "PanelView.h"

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
#include <QUrl>
#include <QWheelEvent>

#include "PanelLink.h"
#include "GpuPanel.h"
#include <QResizeEvent>
#include <cstring>
#include "panel_link.h"

namespace {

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
    0x49, 0x4c, 0, 0x7f, 0x81, 0x80, 0, 0x67, 0, 0x48,
    0, 0x85, 0, 0, 0, 0xe3, 0xe7, 0x65
  };
  if (e->nativeScanCode() >= 8 && QGuiApplication::platformName() == QStringLiteral("xcb")) {
    const quint32 code = e->nativeScanCode() - 8;
    if (code < sizeof hid && hid[code]) return hid[code];
    if (code >= 183 && code <= 194) return 0x68 + code - 183;
  }
  return hidUsage(e->key());
}

}  // namespace

PanelView::PanelView(PanelLink* link, bool unpaced, QWidget* parent)
    : QWidget(parent), unpaced_(unpaced), link_(link) {
  setAcceptDrops(true);
  spotlightTimer_.setSingleShot(true);
  spotlightTimer_.setTimerType(Qt::PreciseTimer);
  connect(&spotlightTimer_, &QTimer::timeout, this, &PanelView::advanceSpotlight);
  noticeTimer_.setSingleShot(true);
  connect(&noticeTimer_, &QTimer::timeout, this, [this] {
    if (notice_) notice_->hide();
  });
  connect(link_, &PanelLink::connectedChanged, this, [this](bool on) {
    if (!on) releaseInput();
  });
  setFocusPolicy(Qt::StrongFocus);
  setMouseTracking(true);
  setMinimumSize(320, 200);
  sampleTimer_.setTimerType(Qt::PreciseTimer);
  connect(&sampleTimer_, &QTimer::timeout, this, &PanelView::samplePerformance);
  gpu_ = GpuPanel::create(this);
  // The raster fallback also understands native damage. Keep the legacy
  // path as the default for software unless throughput testing was requested.
  if (gpu_ || unpaced_) link_->enableNativeFrames(gpu_ != nullptr);
  if (!gpu_) return;
  connect(gpu_, &QOpenGLWidget::frameSwapped, this, &PanelView::framePresented);
  connect(gpu_, &GpuPanel::renderer, this, &PanelView::rendererChanged);
  connect(gpu_, &GpuPanel::failed, this, [this] {
    if (!gpu_) return;
    gpu_->hide();
    gpu_->deleteLater();
    gpu_ = nullptr;
    // An existing native link may still send BGRX. QPainter requires opaque alpha.
    if (image_.format() == QImage::Format_RGB32) {
      for (int y = 0; y < image_.height(); ++y) {
        QRgb* p = reinterpret_cast<QRgb*>(image_.scanLine(y));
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
  if (!sampleTimer_.isActive() || painted_ == delivered_) return;
  painted_ = delivered_;
  ++drawn_;
}

void PanelView::framePresented() {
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
  qInfo().noquote() << QStringLiteral("Apfelkern performance t_ms=%1 elapsed_ms=%2 rendered=%3 delivered=%4 "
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

void PanelView::setFrame(const QImage& image) {
  // A failed GL context can leave a native connection delivering BGRX.
  // The raster path needs opaque alpha even when the packet is a full picture.
  if (!gpu_ && image.format() == QImage::Format_RGB32) {
    setPatch(image.size(), image.rect(),
             QByteArrayView(reinterpret_cast<const char*>(image.constBits()), image.sizeInBytes()));
    return;
  }
  const bool resized = image.size() != image_.size();
  image_ = image;
  repaintArea(image_.rect(), resized);
}

void PanelView::setPatch(QSize canvas, QRect area, QByteArrayView bytes) {
  const bool resized = image_.size() != canvas;
  if (resized || image_.format() != QImage::Format_RGB32) {
    if (area != QRect(QPoint(), canvas)) return;
    image_ = QImage(canvas, QImage::Format_RGB32);
  }
  if (image_.isNull()) return;
  const int stride = 4 * area.width();
  auto* dst = image_.scanLine(area.y()) + 4 * area.x();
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
  on_ = on;
  if (!on) releaseInput();
  refreshHostCursor();
  positionOverlay();
  if (gpu_) gpu_->update();
  else update();
}

void PanelView::clear() {
  releaseInput();
  if (gpu_) gpu_->hide();
  image_ = QImage();
  setHostCursorHidden(false);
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

// The guest draws its own cursor. Set only this widget's cursor so host
// controls, other windows and monitors always keep their native pointer.
void PanelView::setHostCursorHidden(bool hidden) {
  if (hostCursorHidden_ == hidden) return;
  hostCursorHidden_ = hidden;
  if (hidden) setCursor(Qt::BlankCursor);
  else unsetCursor();
}

void PanelView::refreshHostCursor() {
  setHostCursorHidden(on_ && !image_.isNull() && isVisible() && isActiveWindow() &&
                      pictureRect().contains(mapFromGlobal(QCursor::pos())));
}

bool PanelView::event(QEvent* e) {
  switch (e->type()) {
    case QEvent::ShortcutOverride:
      if (capture_.active() || static_cast<QKeyEvent*>(e)->key() == Qt::Key_F5 ||
          static_cast<QKeyEvent*>(e)->key() == Qt::Key_F6) {
        e->accept();
        return true;
      }
      break;
    case QEvent::Enter:
    case QEvent::Show:
    case QEvent::WindowActivate:
      refreshHostCursor();
      break;
    case QEvent::WindowDeactivate:
    case QEvent::Hide:
      releaseInput();
      [[fallthrough]];
    case QEvent::Leave:
      setHostCursorHidden(false);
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
    spotlightCandidate_ = 0;
    endSpotlight(true);
  }
  if (relative_.locked()) {
    if (buttons != pointerButtons_) link_->sendPointer(pointerX_,pointerY_,buttons);
    pointerButtons_=buttons;
    return;
  }
  const QPointF pos = e->position();
  const bool on = r.contains(pos);
  setHostCursorHidden(on && on_ && isActiveWindow());
  if (!on && !(inside_ && buttons)) {
    inside_ = false;
    return;
  }
  inside_ = true;
  const float x = static_cast<float>(qBound(0.0, (pos.x() - r.x()) / r.width(), 1.0));
  const float y = static_cast<float>(qBound(0.0, (pos.y() - r.y()) / r.height(), 1.0));
  pointerX_ = x;
  pointerY_ = y;
  pointerButtons_ = buttons;
  link_->sendPointer(x, y, buttons);
}

void PanelView::mousePressEvent(QMouseEvent* e) {
  setFocus();
  pointer(e);
}

void PanelView::mouseMoveEvent(QMouseEvent* e) { pointer(e); }

void PanelView::mouseReleaseEvent(QMouseEvent* e) { pointer(e); }

void PanelView::wheelEvent(QWheelEvent* e) {
  spotlightCandidate_ = 0;
  endSpotlight(true);
  // One wheel notch (120 units) is 10 scroll units. Positive scrolls down, as the link says.
  link_->sendWheel(static_cast<float>(-e->angleDelta().y()) / 12.0f);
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

// Opening the Spotlight app through LaunchServices can succeed without
// displaying its search field. Send the same paced HID shortcut as a real
// keyboard. The physical Command press has already reached the guest.
void PanelView::advanceSpotlight() {
  if (!spotlightCommand_) return;
  if (!capture_.active() || !hasFocus() || !isActiveWindow() || !on_ || !link_->connected()) {
    endSpotlight(false);
    return;
  }
  if (spotlightStep_ == SpotlightStep::ReleaseCommand) {
    endSpotlight(false);
    return;
  }
  const bool press = spotlightStep_ == SpotlightStep::PressSpace;
  link_->sendKey(7, 0x2c, press);
  spotlightStep_ = press ? SpotlightStep::ReleaseSpace : SpotlightStep::ReleaseCommand;
  spotlightTimer_.start(42);
}

void PanelView::endSpotlight(bool finishTap) {
  if (!spotlightCommand_) return;
  spotlightTimer_.stop();
  // If the user starts typing immediately, drain the shortcut before that
  // input. A cancelled handoff only releases keys that were actually sent.
  if (finishTap && spotlightStep_ == SpotlightStep::PressSpace) {
    link_->sendKey(7, 0x2c, true);
    spotlightStep_ = SpotlightStep::ReleaseSpace;
  }
  if (spotlightStep_ == SpotlightStep::ReleaseSpace) link_->sendKey(7, 0x2c, false);
  link_->sendKey(7, spotlightCommand_, false);
  spotlightCommand_ = 0;
}

void PanelView::key(QKeyEvent* e, bool down) {
  const int key = e->key();
  if (!e->isAutoRepeat()) endSpotlight(key != Qt::Key_F6);
  if (key == Qt::Key_F5 || key == Qt::Key_F6) {
    // Consume the press, synthetic repeats and release entirely on the host.
    e->accept();
    if (e->isAutoRepeat()) return;
    spotlightCandidate_ = 0;
    bool& held = key == Qt::Key_F5 ? f5Down_ : f6Down_;
    const bool toggle = down && !held;
    held = down;
    if (!toggle) return;
    if (key == Qt::Key_F5) {
      setPerformanceOverlay(!sampleTimer_.isActive());
    } else if (capture_.active()) {
      releaseInput();
      f6Down_ = true;
      captureNotice(tr("Linux controls restored"));
    } else if (isActiveWindow() && hasFocus() && on_ && !image_.isNull()) {
      releaseInput();
      f6Down_ = true;
      if (capture_.begin(this)) captureNotice(tr("macOS has control  ·  F6 to release"));
      else captureNotice(tr("Input capture unavailable  ·  Linux controls active"));
    }
    return;
  }
  if (e->isAutoRepeat()) return;  // the guest makes its own repeats
  const quint32 usage = capture_.active() ? capturedUsage(e) : hidUsage(key);
  if (down && (!usage || !keysDown_.contains(usage))) spotlightCandidate_ = 0;
  if (!usage) return;
  if (down) {
    if (keysDown_.contains(usage)) return;
    if (capture_.active() && (usage == 0xe3 || usage == 0xe7) &&
        keysDown_.isEmpty() && !pointerButtons_) {
      spotlightCandidate_ = usage;
      spotlightHeld_.start();
    }
    keysDown_.insert(usage);
  } else {
    if (!keysDown_.remove(usage)) return;
    const bool spotlight = spotlightCandidate_ == usage && capture_.active();
    spotlightCandidate_ = 0;
    if (spotlight) {
      spotlightCommand_ = usage;
      spotlightStep_ = SpotlightStep::PressSpace;
      const auto delay = 80 - spotlightHeld_.elapsed();
      if (delay > 0) spotlightTimer_.start(int(delay));
      else advanceSpotlight();
      return;
    }
  }
  link_->sendKey(7, usage, down);
}

void PanelView::releaseInput() {
  endSpotlight(false);
  relative_.cancel();
  capture_.end();
  f5Down_ = f6Down_ = false;
  spotlightCandidate_ = 0;
  if (notice_) notice_->hide();
  for (const quint32 usage : std::as_const(keysDown_)) link_->sendKey(7, usage, false);
  keysDown_.clear();
  if (pointerButtons_) link_->sendPointer(pointerX_, pointerY_, 0);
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
