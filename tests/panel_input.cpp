// SPDX-License-Identifier: GPL-3.0-or-later
// Run with sh tests/panel_input.sh. The offscreen platform owns the simulated cursor.
#include "PanelLink.h"
#include "PanelView.h"

#include <QApplication>
#include <QCursor>
#include <QKeyEvent>
#include <QLabel>
#include <QtTest/QTest>

// Capture the outbound HID events without opening any connection.
struct Key {
  quint32 page, usage;
  bool down;
};
static QList<Key> forwarded;
PanelLink::PanelLink(QObject* parent) : QObject(parent) {}
void PanelLink::sendKey(quint32 page, quint32 usage, bool down) { forwarded.append({page, usage, down}); }
void PanelLink::sendPointer(float, float, quint32) {}
void PanelLink::sendWheel(float) {}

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
  qputenv("APFELKERN_SOFTWARE", "1");
  QApplication app(argc, argv);
  if (QGuiApplication::platformName() != QStringLiteral("offscreen")) return 2;
  PanelInputTest test;
  return QTest::qExec(&test, argc, argv);
}

#include "panel_input.moc"
