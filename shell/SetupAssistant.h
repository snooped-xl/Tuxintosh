// SPDX-License-Identifier: GPL-3.0-or-later
// The setup assistant: it makes the system that the window runs. It downloads the installer
// package of macOS for Intel Macs from Apple (or takes one that the user has), and runs
// fwprep on it, which makes the root folder. The user needs no terminal.
//
//   FOLDER/InstallAssistant.pkg        the package (InstallAssistant.pkg.part while it downloads)
//   FOLDER/root                        the root (root.part while fwprep makes it)
#pragma once

#include <QElapsedTimer>
#include <QFile>
#include <QProcess>
#include <QString>
#include <QWizard>
#include <QStringList>

class QCheckBox;
class QLabel;
class QLineEdit;
class QNetworkAccessManager;
class QNetworkReply;
class QPlainTextEdit;
class QProgressBar;
class QPushButton;
class QRadioButton;

// What the assistant works with. The test options of the window change the package address.
struct SetupSource {
  QString url;         // the address of the package
  qint64 size = 0;     // its size in bytes; 0: not known before the download
  QString project;     // source checkout containing the built drivers
  QString fwprep;      // the firmware tool
  QString session;     // the session program (tuxintosh-session)
  QString folder;      // the default folder for the package and the root

  // The package that fwprep is tested with: macOS 26.7.3 (25G342), from the software update
  // catalog of Apple.
  static QString defaultUrl();
  static qint64 defaultSize();
};

class SetupAssistant : public QWizard {
  Q_OBJECT
 public:
  explicit SetupAssistant(const SetupSource& source, QWidget* parent = nullptr);
  ~SetupAssistant() override;
  // The root that the assistant made. Empty if it did not finish.
  QString root() const { return root_; }
  bool startNow() const;
  void reject() override;
  void runTest(const QString& folder, const QString& package);

 private:
  enum { kIntro, kSource, kWork, kDone };
  class SourcePage;
  class WorkPage;
  friend class SourcePage;
  friend class WorkPage;

  void begin();            // the work page opens
  void download();         // the first or the next try
  void received();
  void downloadEnded();
  void prepare();          // run fwprep on the package
  void nextTool();
  void discardStage();
  void toolOutput();
  void toolEnded(int status, QProcess::ExitStatus how);
  void fail(const QString& text);
  void stopWork();
  void say(const QString& step, const QString& detail);
  QString package() const;     // the package that fwprep reads
  QString folder() const;

  SetupSource source_;
  QString root_;
  bool working_ = false;
  bool done_ = false;

  // The source page.
  QRadioButton* fromApple_ = nullptr;
  QRadioButton* fromFile_ = nullptr;
  QLineEdit* file_ = nullptr;
  QPushButton* fileBrowse_ = nullptr;
  QLineEdit* folder_ = nullptr;
  QLabel* sourceState_ = nullptr;
  // The work page.
  QLabel* step_ = nullptr;
  QLabel* detail_ = nullptr;
  QProgressBar* bar_ = nullptr;
  QPlainTextEdit* output_ = nullptr;
  QPushButton* again_ = nullptr;
  // The last page.
  QCheckBox* drivers_ = nullptr;
  QCheckBox* integration_ = nullptr;
  QCheckBox* startNow_ = nullptr;

  QNetworkAccessManager* net_ = nullptr;
  QNetworkReply* reply_ = nullptr;
  QFile part_;
  qint64 total_ = 0;       // the size of the package, as the server states it
  int tries_ = 0;          // downloads that ended early, with no byte between them
  QElapsedTimer speedClock_;
  qint64 speedBytes_ = 0;  // the bytes at the start of the speed interval
  double speed_ = 0;       // bytes each second
  struct Task { QString title, program; QStringList args; };
  QList<Task> tasks_;
  QString stage_;
  QProcess* tool_ = nullptr;
  QString toolStep_;
  QByteArray toolLine_;
  QString toolErrors_;
};
