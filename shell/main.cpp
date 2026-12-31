// SPDX-License-Identifier: GPL-3.0-or-later

// tuxintosh: the desktop window of Tuxintosh. It starts ikernel and shows the guest's screen.
#include <QApplication>
#include <QCommandLineParser>
#include <QDir>
#include <QCursor>
#include <QPointer>
#include <fcntl.h>
#include <QFileInfo>
#include <QScreen>
#include <QSocketNotifier>
#include <QStandardPaths>
#include <QSurfaceFormat>
#include <QTimer>
#include <QWindow>

#include <signal.h>
#include <unistd.h>
#include <cstring>

#include "Configuration.h"
#include "ConfigurationDialog.h"
#include "GpuPanel.h"
#include "MainWindow.h"
#include "PanelUpload.h"
#include "ReplugWatch.h"
#include "panel_link.h"

namespace {
// Keep existing installations and partial downloads in place for rollback.
// Prefer an installed system over an unfinished setup in either location.
QString installationFolder() {
  const QDir data(QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation));
  const QString current = data.filePath(QStringLiteral("Tuxintosh"));
  const QString previous = data.filePath(QStringLiteral("Apfelkern"));
  const QString original = QDir::home().filePath(QStringLiteral(".local/share/Apfelkern"));
  for (const QString& item : {QStringLiteral("/root/sbin/launchd"), QStringLiteral("/InstallAssistant.pkg"),
                              QStringLiteral("/InstallAssistant.pkg.part")}) {
    if (QFileInfo::exists(current + item)) return current;
    if (QFileInfo::exists(previous + item)) return previous;
    if (QFileInfo::exists(original + item)) return original;
  }
  return current;
}

QString sessionProgram(const QDir& bin) {
  for (const QString& name : {QStringLiteral("tuxintosh-session"), QStringLiteral("apfelkern-session")}) {
    for (const QString& path : {bin.filePath(name), bin.filePath(QStringLiteral("../guest-session/") + name)}) {
      const QFileInfo file(path);
      if (file.isFile()) return file.canonicalFilePath();
    }
  }
  return {};
}

// Set both the native screen and its virtual-desktop coordinates before the
// first map. An X11 window manager may pick a monitor from the window's centre.
QScreen* fullscreenTarget(bool leftmost, const QString& output) {
  const auto screens = QGuiApplication::screens();
  if (!leftmost) {
    // The desktop launcher snapshots the monitor before starting the GPU.
    for (auto* screen : screens)
      if (!output.isEmpty() && screen->name() == output) return screen;
    if (auto* underPointer = QGuiApplication::screenAt(QCursor::pos())) return underPointer;
    return QGuiApplication::primaryScreen();
  }
  QScreen* left = QGuiApplication::primaryScreen();
  for (auto* screen : screens) {
    if (!left || screen->geometry().left() < left->geometry().left() ||
        (screen->geometry().left() == left->geometry().left() &&
         screen->geometry().top() < left->geometry().top())) left = screen;
  }
  return left;
}

// XWayland connector names need not match DRM. The login session has
// already set the monitor modes and arrangement before spawning Qt.
QScreen* rightNeighbor(QScreen* left) {
  if (!left) return nullptr;
  const QRect a = left->geometry();
  for (auto* screen : left->virtualSiblings()) {
    const QRect b = screen->geometry();
    if (screen != left && b.top() == a.top() && b.left() == a.x() + a.width() &&
        b.size() == a.size()) return screen;
  }
  return nullptr;
}

void showFullscreen(QMainWindow& window, QPointer<QScreen> target) {
  window.setWindowFlag(Qt::FramelessWindowHint);
  window.winId();
  if (target) {
    window.windowHandle()->setScreen(target);
    window.setGeometry(target->geometry());
    qInfo() << "Tuxintosh fullscreen target" << target->name() << target->geometry()
            << "host Hz" << target->refreshRate();
  }
  window.showFullScreen();
  // Retry once after the window manager has placed the window.
  QTimer::singleShot(250, &window, [&window, target] {
    if (!target || !window.isFullScreen()) return;
    if (!target->geometry().contains(window.frameGeometry().center())) {
      window.showNormal();
      window.windowHandle()->setScreen(target);
      window.setGeometry(target->geometry());
      window.showFullScreen();
    }
    QTimer::singleShot(250, &window, [&window] {
      qInfo() << "Tuxintosh fullscreen geometry" << window.frameGeometry()
              << "guest viewport" << window.centralWidget()->size();
    });
  });
}
}  // namespace

int main(int argc, char** argv) {
  // The top-level backing store and shared OpenGL contexts can be created
  // while Qt starts. Give them the same interval as the panel widget.
  bool unpaced = false;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--") == 0) break;
    if (std::strcmp(argv[i], "--kernel-arg") == 0) { ++i; continue; }
    if (std::strcmp(argv[i], "--unpaced") != 0 && std::strcmp(argv[i], "--uncapped") != 0) continue;
    unpaced = true;
    break;
  }
  if (panel::swapInterval(unpaced) == 0) {
    QSurfaceFormat format = QSurfaceFormat::defaultFormat();
    format.setSwapInterval(0);
    QSurfaceFormat::setDefaultFormat(format);
    if (unpaced) QCoreApplication::setAttribute(Qt::AA_CompressHighFrequencyEvents, false);
  }
  QApplication app(argc, argv);
  // The XCB GL integration is fixed for the lifetime of QApplication.
  // A probe never opens a window, touches the Mac root or boots a guest.
  if (argc == 2 && std::strcmp(argv[1], "--check-nvidia-egl") == 0)
    return GpuPanel::supportsNvidiaEgl() ? 0 : 1;
  QApplication::setOrganizationName(QStringLiteral("Tuxintosh"));
  QApplication::setApplicationName(QStringLiteral("Tuxintosh"));
  QApplication::setDesktopFileName(QStringLiteral("tuxintosh"));

  QCommandLineParser parser;
  parser.setApplicationDescription(QStringLiteral("Starts ikernel and shows the guest's screen."));
  parser.addHelpOption();
  parser.addOptions({
      {QStringLiteral("kernel"), QStringLiteral("The ikernel binary. Default: build/kernel/ikernel, else ikernel-stub beside this program."), QStringLiteral("path")},
      {QStringLiteral("root"), QStringLiteral("The prepared firmware root (ikernel --root). Default: work/root-intel of the project."), QStringLiteral("dir")},
      {QStringLiteral("scratch"), QStringLiteral("The directory for the files of one boot (ikernel --scratch). Default: work/boot of the project."), QStringLiteral("dir")},
      {QStringLiteral("panel"), QStringLiteral("The size of the guest's screen, WxH. Default: 1280x800."), QStringLiteral("size")},
      {QStringLiteral("refresh"), QStringLiteral("Guest display refresh rate for this run (%1 to %2 Hz).").arg(kPanelMinHz).arg(kPanelMaxHz), QStringLiteral("Hz")},
      {QStringLiteral("fullscreen"), QStringLiteral("Start fullscreen on the monitor under the pointer.")},
      {QStringLiteral("fullscreen-output"), QStringLiteral("Start fullscreen on this output, or at the pointer if disconnected."), QStringLiteral("name")},
      {QStringLiteral("shutdown-on-close"), QStringLiteral("Request a guest halt and wait for launchd when closing.")},
      {QStringLiteral("fullscreen-left"), QStringLiteral("Show only the Mac desktop on the leftmost monitor.")},
      {QStringLiteral("performance-overlay"), QStringLiteral("Show and log guest frame delivery and presentation once a second.")},
      {QStringList{QStringLiteral("unpaced"), QStringLiteral("uncapped")},
       QStringLiteral("Request unsynchronised swaps and submit every native panel update for benchmarking. Guest timing stays at --refresh.")},
      {QStringLiteral("port"), QStringLiteral("The TCP port of the panel link. Default: 27042."), QStringLiteral("port")},
      {QStringLiteral("kernel-arg"), QStringLiteral("One more ikernel argument (repeat for more)."), QStringLiteral("arg")},
      {QStringLiteral("no-start"), QStringLiteral("Do not start the kernel when the window opens.")},
      {QStringLiteral("grab"), QStringLiteral("Test: save the window with its first frame to this file and quit."), QStringLiteral("file")},
      {QStringLiteral("share"), QStringLiteral("A folder of this computer that the system shows as \"Shared\" on its Desktop, for this run."), QStringLiteral("dir")},
      {QStringLiteral("fwprep"), QStringLiteral("The firmware tool, which installs a dropped disk image. Default: fwprep beside this program, in build/host, or in the PATH."), QStringLiteral("path")},
      {QStringLiteral("setup"), QStringLiteral("Open the setup assistant, which makes a system from the installer of macOS.")},
      {QStringLiteral("setup-url"), QStringLiteral("Test: the address that the setup assistant downloads the installer package from."), QStringLiteral("url")},
      {QStringLiteral("setup-size"), QStringLiteral("Test: the size of that package in bytes."), QStringLiteral("bytes")},
      {QStringLiteral("test-setup"), QStringLiteral("Test: run the setup assistant with no user, with this folder for the system, and quit."), QStringLiteral("dir")},
      {QStringLiteral("test-setup-package"), QStringLiteral("Test: with --test-setup, use this installer package and download none."), QStringLiteral("file")},
      {QStringLiteral("grab-setup"), QStringLiteral("Test: save a picture of the second page of the setup assistant to this file and quit."), QStringLiteral("file")},
      {QStringLiteral("grab-delay"), QStringLiteral("Test: with --grab, wait this long after the first frame, so that the picture shows a later state."), QStringLiteral("ms")},
      {QStringLiteral("test-focus-loss"), QStringLiteral("Test: press Tab and Shift-Tab in the picture, then Option and A, then take the focus away from it.")},
      {QStringLiteral("test-drop"), QStringLiteral("Test: one second after the start, copy this file into the system as a drop on the window does (repeat for more)."), QStringLiteral("file")},
      {QStringLiteral("grab-configuration"), QStringLiteral("Test: save a picture of the configuration dialog to this file and quit."), QStringLiteral("file")},
  });
  parser.addPositionalArgument(QStringLiteral("program"), QStringLiteral("The first guest program. Default: /sbin/launchd."));
  parser.process(app);

  Options o;
  const bool leftmost = parser.isSet(QStringLiteral("fullscreen-left"));
  o.fullscreen = leftmost || parser.isSet(QStringLiteral("fullscreen")) || parser.isSet(QStringLiteral("fullscreen-output"));
  o.shutdownOnClose = parser.isSet(QStringLiteral("shutdown-on-close"));
  o.performanceOverlay = parser.isSet(QStringLiteral("performance-overlay"));
  o.unpaced = parser.isSet(QStringLiteral("unpaced"));
  const QDir bin(QCoreApplication::applicationDirPath());
  o.kernel = parser.value(QStringLiteral("kernel"));
  // The program is build/bin/tuxintosh of the project: the kernel and the root have their places there.
  const QString built = QDir::cleanPath(bin.filePath(QStringLiteral("../kernel/ikernel")));
  const QString project = QDir::cleanPath(bin.filePath(QStringLiteral("../..")));
  const bool real = o.kernel.isEmpty() ? QFileInfo::exists(built) : !o.kernel.endsWith(QStringLiteral("ikernel-stub"));
  if (o.kernel.isEmpty()) o.kernel = real ? built : bin.filePath(QStringLiteral("ikernel-stub"));
  // A value comes from the command line, else from the configuration of the user, else it is
  // the default of the program.
  const Configuration stored = Configuration::load();
  o.setup.folder = installationFolder();
  o.setup.project = QDir(project).dirName() == QStringLiteral("build")
      ? QFileInfo(project).absolutePath() : project;
  o.scratch = parser.value(QStringLiteral("scratch"));
  if (real) {
    for (const QString& root : {project + QStringLiteral("/work/root-intel"), o.setup.folder + QStringLiteral("/root")}) {
      if (QFileInfo::exists(root + QStringLiteral("/sbin/launchd"))) {
        o.defaultRoot = root;
        break;
      }
    }
    if (o.scratch.isEmpty()) o.scratch = project + QStringLiteral("/work/boot");
  }
  o.rootFixed = parser.isSet(QStringLiteral("root"));
  o.root = o.rootFixed ? parser.value(QStringLiteral("root")) : stored.root.isEmpty() ? o.defaultRoot : stored.root;
  o.panelFixed = parser.isSet(QStringLiteral("panel"));
  o.panel = o.panelFixed ? parser.value(QStringLiteral("panel")) : stored.panel.isEmpty() ? o.defaultPanel : stored.panel;
  o.refreshFixed = parser.isSet(QStringLiteral("refresh"));
  o.refresh = o.refreshFixed ? parser.value(QStringLiteral("refresh")).toInt() : stored.refresh;
  if (o.refreshFixed && (o.refresh < kPanelMinHz || o.refresh > kPanelMaxHz)) {
    qCritical("tuxintosh: --refresh needs a whole number from %d to %d Hz.", kPanelMinHz, kPanelMaxHz);
    return 2;
  }
  o.log = stored.log;
  o.only = stored.only;
  o.clipboard = stored.clipboard;
  o.share = parser.isSet(QStringLiteral("share")) ? parser.value(QStringLiteral("share")) : stored.share;
  if (parser.isSet(QStringLiteral("port"))) o.port = parser.value(QStringLiteral("port")).toUShort();
  o.setup.url = parser.isSet(QStringLiteral("setup-url")) ? parser.value(QStringLiteral("setup-url")) : SetupSource::defaultUrl();
  o.setup.size = parser.isSet(QStringLiteral("setup-url")) ? parser.value(QStringLiteral("setup-size")).toLongLong() : SetupSource::defaultSize();
  o.setup.session = sessionProgram(bin);
  o.extra = parser.values(QStringLiteral("kernel-arg"));
  if (o.unpaced && !o.extra.contains(QStringLiteral("--unpaced"))) o.extra << QStringLiteral("--unpaced");
  o.grab = parser.value(QStringLiteral("grab"));
  if (parser.isSet(QStringLiteral("grab-delay"))) o.grabDelay = qMax(0, parser.value(QStringLiteral("grab-delay")).toInt());
  o.fwprep = parser.value(QStringLiteral("fwprep"));
  if (o.fwprep.isEmpty()) {
    for (const QString& path : {bin.filePath(QStringLiteral("fwprep")), bin.filePath(QStringLiteral("../host/fwprep"))})
      if (o.fwprep.isEmpty() && QFileInfo(path).isExecutable()) o.fwprep = QFileInfo(path).canonicalFilePath();
    if (o.fwprep.isEmpty()) o.fwprep = QStandardPaths::findExecutable(QStringLiteral("fwprep"));
  }
  if (!parser.positionalArguments().isEmpty()) o.program = parser.positionalArguments().first();

  // Ctrl-C and a closed terminal end the program as a closed window does, so that the window
  // stops the kernel and the guest processes. The handler only writes to a pipe.
  static int wake[2];
  if (pipe2(wake, O_NONBLOCK | O_CLOEXEC) == 0) {
    auto* notifier = new QSocketNotifier(wake[0], QSocketNotifier::Read, &app);
    QObject::connect(notifier, &QSocketNotifier::activated, &app, [] {
      char pending[64];
      while (::read(wake[0], pending, sizeof pending) > 0) {}
      QApplication::closeAllWindows();
    });
    struct sigaction action = {};
    action.sa_handler = [](int) { char c = 1; (void)!write(wake[1], &c, 1); };
    for (int sig : {SIGINT, SIGTERM, SIGHUP}) sigaction(sig, &action, nullptr);
  }

  if (parser.isSet(QStringLiteral("grab-configuration"))) {
    ConfigurationDialog dialog(stored, o.defaultRoot, o.defaultPanel);
    dialog.show();
    const QString file = parser.value(QStringLiteral("grab-configuration"));
    QTimer::singleShot(200, &dialog, [&dialog, file] {
      dialog.grab().save(file);
      QApplication::quit();
    });
    return app.exec();
  }

  if (parser.isSet(QStringLiteral("grab-setup"))) {
    o.setup.fwprep = o.fwprep;
    SetupAssistant assistant(o.setup);
    assistant.show();
    assistant.next();
    const QString file = parser.value(QStringLiteral("grab-setup"));
    QTimer::singleShot(200, &assistant, [&assistant, file] {
      assistant.grab().save(file);
      QApplication::quit();
    });
    return app.exec();
  }

  // Match the dedicated kernel's exact opt-in. Ordinary desktop runs still
  // use the launcher's snapshot of the output under the pointer.
  const bool dualRequested = qgetenv("TUX_DUAL_DISPLAY") == "1";
  QPointer<QScreen> mainScreen;
  if (o.fullscreen)
    mainScreen = fullscreenTarget(leftmost || dualRequested, parser.value(QStringLiteral("fullscreen-output")));
  QPointer<QScreen> otherScreen = dualRequested ? rightNeighbor(mainScreen) : nullptr;
  o.dual = !otherScreen.isNull();
  if (dualRequested && !o.dual) {
    // Never let the guest map windows or the cursor to an invisible output.
    qWarning() << "Tuxintosh: no adjacent pair of equal fullscreen outputs, using one display";
    qunsetenv("TUX_DUAL_DISPLAY");
  }
  MainWindow window(o);
  if (o.fullscreen) {
    if (window.rightWindow()) showFullscreen(*window.rightWindow(), otherScreen);
    showFullscreen(window, mainScreen);
    if (mainScreen && otherScreen && app.screens().size() == 2 &&
        tuxintosh::display::canRepair(o.dual, o.fullscreen, app.platformName().toStdString(), qgetenv))
      new tuxintosh::display::ReplugWatch(window, *window.rightWindow(), mainScreen, otherScreen);
  } else {
    window.resize(1100, 860);
    window.show();
  }
  if (parser.isSet(QStringLiteral("test-setup"))) {
    const bool made = window.setup(parser.value(QStringLiteral("test-setup")), parser.value(QStringLiteral("test-setup-package")));
    return made ? 0 : 1;
  }
  // With a real kernel and no system to run, the setup assistant comes first.
  const bool noSystem = real && !QFileInfo::exists(o.root + QStringLiteral("/sbin/launchd")) && o.program == QStringLiteral("/sbin/launchd");
  if (parser.isSet(QStringLiteral("setup")) || (noSystem && !parser.isSet(QStringLiteral("no-start")) && o.grab.isEmpty()))
    QTimer::singleShot(0, &window, [&window, noSystem, &o] {
      if (!window.setup() && noSystem && o.shutdownOnClose) window.close();
    });
  else if (!parser.isSet(QStringLiteral("no-start"))) window.startKernel();
  const QStringList drops = parser.values(QStringLiteral("test-drop"));
  if (!drops.isEmpty()) QTimer::singleShot(1000, &window, [&window, drops] { window.dropFiles(drops); });
  if (parser.isSet(QStringLiteral("test-focus-loss"))) QTimer::singleShot(1500, &window, [&window] { window.testFocusLoss(); });
  return app.exec();
}
