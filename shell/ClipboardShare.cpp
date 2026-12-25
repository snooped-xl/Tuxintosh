// SPDX-License-Identifier: GPL-3.0-or-later

#include "ClipboardShare.h"

#include <QClipboard>
#include <QDir>
#include <QFile>
#include <QGuiApplication>

namespace {
constexpr qsizetype kMost = 1 << 20;  // as in guest/session/clipboard.c
}

ClipboardShare::ClipboardShare(QObject* parent) : QObject(parent) {
  connect(QGuiApplication::clipboard(), &QClipboard::dataChanged, this, &ClipboardShare::fromHost);
  connect(&watcher_, &QFileSystemWatcher::directoryChanged, this, &ClipboardShare::fromGuest);
}

QString ClipboardShare::folderIn(const QString& root) {
  // The user that fwprep makes (tools/fwprep/intel_session.go, intelSessionUser).
  return root + QStringLiteral("/Users/darwin/Library/Caches/Apfelkern");
}

void ClipboardShare::start(const QString& folder) {
  stop();
  if (!QDir().mkpath(folder)) return;
  folder_ = folder;
  // A text of an earlier run is not the clipboard of this one.
  QFile::remove(folder_ + QStringLiteral("/to-guest"));
  QFile::remove(folder_ + QStringLiteral("/to-host"));
  last_.clear();
  watcher_.addPath(folder_);
  // The guest gets what the host has now, when its side starts.
  fromHost();
}

void ClipboardShare::stop() {
  if (folder_.isEmpty()) return;
  watcher_.removePath(folder_);
  QFile::remove(folder_ + QStringLiteral("/to-guest"));
  QFile::remove(folder_ + QStringLiteral("/to-host"));
  folder_.clear();
}

void ClipboardShare::fromHost() {
  if (folder_.isEmpty()) return;
  const QString text = QGuiApplication::clipboard()->text();
  if (text.isEmpty() || text == last_) return;
  const QByteArray bytes = text.toUtf8();
  if (bytes.size() > kMost) return;
  const QString part = folder_ + QStringLiteral("/to-guest.part");
  QFile file(part);
  if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) return;
  file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
  const bool complete = file.write(bytes) == bytes.size();
  file.close();
  const QString name = folder_ + QStringLiteral("/to-guest");
  QFile::remove(name);
  if (!complete || !QFile::rename(part, name)) {
    QFile::remove(part);
    return;
  }
  last_ = text;
  emit shared(true, bytes.size());
}

void ClipboardShare::fromGuest() {
  if (folder_.isEmpty()) return;
  const QString name = folder_ + QStringLiteral("/to-host");
  QFile file(name);
  if (!file.open(QIODevice::ReadOnly)) return;
  const QByteArray bytes = file.read(kMost + 1);
  file.close();
  QFile::remove(name);
  if (bytes.isEmpty() || bytes.size() > kMost) return;
  const QString text = QString::fromUtf8(bytes);
  if (text == last_) return;
  last_ = text;
  QGuiApplication::clipboard()->setText(text);
  emit shared(false, bytes.size());
}
