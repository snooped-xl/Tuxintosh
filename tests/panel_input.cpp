// SPDX-License-Identifier: GPL-3.0-or-later
// Run with sh tests/panel_input.sh. The offscreen platform owns the simulated cursor.
#include "CursorWire.h"
#include "PanelLink.h"
#include "PanelView.h"

#include <QApplication>
#include <QCursor>
#include <QKeyEvent>
#include <QLabel>
#include <QWheelEvent>
#include <QtTest/QTest>

// Capture the outbound HID events without opening any connection.
struct Key {
  quint32 page, usage;
  bool down;
};
static QList<Key> forwarded;
static QList<QPointF> wheelTurns;
struct DesktopPoint {
  bool right;
  QSize panel;
  QPointF position;
  quint32 buttons;
};
static QList<DesktopPoint> desktopPoints;
PanelLink::PanelLink(QObject* parent) : QObject(parent) {}
PanelLink::~PanelLink() = default;
void PanelLink::sendKey(quint32 page, quint32 usage, bool down) { forwarded.append({page, usage, down}); }
void PanelLink::sendPointer(float, float, quint32) {}
void PanelLink::sendDesktopPointer(bool right, QSize panel, float x, float y, quint32 buttons) {
  desktopPoints.append({right, panel, {x, y}, buttons});
}
void PanelLink::sendRelative(float, float, quint32) { QFAIL("Offscreen test has no relative input connection"); }
void PanelLink::sendWheel(float vertical, float horizontal) {
  wheelTurns.append(QPointF(horizontal, vertical));
}

namespace {
QImage picture() {
  QImage image(400, 200, QImage::Format_RGB32);
  image.fill(QColor(48, 96, 160));
  return image;
}

// Use a child of an ordinary top-level window, as in the main application.
struct Fixture {
  PanelLink link;
  QWidget host;
  PanelView view{&link, false, &host};

  Fixture() {
    forwarded.clear();
    wheelTurns.clear();
    host.resize(480, 360);
    host.move(20, 20);
    view.setGeometry(host.rect());
    view.setTargetHz(72);
    host.show();
    QApplication::setActiveWindow(&host);
    view.setFocus();
    QApplication::processEvents();
  }

  void key(QEvent::Type type, int code = Qt::Key_F5, bool repeat = false) {
    QKeyEvent event(type, code, Qt::NoModifier, QString(), repeat);
    QApplication::sendEvent(&view, &event);
  }

  void moveTo(QPoint local) {
    const QPoint global = view.mapToGlobal(local);
    QCursor::setPos(global);
    QMouseEvent event(QEvent::MouseMove, local, global, Qt::NoButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(&view, &event);
    QApplication::processEvents();
  }
};
}  // namespace

class PanelInputTest : public QObject {
  Q_OBJECT
 private slots:
  void cursorPaddingPreservesPixelsAndClickPoint() {
    TXCursor packet{};
    uint32_t pixels[28 * 40]{};
    pixels[2 * 28 + 2] = 0x01000000; // Faint shadow
    pixels[5 * 28 + 5] = 0xff123456;
    pixels[23 * 28 + 16] = 0xff000000;
    QVERIFY(txPackCursor(&packet, pixels, 28, 40, 5, 5));
    QCOMPARE(packet.width, 15);
    QCOMPARE(packet.height, 22);
    QCOMPARE(packet.hotX, 3);
    QCOMPARE(packet.hotY, 3);
    QCOMPARE(packet.pixels[0], 0x01000000u);
    QCOMPARE(packet.pixels[3 * TXCursorSide + 3], 0xff123456u);
    QCOMPARE(packet.pixels[21 * TXCursorSide + 14], 0xff000000u);
    // The click point can be outside the artwork. Never crop it away.
    QVERIFY(txPackCursor(&packet, pixels, 28, 40, 0, 0));
    QCOMPARE(packet.hotX, 0);
    QCOMPARE(packet.height, 24);
    pixels[39 * 28] = 0xff000000;
    QVERIFY(!txPackCursor(&packet, pixels, 28, 40, 5, 5));
  }

  void dragBetweenDisplays() {
    Fixture f;
    QWidget second;
    PanelView right(&f.link, false, &second, &f.view);
    second.resize(f.host.size());
    second.move(f.host.x() + f.host.width(), f.host.y());
    right.setGeometry(second.rect());
    second.show();
    QApplication::setActiveWindow(&f.host);
    f.view.setFrame(picture());
    right.setFrame(picture());
    QApplication::processEvents();

    // During a drag Qt sends the entire sequence to the window of the press.
    auto send = [&](QEvent::Type type, PanelView& target, Qt::MouseButtons buttons) {
      const QPoint global = target.mapToGlobal(QPoint(240, 180));
      QMouseEvent event(type, f.view.mapFromGlobal(global), global,
                        type == QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton,
                        buttons, Qt::NoModifier);
      QApplication::sendEvent(&f.view, &event);
    };
    desktopPoints.clear();
    send(QEvent::MouseButtonPress, f.view, Qt::LeftButton);
    send(QEvent::MouseMove, right, Qt::LeftButton);
    send(QEvent::MouseButtonRelease, right, Qt::NoButton);
    QCOMPARE(desktopPoints.size(), 3);
    for (int i = 0; i < 3; ++i) {
      const auto& point = desktopPoints.at(i);
      QCOMPARE(point.right, i != 0);
      QCOMPARE(point.panel, QSize(400, 200));
      QCOMPARE(point.position, QPointF(0.5, 0.5));
      QCOMPARE(point.buttons, i == 2 ? 0u : 1u);
    }
    QTest::keyClick(&f.view, Qt::Key_F5);
    auto* firstLabel = f.view.findChild<QLabel*>();
    auto* secondLabel = right.findChild<QLabel*>();
    QVERIFY(firstLabel && secondLabel && firstLabel->isVisible() && secondLabel->isVisible());
    QTest::keyClick(&right, Qt::Key_F5);
    QVERIFY(firstLabel->isHidden() && secondLabel->isHidden());
    QVERIFY(forwarded.isEmpty());
  }

  void wheelWithoutPointerMotion() {
    Fixture f;
    f.view.setFrame(picture());
    const int saved = QApplication::wheelScrollLines();
    QApplication::setWheelScrollLines(3);
    auto scroll = [&](QPoint local, QPoint pixels, QPoint angles, Qt::KeyboardModifiers mods = {}) {
      QWheelEvent event(local, f.view.mapToGlobal(local), pixels, angles, Qt::NoButton,
                        mods, Qt::NoScrollPhase, false);
      QApplication::sendEvent(&f.view, &event);
    };
    const QPoint center(240, 180);
    scroll(center, {}, {0, 120});
    scroll(center, {40, 40}, {-240, 30});  // Prefer angle data when both are available.
    scroll(center, {20, -40}, {});
    scroll(center, {}, {0, 120}, Qt::ControlModifier);
    QApplication::setWheelScrollLines(2);
    scroll(center, {}, {0, -120});
    QApplication::setWheelScrollLines(saved);
    scroll(center, {}, {});
    scroll({240, 15}, {}, {120, 0});  // Outside the picture.
    f.view.setPower(false);
    scroll(center, {}, {0, 120});
    QCOMPARE(wheelTurns, QList<QPointF>({{0, -3}, {6, -.75}, {-.5, 1}, {0, -1}, {0, 2}}));
  }

  void activationAndCursor() {
    Fixture f;
    QVERIFY(f.view.isActiveWindow());
    f.moveTo({240, 180});
    QVERIFY(f.view.cursor().shape() != Qt::BlankCursor);
    f.view.setFrame(picture());
    QCOMPARE(f.view.cursor().shape(), Qt::BlankCursor);
    f.moveTo({240, 15});  // letterbox
    QVERIFY(f.view.cursor().shape() != Qt::BlankCursor);
    f.moveTo({240, 180});
    QCOMPARE(f.view.cursor().shape(), Qt::BlankCursor);
    f.moveTo({-10, 180});
    QVERIFY(f.view.cursor().shape() != Qt::BlankCursor);
    f.moveTo({240, 180});
    QCOMPARE(f.view.cursor().shape(), Qt::BlankCursor);
    QEvent leave(QEvent::Leave);
    QApplication::sendEvent(&f.view, &leave);
    QVERIFY(f.view.cursor().shape() != Qt::BlankCursor);
    f.moveTo({240, 180});
    QCOMPARE(f.view.cursor().shape(), Qt::BlankCursor);
    QApplication::setActiveWindow(nullptr);
    QVERIFY(!f.view.isActiveWindow());
    QVERIFY(f.view.cursor().shape() != Qt::BlankCursor);
    f.moveTo({241, 180});
    QVERIFY(f.view.cursor().shape() != Qt::BlankCursor);
    QApplication::setActiveWindow(&f.host);
    QCOMPARE(f.view.cursor().shape(), Qt::BlankCursor);
    f.view.setPower(false);
    QVERIFY(f.view.cursor().shape() != Qt::BlankCursor);
    f.view.setPower(true);
    QCOMPARE(f.view.cursor().shape(), Qt::BlankCursor);
    f.view.clear();
    QVERIFY(f.view.cursor().shape() != Qt::BlankCursor);
    QVERIFY(!QApplication::overrideCursor());
  }

  void toggleAndRepeat() {
    Fixture f;
    f.view.setFrame(picture());
    const auto original = f.view.grab().toImage();
    QVERIFY(!f.view.findChild<QLabel*>());
    QKeyEvent shortcut(QEvent::ShortcutOverride, Qt::Key_F5, Qt::NoModifier);
    shortcut.ignore();
    QApplication::sendEvent(&f.view, &shortcut);
    QVERIFY(shortcut.isAccepted());
    f.key(QEvent::KeyPress);
    QLabel* label = f.view.findChild<QLabel*>();
    QVERIFY(label && label->isVisible());
    QVERIFY(f.view.grab().toImage() != original);
    for (int i = 0; i < 5; ++i) {
      f.key(QEvent::KeyRelease, Qt::Key_F5, true);
      f.key(QEvent::KeyPress, Qt::Key_F5, true);
      QVERIFY(label->isVisible());
    }
    f.key(QEvent::KeyPress);  // duplicate down without a physical release
    QVERIFY(label->isVisible());
    f.key(QEvent::KeyRelease);
    QVERIFY(label->isVisible());
    QTest::keyClick(&f.view, Qt::Key_F5);
    QVERIFY(label->isHidden());
    QCOMPARE(f.view.grab().toImage(), original);
    f.view.setPower(false);
    f.view.setPower(true);
    f.view.setFrame(picture());
    f.view.resize(460, 320);
    QTest::qWait(1100);  // a stale sampling timer must not redisplay the overlay
    QVERIFY(label->isHidden());
    QTest::keyClick(&f.view, Qt::Key_F5);
    QVERIFY(label->isVisible());
    QCOMPARE(f.view.findChildren<QLabel*>().size(), 1);
    QTRY_VERIFY_WITH_TIMEOUT(label->text().contains(QStringLiteral("72 Hz")), 2000);
    QVERIFY(forwarded.isEmpty());
  }

  void focusLossReleasesGuestKeys() {
    Fixture f;
    f.view.setFrame(picture());
    QVERIFY(f.view.hasFocus());
    f.key(QEvent::KeyPress, Qt::Key_A);
    f.key(QEvent::KeyPress, Qt::Key_A, true);
    f.key(QEvent::KeyPress);
    auto* label = f.view.findChild<QLabel*>();
    QVERIFY(label && label->isVisible());
    QCOMPARE(forwarded.size(), 1);
    QApplication::setActiveWindow(nullptr);
    QVERIFY(!f.view.hasFocus());
    QCOMPARE(forwarded.size(), 2);
    for (const Key& k : std::as_const(forwarded)) {
      QCOMPARE(k.page, 7u);
      QCOMPARE(k.usage, 4u);
    }
    QVERIFY(forwarded.first().down && !forwarded.last().down);
    QApplication::setActiveWindow(&f.host);
    f.view.setFocus();
    // F5 was released while unfocused. The next physical press must work.
    QTest::keyClick(&f.view, Qt::Key_F5);
    QVERIFY(label->isHidden());
    QCOMPARE(forwarded.size(), 2);
  }

  void startupFlag() {
    Fixture f;
    f.view.enablePerformanceOverlay();
    f.view.enablePerformanceOverlay();
    auto* label = f.view.findChild<QLabel*>();
    QVERIFY(label && label->isHidden());
    f.view.setFrame(picture());
    QVERIFY(label->isVisible());
    QTest::keyClick(&f.view, Qt::Key_F5);
    QVERIFY(label->isHidden());
    QTest::keyClick(&f.view, Qt::Key_F5);
    QVERIFY(label->isVisible());
    QCOMPARE(f.view.findChildren<QLabel*>().size(), 1);
    QVERIFY(forwarded.isEmpty());
  }
};

int main(int argc, char** argv) {
  qputenv("QT_QPA_PLATFORM", "offscreen");
  qputenv("TUXINTOSH_SOFTWARE", "1");
  QApplication app(argc, argv);
  if (QGuiApplication::platformName() != QStringLiteral("offscreen")) return 2;
  PanelInputTest test;
  return QTest::qExec(&test, argc, argv);
}

#include "panel_input.moc"
