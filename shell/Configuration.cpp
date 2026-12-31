// SPDX-License-Identifier: GPL-3.0-or-later

#include "Configuration.h"
#include "panel_link.h"

#include <QCoreApplication>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSettings>

const LogCategory kLogCategories[] = {
    {"missing", QT_TRANSLATE_NOOP("Configuration", "Calls and services that the kernel does not have")},
    {"trap", QT_TRANSLATE_NOOP("Configuration", "Each system call, and what the programs write to their error output")},
    {"load", QT_TRANSLATE_NOOP("Configuration", "Each program and library that the kernel loads")},
    {"vm", QT_TRANSLATE_NOOP("Configuration", "Memory operations")},
    {"path", QT_TRANSLATE_NOOP("Configuration", "Each file path that a program uses")},
    {"frames", QT_TRANSLATE_NOOP("Configuration", "Once each second, the pictures that the screen showed")},
};
const int kLogCategoryCount = static_cast<int>(sizeof kLogCategories / sizeof kLogCategories[0]);

bool validPanel(const QString& panel) {
  static const QRegularExpression form(QStringLiteral("^(\\d{3,4})x(\\d{3,4})$"));
  const QRegularExpressionMatch m = form.match(panel);
  if (!m.hasMatch()) return false;
  const int w = m.captured(1).toInt(), h = m.captured(2).toInt();
  return w >= 320 && w <= 8192 && h >= 320 && h <= 8192;
}

Configuration Configuration::load() {
  QSettings s;
  // Import the previous per-user settings once. Leave the original untouched
  // for rollback, and never merge old values into a new configuration.
  if (!QFileInfo::exists(s.fileName())) {
    QSettings previous(QStringLiteral("Apfelkern"), QStringLiteral("Apfelkern"));
    previous.setFallbacksEnabled(false);
    const QStringList keys = previous.allKeys();
    if (previous.status() == QSettings::NoError && !keys.isEmpty()) {
      for (const auto& key : keys) s.setValue(key, previous.value(key));
      s.sync();
      if (s.status() != QSettings::NoError)
        qWarning("Tuxintosh: could not save imported preferences, using them for this run.");
    }
  }
  Configuration c;
  c.root = s.value(QStringLiteral("root")).toString();
  c.panel = s.value(QStringLiteral("panel")).toString();
  if (!validPanel(c.panel)) c.panel.clear();
  c.refresh = s.value(QStringLiteral("refresh"), 0).toInt();
  if (c.refresh < kPanelMinHz || c.refresh > kPanelMaxHz) c.refresh = 0;
  const QStringList log = s.value(QStringLiteral("log")).toStringList();
  for (int i = 0; i < kLogCategoryCount; ++i)
    if (log.contains(QLatin1String(kLogCategories[i].name))) c.log << QLatin1String(kLogCategories[i].name);
  c.only = s.value(QStringLiteral("only")).toString();
  c.clipboard = s.value(QStringLiteral("clipboard"), true).toBool();
  c.share = s.value(QStringLiteral("share")).toString();
  return c;
}

void Configuration::save() const {
  QSettings s;
  s.setValue(QStringLiteral("root"), root);
  s.setValue(QStringLiteral("panel"), panel);
  s.setValue(QStringLiteral("refresh"), refresh);
  s.setValue(QStringLiteral("log"), log);
  s.setValue(QStringLiteral("only"), only);
  s.setValue(QStringLiteral("clipboard"), clipboard);
  s.setValue(QStringLiteral("share"), share);
}
