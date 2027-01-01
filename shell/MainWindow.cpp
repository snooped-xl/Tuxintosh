// SPDX-License-Identifier: GPL-3.0-or-later

#include "MainWindow.h"

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <memory>
#include <system_error>

#include <QApplication>
#include <QCloseEvent>
#include <QMessageBox>
#include <QPushButton>
#include <QProgressBar>
#include <QFocusEvent>
#include <QKeyEvent>
#include <QDockWidget>
#include <QFileInfo>
#include <QFontDatabase>
#include <QDir>
#include <QFile>
#include <QLabel>
#include <QListWidget>
#include <QMap>
#include <QPlainTextEdit>
#include <QStatusBar>
#include <QSocketNotifier>
#include <QTimer>
#include <QToolBar>

#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <thread>

#include "ClipboardShare.h"
#include "Configuration.h"
#include "ConfigurationDialog.h"
#include "PanelLink.h"
#include "PanelView.h"

MainWindow::MainWindow(const Options& options) : options_(options) {
  setWindowTitle(QStringLiteral("Tuxintosh"));
  link_ = new PanelLink(this);
  clipboard_ = new ClipboardShare(this);
  connect(clipboard_, &ClipboardShare::shared, this, [this](bool toGuest, qsizetype bytes) {
    log(toGuest ? tr("shell: clipboard: %1 bytes to the system").arg(bytes)
                : tr("shell: clipboard: %1 bytes from the system").arg(bytes));
  });
  view_ = new PanelView(link_, options_.unpaced, this);
  connect(view_, &PanelView::filesDropped, this, &MainWindow::dropFiles);
  setCentralWidget(view_);
  if (options_.dual) {
    link_->enableSecondDisplay();
    rightWindow_ = std::make_unique<QMainWindow>();
    rightWindow_->setWindowTitle(QStringLiteral("Tuxintosh — Display 2"));
    rightWindow_->setAttribute(Qt::WA_QuitOnClose, false);
    rightWindow_->setContextMenuPolicy(Qt::NoContextMenu);
    rightWindow_->setContentsMargins(0, 0, 0, 0);
    rightWindow_->installEventFilter(this);
    rightView_ = new PanelView(link_, options_.unpaced, rightWindow_.get(), view_);
    rightWindow_->setCentralWidget(rightView_);
    rightView_->setImmersive();
    if (options_.performanceOverlay) rightView_->enablePerformanceOverlay();
    connect(rightView_, &PanelView::filesDropped, this, &MainWindow::dropFiles);
    rightView_->setFocus();
  }

  log_ = new QPlainTextEdit(this);
  log_->setReadOnly(true);
  log_->setMaximumBlockCount(5000);
  log_->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
  auto* dock = new QDockWidget(tr("Kernel log"), this);
  dock->setObjectName(QStringLiteral("log"));
  dock->setWidget(log_);
  addDockWidget(Qt::BottomDockWidgetArea, dock);
  resizeDocks({dock}, {140}, Qt::Vertical);

  processes_ = new QListWidget(this);
  processes_->setFont(log_->font());
  auto* procDock = new QDockWidget(tr("Guest processes"), this);
  procDock->setObjectName(QStringLiteral("processes"));
  procDock->setWidget(processes_);
  addDockWidget(Qt::RightDockWidgetArea, procDock);
  resizeDocks({procDock}, {260}, Qt::Horizontal);
  poll_ = new QTimer(this);
  poll_->setInterval(1000);
  connect(poll_, &QTimer::timeout, this, &MainWindow::updateProcesses);

  QToolBar* bar = addToolBar(tr("Kernel"));
  bar->setMovable(false);
  start_ = bar->addAction(QIcon::fromTheme(QStringLiteral("media-playback-start")), tr("Start"), this,
                          &MainWindow::startKernel);
  stop_ = bar->addAction(QIcon::fromTheme(QStringLiteral("media-playback-stop")), tr("Stop"), this,
                         &MainWindow::stopKernel);
  bar->addAction(dock->toggleViewAction());
  bar->addAction(procDock->toggleViewAction());
  bar->addSeparator();
  bar->addAction(QIcon::fromTheme(QStringLiteral("configure")), tr("Configuration…"), this, &MainWindow::configure);
  bar->addAction(QIcon::fromTheme(QStringLiteral("system-software-install")), tr("Set up a system…"), this, [this] { setup(); });
  installText_ = new QLabel(this);
  installBar_ = new QProgressBar(this);
  installBar_->setMaximumWidth(220);
  installBar_->setMaximumHeight(16);
  statusBar()->addWidget(installText_);
  statusBar()->addWidget(installBar_);
  installText_->hide();
  installBar_->hide();
  state_ = new QLabel(this);
  statusBar()->addPermanentWidget(state_);
  if (options_.fullscreen) {
    dock->hide();
    procDock->hide();
    bar->hide();
    statusBar()->hide();
    setContextMenuPolicy(Qt::NoContextMenu);
    setContentsMargins(0, 0, 0, 0);
    view_->setImmersive();
  }
  if (options_.performanceOverlay) view_->enablePerformanceOverlay();

  // The kernel leads its own process group: every guest process is a child of it (fork), so
  // one signal to the group stops them all, and nothing else.
  process_.setChildProcessModifier([] { setpgid(0, 0); });
  process_.setProcessChannelMode(QProcess::MergedChannels);
  connect(&process_, &QProcess::readyReadStandardOutput, this, [this] {
    while (process_.canReadLine()) {
      const QByteArray line = process_.readLine();
      // The same lines as scripts/boot.sh writes: the tools of scripts/dev read this file.
      if (kernelLog_.isOpen()) {
        kernelLog_.write(line);
        kernelLog_.flush();
      }
      log(QString::fromLocal8Bit(line).trimmed());
    }
  });
  connect(&process_, &QProcess::started, this, [this] {
    log(tr("shell: started %1 (pid %2)").arg(options_.kernel).arg(process_.processId()));
    link_->start(options_.port);
    if (!options_.fullscreen) poll_->start();
    if (options_.clipboard && !options_.root.isEmpty()) clipboard_->start(ClipboardShare::folderIn(options_.root));
    updateState();
  });
  connect(&process_, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
    if (e == QProcess::FailedToStart) {
      kernelFailure(tr("cannot start %1: %2").arg(options_.kernel, process_.errorString()), 126);
      if (closing_) QTimer::singleShot(0, this, &QWidget::close);
    }
    updateState();
  });
  connect(&process_, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
    // launchd ends a shut down or a restart of macOS with reboot(), and the kernel gives its
    // first process the exit status 'H' or 'R' then (kernel/bsd_misc.cpp, B_reboot).
    const bool shutDown = status == QProcess::NormalExit && code == 'H';
    const bool restart = status == QProcess::NormalExit && code == 'R';
    // readyRead only handles complete lines. Preserve even a partial last diagnostic.
    const QByteArray tail = process_.readAllStandardOutput();
    if (!tail.isEmpty()) {
      if (kernelLog_.isOpen()) kernelLog_.write(tail + '\n');
      log(QString::fromLocal8Bit(tail).trimmed());
    }
    if (status == QProcess::CrashExit && requestedSignal_ && code == requestedSignal_) {
      log(tr("shell: kernel stopped by host"));
    } else if (status == QProcess::CrashExit) {
      // On Unix QProcess returns the terminating signal number for CrashExit.
      kernelFailure(tr("terminated by signal %1 (%2)").arg(code).arg(QString::fromLocal8Bit(strsignal(code))),
                    128 + code);
    } else if (!shutDown && !restart && (code || options_.shutdownOnClose)) {
      kernelFailure(tr("unexpected exit status %1").arg(code), code ? code : 1);
    } else {
      log(shutDown ? tr("shell: macOS shut down") : restart ? tr("shell: macOS restarts")
                                                            : tr("shell: the kernel ended with status %1").arg(code));
    }
    link_->stop();
    clipboard_->stop();
    view_->clear();
    if (rightView_) rightView_->clear();
    poll_->stop();
    killGuests();
    updateProcesses();
    updateState();
    if (closing_ || (options_.shutdownOnClose && shutDown)) {
      if (shutDown || restart) qInfo() << "Tuxintosh guest teardown complete, launchd exit" << code;
      else qWarning() << "Tuxintosh guest exited without a confirmed halt, launchd exit" << code << status;
      QTimer::singleShot(0, this, &QWidget::close);
    } else if (restart) {
      QTimer::singleShot(0, this, &MainWindow::startKernel);
    }
  });
  connect(view_, &PanelView::rendererChanged, this, [this](const QString& name) {
    if (name.isEmpty()) {
      log(tr("Display fell back to software rendering."));
      state_->setToolTip(QString());
    } else {
      log(tr("OpenGL display on %1").arg(name));
      state_->setToolTip(tr("Linux display scaling and color conversion on %1").arg(name));
    }
  });
  const auto received = [this] {
    if (++frames_ == 1 && !options_.grab.isEmpty()) {
      // Test mode: one more turn of the event loop so the frame is painted, then save.
      QTimer::singleShot(options_.grabDelay, this, [this] {
        grab().save(options_.grab);
        close();
      });
    }
    updateState();
  };
  connect(link_, &PanelLink::snapshot, this, [this, received](const QImage& image, QRect area, quint32, bool secondary) {
    (secondary ? rightView_ : view_)->setFrame(image, area);
    if (!secondary) received();
  });
  connect(link_, &PanelLink::frame, this, [this, received](const QImage& image, quint32, bool secondary) {
    (secondary ? rightView_ : view_)->setFrame(image);
    if (!secondary) received();
  });
  connect(link_, &PanelLink::patch, this, [this, received](QSize canvas, QRect rect, QByteArrayView bytes, bool secondary) {
    (secondary ? rightView_ : view_)->setPatch(canvas, rect, bytes);
    if (!secondary) received();
  }, Qt::DirectConnection);
  connect(link_, &PanelLink::power, this, [this](bool on, quint32 hz) {
    view_->setTargetHz(hz);
    view_->setPower(on);
    if (rightView_) {
      rightView_->setTargetHz(hz);
      rightView_->setPower(on);
    }
    if (panelHz_ != hz) {
      panelHz_ = hz;
      if (hz) qInfo() << "Tuxintosh guest display refresh" << hz << "Hz";
      updateState();
    }
  });
  connect(link_, &PanelLink::connectedChanged, this, [this](bool connected) {
    if (!connected) {
      panelHz_ = 0;
      view_->setTargetHz(0);
      if (rightView_) rightView_->setTargetHz(0);
    }
    updateState();
  });
  updateState();
  startHotkeys();
  view_->setFocus();
}

MainWindow::~MainWindow() {
  if (hotkeyNotifier_) hotkeyNotifier_->setEnabled(false);
  if (hotkeyFd_ >= 0) {
    ::close(hotkeyFd_);
    hotkeyFd_ = -1;
  }
  if (!hotkeyPath_.isEmpty()) {
    ::unlink(QFile::encodeName(hotkeyPath_).constData());
    hotkeyPath_.clear();
  }
  // An install that runs ends here. Its signals must not reach a window that is gone.
  for (QProcess* tool : findChildren<QProcess*>()) {
    if (tool == &process_) continue;
    tool->disconnect(this);
    tool->kill();
    tool->waitForFinished(3000);
  }
  stopKernel();
}

void MainWindow::startHotkeys() {
  if (hotkeyFd_ >= 0) return;
  QString path = qEnvironmentVariable("TUX_HOTKEY_SOCKET");
  if (path.isEmpty() || !path.startsWith('/'))
    path = QDir::homePath() + QStringLiteral("/.local/state/tuxintosh-session/hotkey.sock");
  const QByteArray encoded = QFile::encodeName(path);
  if (encoded.size() >= 108) return;
  const QString folder = QFileInfo(path).absolutePath();
  QDir().mkpath(folder);
  ::chmod(QFile::encodeName(folder).constData(), 0700);
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  memcpy(address.sun_path, encoded.constData(), size_t(encoded.size()));
  const int fd = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (fd < 0) return;
  ::unlink(encoded.constData());
  if (::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof address) != 0) {
    ::close(fd);
    return;
  }
  ::chmod(encoded.constData(), 0600);
  hotkeyFd_ = fd;
  hotkeyPath_ = path;
  hotkeyNotifier_ = new QSocketNotifier(fd, QSocketNotifier::Read, this);
  connect(hotkeyNotifier_, &QSocketNotifier::activated, this, &MainWindow::hotkeyReady);
  log(tr("shell: hardware hotkey bridge ready"));
}

void MainWindow::hotkeyReady() {
  if (hotkeyFd_ < 0) return;
  for (;;) {
    char buffer[128];
    const ssize_t n = ::recv(hotkeyFd_, buffer, sizeof buffer - 1, 0);
    if (n < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (n <= 0) break;
    buffer[n] = '\0';
    if (n < 3 || buffer[0] != 'K' || buffer[1] != ' ') continue;
    QString token = QString::fromLatin1(buffer + 2).trimmed();
    bool ok = false;
    const quint32 usage = token.startsWith(QStringLiteral("0x"), Qt::CaseInsensitive)
                              ? token.mid(2).toUInt(&ok, 16)
                              : token.toUInt(&ok, 16);
    if (!ok || usage == 0 || usage > 0xffff) continue;
    if (!hotkeyTimers_.contains(usage)) {
      link_->sendKey(0x0c, usage, true);
      auto* timer = new QTimer(this);
      timer->setSingleShot(true);
      connect(timer, &QTimer::timeout, this, [this, usage] {
        link_->sendKey(0x0c, usage, false);
        if (QTimer* done = hotkeyTimers_.take(usage)) done->deleteLater();
      });
      hotkeyTimers_.insert(usage, timer);
    }
    hotkeyTimers_.value(usage)->start(55);
  }
}

void MainWindow::log(const QString& line) { log_->appendPlainText(line); }

void MainWindow::kernelFailure(const QString& reason, int exitCode) {
  const QString message = tr("Tuxintosh kernel failure: %1").arg(reason);
  log(message);
  fprintf(stderr, "%s\n", qPrintable(message));
  if (kernelLog_.isOpen()) {
    kernelLog_.write(message.toUtf8() + '\n');
    kernelLog_.flush();
  }
  // Return control to the launcher and login recovery menu instead of leaving
  // an empty fullscreen window. Keep the interactive debug window available.
  if (options_.shutdownOnClose && !closing_)
    QTimer::singleShot(0, this, [exitCode] { QCoreApplication::exit(exitCode); });
}

void MainWindow::startKernel() {
  if (closing_) return;
  if (process_.state() != QProcess::NotRunning) return;
  requestedSignal_ = 0;
  if (!QFileInfo(options_.kernel).isExecutable()) {
    kernelFailure(tr("no executable at %1. Build the project, or give --kernel PATH.").arg(options_.kernel), 127);
    return;
  }
  // An installed session must never clear the scratch or kill the jobs of
  // another open Mac. The launcher also holds an exclusive lock.
  if (options_.shutdownOnClose) {
    if (!guests().isEmpty()) {
      qWarning() << "Tuxintosh already has an active session";
      QTimer::singleShot(0, this, &QWidget::close);
      return;
    }
  } else {
    killGuests();
  }
  QStringList args;
  if (!options_.scratch.isEmpty()) {
    QDir scratch(options_.scratch);
    if (!scratch.removeRecursively() || !QDir().mkpath(options_.scratch)) {
      kernelFailure(tr("cannot prepare the boot directory %1").arg(options_.scratch), 1);
      return;
    }
    args << QStringLiteral("--scratch") << options_.scratch;
  }
  if (!options_.root.isEmpty()) args << QStringLiteral("--root") << options_.root;
  args << QStringLiteral("--panel-port") << QString::number(options_.port);
  args << QStringLiteral("--panel") << options_.panel;
  if (options_.refresh > 0) args << QStringLiteral("--refresh") << QString::number(options_.refresh);
  if (!options_.log.isEmpty()) args << QStringLiteral("--log") << options_.log.join(QLatin1Char(','));
  if (!options_.only.isEmpty()) args << QStringLiteral("--only") << options_.only;
  // The shared folder: the kernel shows the folder of the host at this place of the guest
  // (kernel/path.h). The place is on the Desktop of the user that fwprep makes.
  if (!options_.root.isEmpty()) {
    const QString place = QStringLiteral("/Users/darwin/Desktop/Shared");
    if (!options_.share.isEmpty() && QFileInfo(options_.share).isDir()) {
      args << QStringLiteral("--share") << options_.share << place;
    } else {
      if (!options_.share.isEmpty())
        log(tr("shell: the shared folder %1 does not exist, so the system starts without it").arg(options_.share));
      // The kernel made an empty folder at the place for an earlier run. Without a shared
      // folder it goes. rmdir leaves a folder that has files.
      QDir().rmdir(options_.root + place);
    }
  }
  args << options_.extra << options_.program;
  frames_ = 0;
  kernelLog_.close();
  if (!options_.scratch.isEmpty()) {
    kernelLog_.setFileName(options_.scratch + QStringLiteral("/boot.log"));
    if (!kernelLog_.open(QIODevice::WriteOnly | QIODevice::Truncate)) log(tr("shell: cannot write %1").arg(kernelLog_.fileName()));
  }
  log(tr("shell: %1 %2").arg(options_.kernel, args.join(QLatin1Char(' '))));
  process_.start(options_.kernel, args);
}

// Takes the configuration of the user into the options of the next start. A value that the
// command line set for this run stays.
void MainWindow::apply(const Configuration& c) {
  if (!options_.rootFixed) options_.root = c.root.isEmpty() ? options_.defaultRoot : c.root;
  if (!options_.panelFixed) options_.panel = c.panel.isEmpty() ? options_.defaultPanel : c.panel;
  if (!options_.refreshFixed) options_.refresh = c.refresh;
  options_.log = c.log;
  options_.only = c.only;
  options_.clipboard = c.clipboard;
  options_.share = c.share;
}

namespace {

// A name in `folder` that no file has yet: "name.ext", then "name 2.ext", "name 3.ext".
QString freeName(const QString& folder, const QString& name) {
  if (!QFileInfo::exists(folder + QLatin1Char('/') + name)) return name;
  const int dot = name.lastIndexOf(QLatin1Char('.'));
  const QString base = dot > 0 ? name.left(dot) : name, ext = dot > 0 ? name.mid(dot) : QString();
  for (int n = 2;; ++n) {
    const QString next = QStringLiteral("%1 %2%3").arg(base).arg(n).arg(ext);
    if (!QFileInfo::exists(folder + QLatin1Char('/') + next)) return next;
  }
}

// Copies a file, a folder with what is in it, or a symbolic link as a link. Returns how
// many files it could not copy.
int copyTree(const QString& from, const QString& to) {
  const QFileInfo info(from);
  // The link with the target as it is written. QFileInfo::symLinkTarget gives an absolute
  // path of the host, which names nothing in the system.
  if (info.isSymLink()) {
    std::error_code error;
    const auto target = std::filesystem::read_symlink(std::filesystem::path(from.toStdString()), error);
    if (error) return 1;
    std::filesystem::create_symlink(target, std::filesystem::path(to.toStdString()), error);
    return error ? 1 : 0;
  }
  if (!info.isDir()) return QFile::copy(from, to) ? 0 : 1;
  if (!QDir().mkpath(to)) return 1;
  int failed = 0;
  const QStringList names = QDir(from).entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
  for (const QString& name : names) failed += copyTree(from + QLatin1Char('/') + name, to + QLatin1Char('/') + name);
  return failed;
}

}  // namespace

void MainWindow::testFocusLoss() {
  // Tab first, then Shift-Tab: both must reach the guest as the Tab key.
  for (const auto& [key, modifiers] : {std::pair{Qt::Key_Tab, Qt::NoModifier}, std::pair{Qt::Key_Backtab, Qt::ShiftModifier}}) {
    QKeyEvent down(QEvent::KeyPress, key, modifiers), up(QEvent::KeyRelease, key, modifiers);
    QApplication::sendEvent(view_, &down);
    QApplication::sendEvent(view_, &up);
  }
  QKeyEvent alt(QEvent::KeyPress, Qt::Key_Alt, Qt::AltModifier);
  QKeyEvent a(QEvent::KeyPress, Qt::Key_A, Qt::AltModifier, QStringLiteral("a"));
  QApplication::sendEvent(view_, &alt);
  QApplication::sendEvent(view_, &a);
  QFocusEvent out(QEvent::FocusOut, Qt::ActiveWindowFocusReason);
  QApplication::sendEvent(view_, &out);
}

// A disk image (.dmg) or a .xip archive holds an application to install. The system cannot attach an image,
// so the firmware tool reads it on the host and puts each application of it into the
// Applications folder of the system (tools/fwprep/appimage.go). If that fails, the image
// goes to the Desktop as any other file.
void MainWindow::installImage(const QString& image) {
  const QString name = QFileInfo(image).fileName();
  if (options_.fwprep.isEmpty()) {
    log(tr("shell: fwprep is missing, so %1 is not installed. It goes to the Desktop.").arg(name));
    copyToDesktop({image});
    return;
  }
  log(tr("shell: installing the applications of %1").arg(name));
  // The status bar shows the install until it is done. The bar moves from side to side
  // until fwprep states a first value ("percent N").
  ++installs_;
  installText_->setText(tr("Installing %1…").arg(name));
  installBar_->setRange(0, 0);
  installText_->show();
  installBar_->show();
  auto ended = [this] {
    if (--installs_ > 0) return;
    installText_->hide();
    installBar_->hide();
  };
  auto* tool = new QProcess(this);
  // What fwprep wrote, without its "percent N" lines. They move the bar.
  auto results = std::make_shared<QStringList>();
  auto read = [this, tool, results, name] {
    while (tool->canReadLine()) {
      const QString line = QString::fromLocal8Bit(tool->readLine()).trimmed();
      if (line.startsWith(QStringLiteral("percent "))) {
        installText_->setText(tr("Installing %1…").arg(name));
        installBar_->setRange(0, 100);
        installBar_->setValue(line.mid(8).toInt());
      } else if (!line.isEmpty()) {
        results->append(line);
      }
    }
  };
  connect(tool, &QProcess::readyReadStandardOutput, this, read);
  connect(tool, &QProcess::finished, this, [this, tool, image, name, read, results, ended](int status, QProcess::ExitStatus how) {
    read();
    const QString errors = QString::fromLocal8Bit(tool->readAllStandardError()).trimmed();
    tool->deleteLater();
    ended();
    if (how == QProcess::NormalExit && status == 0) {
      for (const QString& line : *results) log(QStringLiteral("shell: ") + line);
      statusBar()->showMessage(tr("%1 is installed").arg(name), 8000);
      return;
    }
    statusBar()->showMessage(tr("%1 is not installed").arg(name), 8000);
    log(tr("shell: %1 is not installed: %2").arg(name, errors.isEmpty() ? tr("fwprep failed") : errors));
    copyToDesktop({image});
  });
  connect(tool, &QProcess::errorOccurred, this, [this, tool, image, name, ended](QProcess::ProcessError error) {
    if (error != QProcess::FailedToStart) return;
    tool->deleteLater();
    ended();
    log(tr("shell: cannot start %1, so %2 goes to the Desktop").arg(options_.fwprep, name));
    copyToDesktop({image});
  });
  tool->setReadChannel(QProcess::StandardOutput);
  tool->start(options_.fwprep, {QStringLiteral("app"), QStringLiteral("-root"), options_.root, image});
}

void MainWindow::dropFiles(const QStringList& paths) {
  if (options_.root.isEmpty() || process_.state() == QProcess::NotRunning) {
    log(tr("shell: a file can be dropped only while the system runs"));
    return;
  }
  QStringList files;
  for (const QString& path : paths) {
    const bool image = path.endsWith(QStringLiteral(".dmg"), Qt::CaseInsensitive) || path.endsWith(QStringLiteral(".xip"), Qt::CaseInsensitive);
    if (image && QFileInfo(path).isFile()) installImage(path);
    else files.append(path);
  }
  if (!files.isEmpty()) copyToDesktop(files);
}

// The files go to the Desktop folder of the guest user, where the Finder shows them. The
// kernel tells the guest about the new files (kernel/arch/x86_64/fsevents.cpp). The copy
// runs in a thread of its own, so that a large file does not stop the window.
void MainWindow::copyToDesktop(const QStringList& paths) {
  // The user that fwprep makes (tools/fwprep/intel_session.go, intelSessionUser).
  const QString desktop = options_.root + QStringLiteral("/Users/darwin/Desktop");
  if (!QFileInfo(desktop).isDir()) {
    log(tr("shell: the system has no folder %1").arg(desktop));
    return;
  }
  log(tr("shell: copying %n file(s) to the Desktop of the system", nullptr, static_cast<int>(paths.size())));
  std::thread([this, paths, desktop] {
    int failed = 0;
    for (const QString& path : paths) {
      const QString name = freeName(desktop, QFileInfo(path).fileName());
      failed += copyTree(path, desktop + QLatin1Char('/') + name);
    }
    QMetaObject::invokeMethod(this, [this, failed] {
      log(failed ? tr("shell: the copy is done, %n file(s) could not be copied", nullptr, failed)
                 : tr("shell: the copy is done"));
    }, Qt::QueuedConnection);
  }).detach();
}

void MainWindow::configure() {
  ConfigurationDialog dialog(Configuration::load(), options_.defaultRoot, options_.defaultPanel, this);
  if (dialog.exec() != QDialog::Accepted) return;
  const Configuration c = dialog.configuration();
  c.save();
  apply(c);
  log(process_.state() == QProcess::NotRunning
          ? tr("shell: the configuration is saved")
          : tr("shell: the configuration is saved. It applies when the kernel starts the next time."));
}

// The setup assistant makes a root. Its folder goes into the configuration of the user, and
// the kernel starts on it if the user wants that. Returns whether there is a new root.
bool MainWindow::setup(const QString& testFolder, const QString& testPackage) {
  if (process_.state() != QProcess::NotRunning) {
    log(tr("shell: stop the system before the setup of a new one"));
    return false;
  }
  SetupSource source = options_.setup;
  source.fwprep = options_.fwprep;
  SetupAssistant assistant(source, this);
  if (!testFolder.isEmpty()) QTimer::singleShot(0, &assistant, [&] { assistant.runTest(testFolder, testPackage); });
  if (assistant.exec() != QDialog::Accepted || assistant.root().isEmpty()) return false;
  Configuration c = Configuration::load();
  c.root = assistant.root();
  c.save();
  options_.rootFixed = false;
  apply(c);
  log(tr("shell: the new system is in %1").arg(assistant.root()));
  const QString firstRun = qEnvironmentVariable("TUX_SETUP_ROOT");
  if (options_.shutdownOnClose && !firstRun.isEmpty() && assistant.root() == firstRun) {
    // Ask the launcher to select the newly installed drivers before boot.
    QCoreApplication::exit(assistant.startNow() ? 75 : 0);
  } else if (assistant.startNow()) startKernel();
  return true;
}

bool MainWindow::eventFilter(QObject* object, QEvent* event) {
  if (object == rightWindow_.get() && event->type() == QEvent::Close) {
    // Both fullscreen surfaces are one desktop. Only the primary is allowed
    // to drive launchd's halt protocol, even if the WM closes display two.
    event->ignore();
    if (!closing_) QTimer::singleShot(0, this, &QWidget::close);
    return true;
  }
  return QMainWindow::eventFilter(object, event);
}

void MainWindow::closeEvent(QCloseEvent* event) {
  if (!options_.shutdownOnClose || options_.program != QStringLiteral("/sbin/launchd") ||
      process_.state() == QProcess::NotRunning) {
    closing_ = true;
    if (rightWindow_) rightWindow_->hide();
    QMainWindow::closeEvent(event);
    return;
  }
  // Keep the event loop, panel and GPU alive while launchd drains its jobs.
  event->ignore();
  if (closing_) return;
  closing_ = true;
  view_->releaseInput();
  view_->setEnabled(false);
  if (rightView_) {
    rightView_->releaseInput();
    rightView_->setEnabled(false);
    rightView_->setAcceptDrops(false);
  }
  setAcceptDrops(false);
  auto* status = new QLabel(tr("Shutting down macOS…"), this);
  status->setStyleSheet(QStringLiteral("QLabel { color: white; background: rgba(22,22,25,225); "
                                       "font-size: 16px; border-radius: 10px; padding: 12px 22px; }"));
  status->adjustSize();
  status->move((width() - status->width()) / 2, (height() - status->height()) / 2);
  status->show();
  status->raise();

  // Only this boot's private scratch directory is visible to the kernel
  // control. No shutdown command is ever run on Linux.
  QFile marker(QDir(options_.scratch).filePath(QStringLiteral("host-halt")));
  const bool asked = !options_.scratch.isEmpty() && marker.open(QIODevice::WriteOnly | QIODevice::NewOnly);
  marker.close();
  if (asked) qInfo() << "Tuxintosh requested a guest halt";
  // An early close can precede loginwindow. Older guest kernels do not
  // read the marker either. Give PID 1 a chance to complete teardown.
  QTimer::singleShot(asked ? 20000 : 0, this, [this] {
    if (process_.state() == QProcess::NotRunning) return;
    qWarning() << "Tuxintosh waiting for guest launchd to exit, requesting termination of PID 1";
    requestedSignal_ = SIGTERM;
    process_.terminate();
    QTimer::singleShot(30000, this, &MainWindow::checkShutdown);
  });
}

void MainWindow::checkShutdown() {
  if (process_.state() == QProcess::NotRunning) return;
  auto* prompt = new QMessageBox(QMessageBox::Warning, tr("macOS is still shutting down"),
                                 tr("Force stopping could lose unsaved work."), QMessageBox::NoButton, this);
  auto* wait = prompt->addButton(tr("Keep waiting"), QMessageBox::RejectRole);
  auto* force = prompt->addButton(tr("Force stop"), QMessageBox::DestructiveRole);
  prompt->setDefaultButton(wait);
  prompt->setAttribute(Qt::WA_DeleteOnClose);
  connect(&process_, &QProcess::finished, prompt, &QMessageBox::reject);
  connect(prompt, &QMessageBox::finished, this, [this, prompt, force] {
    if (process_.state() == QProcess::NotRunning) return;
    if (prompt->clickedButton() == force) stopKernel();
    else QTimer::singleShot(30000, this, &MainWindow::checkShutdown);
  });
  prompt->open();
}

void MainWindow::stopKernel() {
  link_->stop();
  if (process_.state() == QProcess::NotRunning) return;
  // The group is the kernel's own (see the constructor): its pid is the group's id.
  const pid_t group = static_cast<pid_t>(process_.processId());
  if (group > 1 && ::kill(-group, SIGTERM) == 0) requestedSignal_ = SIGTERM;
  if (!process_.waitForFinished(2000)) {
    if (group > 1 && ::kill(-group, SIGKILL) == 0) requestedSignal_ = SIGKILL;
    process_.waitForFinished(2000);
  }
  killGuests();
}

// The host processes that run the kernel's program. A guest process is a fork of the kernel
// with a session of its own, so the group's signal does not reach it.
QList<qint64> MainWindow::guests() const {
  QList<qint64> found;
  const QString kernel = QFileInfo(options_.kernel).canonicalFilePath();
  if (kernel.isEmpty()) return found;
  const QStringList entries = QDir(QStringLiteral("/proc")).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
  for (const QString& name : entries) {
    bool number = false;
    const qint64 pid = name.toLongLong(&number);
    if (!number || pid == process_.processId()) continue;
    // A build replaces the file: a guest of an earlier build names it with " (deleted)".
    const QString exe = QFile::symLinkTarget(QStringLiteral("/proc/%1/exe").arg(pid));
    if (exe == kernel || exe == kernel + QStringLiteral(" (deleted)")) found << pid;
  }
  return found;
}

void MainWindow::killGuests() {
  for (int round = 0; round < 3; ++round) {
    const QList<qint64> pids = guests();
    if (pids.isEmpty()) return;
    for (qint64 pid : pids) ::kill(static_cast<pid_t>(pid), SIGKILL);
    usleep(300 * 1000);
  }
}

// The guest programs that run now, by name, with how many processes each has.
void MainWindow::updateProcesses() {
  QMap<QString, int> names;
  int total = 0;
  for (qint64 pid : guests()) {
    QFile comm(QStringLiteral("/proc/%1/comm").arg(pid));
    if (!comm.open(QIODevice::ReadOnly)) continue;
    ++names[QString::fromLocal8Bit(comm.readAll()).trimmed()];
    ++total;
  }
  processes_->clear();
  for (auto it = names.constBegin(); it != names.constEnd(); ++it)
    processes_->addItem(it.value() > 1 ? QStringLiteral("%1 (%2)").arg(it.key()).arg(it.value()) : it.key());
  guestCount_ = total;
  updateState();
}

void MainWindow::updateState() {
  if (options_.fullscreen) return;
  const bool running = process_.state() != QProcess::NotRunning;
  start_->setEnabled(!running);
  stop_->setEnabled(running);
  state_->setText(!running ? tr("Kernel stopped")
                  : !link_->connected() ? tr("Kernel running, %1 guest processes, no screen yet").arg(guestCount_)
                  : panelHz_ ? tr("Kernel running, %1 guest processes, %2 Hz, %3 frames").arg(guestCount_).arg(panelHz_).arg(frames_)
                             : tr("Kernel running, %1 guest processes, %2 frames").arg(guestCount_).arg(frames_));
}
