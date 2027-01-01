// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QRegion>

namespace panel {
// A host-only experiment. Never change the virtual refresh rate or
// disable the kernel's transport, scan-out and damage pacing.
inline int swapInterval(bool unpaced) {
  return unpaced || qEnvironmentVariableIntValue("TUX_PANEL_HOST_IMMEDIATE") == 1 ? 0 : 1;
}

// Only the texture last drawn has the correct undamaged pixels. A spare
// texture can be reused without copying old pixels only on full replacement.
// Keep at most one extra QHD+ (2560x1600) allocation per head.
inline bool canRotate(bool enabled, QSize current, QSize incoming, const QRegion& dirty) {
  return enabled && current == incoming && !incoming.isEmpty() &&
         qint64(incoming.width()) * incoming.height() <= 2560 * 1600 &&
         dirty.rectCount() == 1 && dirty.boundingRect() == QRect(QPoint(), incoming);
}
} // namespace panel
