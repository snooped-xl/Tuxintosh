// SPDX-License-Identifier: GPL-3.0-or-later

// The window: starts ikernel as a child process, shows its screen and its log.
#pragma once
#include <QFile>
#include <QHash>
#include <QMainWindow>
#include <memory>

#include "SetupAssistant.h"
#include <QProcess>
#include <QStringList>
#include <QTimer>

class ClipboardShare;
class PanelLink;
class PanelView;
class QAction;
class QLabel;
class QProgressBar;
class QListWidget;
class QPlainTextEdit;
class QSocketNotifier;

struct Options {
  QString kernel;                              // path of the ikernel binary
  QString root;                                // --root: the prepared firmware
  QString scratch;                             // --scratch: the files of one boot
  QString program = QStringLiteral("/sbin/launchd");
  QString panel = QStringLiteral("1280x800");  // --panel
  int refresh = 0;                             // --refresh, in Hz; 0: the default of ikernel
  QStringList log;                             // --log categories
  QString only;                                // --only: the programs that the trace covers
  bool clipboard = true;                       // share the text of the clipboard with the guest
  QString share;                               // --share: a folder of the host on the Desktop of the guest
  // What the program uses where the configuration of the user has no value, and whether the
  // command line set a value for this run (the configuration then does not change it).
  QString defaultRoot;
  QString defaultPanel = QStringLiteral("1280x800");
  bool rootFixed = false;
  bool panelFixed = false;
  bool refreshFixed = false;
  bool fullscreen = false;
  bool dual = false;
  bool shutdownOnClose = false;
  bool performanceOverlay = false;
  bool unpaced = false;
  quint16 port = 27042;                        // --panel-port
  QStringList extra;                           // more ikernel options, before the program
  QString grab;                                // test: save the first frame here and quit
  int grabDelay = 200;                         // test: the time in ms between the first frame and the picture
  SetupSource setup;                           // what the setup assistant works with
  QString fwprep;                              // the firmware tool, which installs a dropped disk image
};

class MainWindow : public QMainWindow {
  Q_OBJECT
 public:
  explicit MainWindow(const Options& options);
  ~MainWindow() override;
  QMainWindow* rightWindow() const { return rightWindow_.get(); }
  void startKernel();
  void stopKernel();
  void configure();
  // Opens the setup assistant. With a test folder it runs with no user (and with this package, if given).
  bool setup(const QString& testFolder = QString(), const QString& testPackage = QString());
  // Copies files of the host into the Desktop folder of the guest user.
  void dropFiles(const QStringList& paths);
  void copyToDesktop(const QStringList& paths);
  void installImage(const QString& image);  // the applications of a disk image into the system
  void testFocusLoss();  // a test: Tab and Shift-Tab, then Option and A go down and the picture loses the focus

 protected:
  void closeEvent(QCloseEvent* event) override;
  bool eventFilter(QObject* object, QEvent* event) override;

 private:
  void kernelFailure(const QString& reason, int exitCode);
  void checkShutdown();
  bool closing_ = false;
  void apply(const struct Configuration& configuration);
  void log(const QString& line);
  QList<qint64> guests() const;
  void killGuests();
  void updateProcesses();
  void updateState();
  void startHotkeys();
  void hotkeyReady();

  Options options_;
  QProcess process_;
  int requestedSignal_ = 0;
  QFile kernelLog_;  // the log of the kernel as a file in the scratch folder (boot.log)
  ClipboardShare* clipboard_;
  PanelLink* link_;
  PanelView* view_;
  // Independent top-level (no transient parent), owned by this boot.
  std::unique_ptr<QMainWindow> rightWindow_;
  PanelView* rightView_ = nullptr;
  QPlainTextEdit* log_;
  QLabel* state_;
  QLabel* installText_;        // the status bar while an application is installed
  QProgressBar* installBar_;
  int installs_ = 0;           // the installs that run
  QListWidget* processes_;
  QTimer* poll_;
  QAction* start_;
  QAction* stop_;
  quint32 frames_ = 0;
  quint32 panelHz_ = 0;  // Display timing reported by the connected kernel.
  int guestCount_ = 0;
  int hotkeyFd_ = -1;
  QString hotkeyPath_;
  QSocketNotifier* hotkeyNotifier_ = nullptr;
  QHash<quint32, QTimer*> hotkeyTimers_;
};
