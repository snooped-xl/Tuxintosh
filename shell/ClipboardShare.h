// SPDX-License-Identifier: GPL-3.0-or-later

// Shares the text of the clipboard between the host and the guest. The guest side is the
// clipboard loop of the session program (guest/session/clipboard.c), which describes the
// two files that carry the text. They are in a folder of the guest user, and the root of
// the guest is a folder of the host.
#pragma once
#include <QFileSystemWatcher>
#include <QObject>
#include <QString>

class ClipboardShare : public QObject {
  Q_OBJECT
 public:
  explicit ClipboardShare(QObject* parent = nullptr);
  // The folder of the two files in a root, for the user of the session.
  static QString folderIn(const QString& root);
  void start(const QString& folder);
  void stop();
  bool active() const { return !folder_.isEmpty(); }

 signals:
  // For the log: a text went to the guest or came from it. The text itself is not logged.
  void shared(bool toGuest, qsizetype bytes);

 private:
  void fromHost();
  void fromGuest();

  QFileSystemWatcher watcher_;
  QString folder_;
  QString last_;  // the text that both sides have: it does not travel again
};
