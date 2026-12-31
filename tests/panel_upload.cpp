// SPDX-License-Identifier: GPL-3.0-or-later
// c++ -std=c++20 tests/panel_upload.cpp $(pkg-config --cflags --libs Qt6Gui) -o build/panel-upload-test
#include "../shell/PanelUpload.h"
#include <QImage>
#include <cassert>
#include <cstdio>
#include <random>

int main() {
  qunsetenv("TUX_PANEL_HOST_IMMEDIATE");
  assert(panel::swapInterval(false) == 1 && panel::swapInterval(true) == 0);
  qputenv("TUX_PANEL_HOST_IMMEDIATE", "1");
  assert(panel::swapInterval(false) == 0 && panel::swapInterval(true) == 0);
  qputenv("TUX_PANEL_HOST_IMMEDIATE", "0");
  assert(panel::swapInterval(false) == 1);

  const QSize hd(1920, 1080), big(3840, 2160);
  const QRect full(QPoint(), hd);
  assert(panel::canRotate(true, hd, hd, full));
  assert(!panel::canRotate(false, hd, hd, full));
  assert(!panel::canRotate(true, {}, hd, full));
  assert(!panel::canRotate(true, big, hd, full));
  assert(!panel::canRotate(true, big, big, QRect(QPoint(), big)));
  assert(!panel::canRotate(true, hd, hd, {}));
  assert(!panel::canRotate(true, hd, hd, QRegion(full).subtracted(QRect(90, 40, 1, 1))));

  // Mirror the host's two slots in CPU memory. Mix distant damage, full
  // updates and resizes, including multiple partial writes after rotation.
  QImage current, spare, reference;
  std::mt19937 rng(31);
  int rotations = 0;
  for (int i = 0; i < 2048; ++i) {
    const bool reset = i % 53 == 0;
    if (reset) {
      reference = QImage(64 + i % 7, 48, QImage::Format_RGB32);
      reference.fill(0);
    }
    const QRect all = reference.rect();
    QRegion dirty;
    if (reset || i % 6 == 1) dirty = all;
    else {
      dirty += QRect(rng()%24, rng()%24, 16, 8);
      dirty += QRect(48, 36, 16, 12);
    }
    if (panel::canRotate(true, current.size(), reference.size(), dirty)) {
      ++rotations;
      current.swap(spare);
    }
    if (current.size() != reference.size()) {
      if (reset) spare = {};
      current = QImage(reference.size(), reference.format());
      current.fill(0xff0000ff);
    }
    for (auto r : dirty) {
      for (int y = r.top(); y <= r.bottom(); ++y)
        for (int x = r.left(); x <= r.right(); ++x) {
          auto pixel = 0xff000000u | (rng() & 0x00ffffffu);
          reference.setPixel(x, y, pixel);
          current.setPixel(x, y, pixel);
        }
    }
    assert(current == reference);
  }
  assert(rotations > 300);
  puts("Panel upload policy passed");
}
