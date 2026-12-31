// SPDX-License-Identifier: GPL-3.0-or-later
#include "SetupAssistant.h"

#include <filesystem>
#include <system_error>
#include <QThreadPool>

#include <QButtonGroup>
#include <QCheckBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMessageBox>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QRadioButton>
#include <QStorageInfo>
#include <QTimer>
#include <QTemporaryDir>
#include <QVBoxLayout>

namespace {

const qint64 kRootBytes = 28'000'000'000ll;  // the root that fwprep makes from the 26.7.3 package
const int kMostTries = 5;

QString amount(qint64 bytes) { return QLocale().formattedDataSize(bytes, 1, QLocale::DataSizeSIFormat); }

// Removes a folder tree, also one with folders that have no write permission. The firmware
// has such folders.
void removeTree(const QString& path) {
  namespace fs = std::filesystem;
  std::error_code error;
  const fs::path top(path.toStdString());
  if (!fs::exists(fs::symlink_status(top, error))) return;
  if (fs::is_directory(fs::symlink_status(top, error))) {
    fs::permissions(top, fs::perms::owner_all, fs::perm_options::add, error);
    for (auto it = fs::recursive_directory_iterator(top, fs::directory_options::skip_permission_denied, error);
         !error && it != fs::recursive_directory_iterator(); it.increment(error)) {
      std::error_code ignored;
      if (it->is_directory(ignored) && !it->is_symlink(ignored))
        fs::permissions(it->path(), fs::perms::owner_all, fs::perm_options::add, ignored);
    }
  }
  fs::remove_all(top, error);
}

// What a step of fwprep does, for the user (tools/fwprep/intel.go, install).
QString stepText(const QString& step) {
  if (step == QLatin1String("system")) return SetupAssistant::tr("Unpacking the system");
  if (step == QLatin1String("links")) return SetupAssistant::tr("Making the links of the system");
  if (step == QLatin1String("cryptex")) return SetupAssistant::tr("Unpacking the system libraries");
  if (step == QLatin1String("cache")) return SetupAssistant::tr("Preparing the system libraries");
  if (step == QLatin1String("registry")) return SetupAssistant::tr("Writing the hardware description");
  if (step == QLatin1String("data")) return SetupAssistant::tr("Preparing the user data");
  if (step == QLatin1String("session")) return SetupAssistant::tr("Installing the session program");
  return SetupAssistant::tr("Finishing");
}

}  // namespace

QString SetupSource::defaultUrl() {
  return QStringLiteral("https://swcdn.apple.com/content/downloads/02/21/142-54128-A_OWMUBNYT6S/"
                        "xlorkwl2msc8dgn34ayr8dk2jm8xka68z3/InstallAssistant.pkg");
}
qint64 SetupSource::defaultSize() { return 18388869343ll; }

// The page that asks for the package and the folder. It is complete when the work can start.
class SetupAssistant::SourcePage : public QWizardPage {
 public:
  explicit SourcePage(SetupAssistant* a) : QWizardPage(a), a_(a) {}
  bool isComplete() const override { return a_->sourceState_->property("ok").toBool(); }
  void check() {
    QString problem;
    const QString folder = a_->folder();
    const bool download = a_->fromApple_->isChecked();
    const bool have = download && QFileInfo(folder + QStringLiteral("/InstallAssistant.pkg")).isFile();
    const qint64 partBytes = download ? QFileInfo(folder + QStringLiteral("/InstallAssistant.pkg.part")).size() : 0;
    const qint64 need = kRootBytes + (download && !have ? qMax<qint64>(0, a_->source_.size - partBytes) : 0);
    // The folder that exists at or above the chosen one says how much space is free.
    QString at = folder;
    while (!at.isEmpty() && !QFileInfo(at).isDir()) at = QFileInfo(at).path() == at ? QString() : QFileInfo(at).path();
    const qint64 free = at.isEmpty() ? -1 : QStorageInfo(at).bytesAvailable();
    if (a_->source_.fwprep.isEmpty())
      problem = tr("The program fwprep is missing. Build it with scripts/build-fwprep.sh.");
    else if (a_->source_.session.isEmpty())
      problem = tr("The session program is missing. Build it with scripts/build-session.sh.");
    else if (folder.isEmpty() || QDir::isRelativePath(folder))
      problem = tr("Give the folder as a full path.");
    else if (QFileInfo::exists(folder + QStringLiteral("/root")))
      problem = tr("%1 exists. Choose another folder, or set this root folder in the configuration.")
                    .arg(QDir::toNativeSeparators(folder + QStringLiteral("/root")));
    else if (!download && !QFileInfo(a_->file_->text().trimmed()).isFile())
      problem = tr("Choose the file InstallAssistant.pkg.");
    else if (free >= 0 && free < need)
      problem = tr("The disk has %1 free. The setup needs %2.").arg(amount(free), amount(need));
    QString text = problem;
    if (problem.isEmpty()) {
      text = tr("The setup needs %1 on the disk, which has %2 free.").arg(amount(need), free < 0 ? tr("an unknown amount") : amount(free));
      if (have) text += QLatin1Char(' ') + tr("The folder has a package from an earlier download, which the setup uses.");
      else if (partBytes > 0) text += QLatin1Char(' ') + tr("The download continues after %1.").arg(amount(partBytes));
    }
    a_->sourceState_->setText(text);
    a_->sourceState_->setProperty("ok", problem.isEmpty());
    a_->file_->setEnabled(!download);
    a_->fileBrowse_->setEnabled(!download);
    emit completeChanged();
  }
  void initializePage() override { check(); }

 private:
  SetupAssistant* a_;
};

// The page that shows the work. It is complete when the root is there.
class SetupAssistant::WorkPage : public QWizardPage {
 public:
  explicit WorkPage(SetupAssistant* a) : QWizardPage(a), a_(a) {}
  bool isComplete() const override { return a_->done_; }
  void initializePage() override { QTimer::singleShot(0, a_, &SetupAssistant::begin); }
  void changed() { emit completeChanged(); }

 private:
  SetupAssistant* a_;
};

SetupAssistant::SetupAssistant(const SetupSource& source, QWidget* parent) : QWizard(parent), source_(source) {
  setWindowTitle(tr("Set up a system"));
  setWizardStyle(QWizard::ClassicStyle);
  setOption(QWizard::NoBackButtonOnLastPage);
  setMinimumSize(640, 480);

  auto* intro = new QWizardPage(this);
  intro->setTitle(tr("A system for Tuxintosh"));
  auto* introText = new QLabel(
      tr("<p>Tuxintosh runs the programs of macOS, and it needs the files of macOS for that. This assistant "
         "makes a system from the installer of macOS 26 for Intel Macs.</p>"
         "<p>The assistant prepares your system in three steps.</p>"
         "<ol><li>It downloads the installer package from the servers of Apple (%1). You can also give "
         "a package that you have.</li>"
         "<li>It unpacks the system into a folder (%2). This takes some minutes.</li><li>It installs the components you select on the next page.</li></ol>"
         "<p>The license of macOS permits its use on Apple-branded computers only. You decide if and where "
         "you use the software. Tuxintosh contains no file of Apple.</p>")
          .arg(amount(source_.size), amount(kRootBytes)),
      intro);
  introText->setWordWrap(true);
  auto* introLayout = new QVBoxLayout(intro);
  introLayout->addWidget(introText);
  introLayout->addStretch(1);
  setPage(kIntro, intro);

  auto* sourcePage = new SourcePage(this);
  sourcePage->setTitle(tr("The installer package and the folder"));
  auto* sourceLayout = new QVBoxLayout(sourcePage);
  fromApple_ = new QRadioButton(tr("Download macOS 26.7.3 from Apple (%1)").arg(amount(source_.size)), sourcePage);
  fromFile_ = new QRadioButton(tr("Use a package of this computer (InstallAssistant.pkg of macOS 26)"), sourcePage);
  fromApple_->setChecked(true);
  file_ = new QLineEdit(sourcePage);
  file_->setPlaceholderText(tr("InstallAssistant.pkg"));
  fileBrowse_ = new QPushButton(tr("Choose…"), sourcePage);
  auto* fileRow = new QHBoxLayout;
  fileRow->setContentsMargins(24, 0, 0, 0);
  fileRow->addWidget(file_, 1);
  fileRow->addWidget(fileBrowse_);
  folder_ = new QLineEdit(source_.folder, sourcePage);
  auto* folderBrowse = new QPushButton(tr("Choose…"), sourcePage);
  auto* folderRow = new QHBoxLayout;
  folderRow->addWidget(folder_, 1);
  folderRow->addWidget(folderBrowse);
  auto* folderForm = new QFormLayout;
  folderForm->addRow(tr("Folder for the system:"), folderRow);
  sourceState_ = new QLabel(sourcePage);
  sourceState_->setWordWrap(true);
  sourceLayout->addWidget(fromApple_);
  sourceLayout->addWidget(fromFile_);
  sourceLayout->addLayout(fileRow);
  sourceLayout->addSpacing(12);
  sourceLayout->addLayout(folderForm);
  drivers_ = new QCheckBox(tr("Install accelerated graphics and audio (downloads a verified graphics bundle if needed)"), sourcePage);
  const QDir project(source_.project);
  drivers_->setEnabled(project.exists("graphics/guest/extract_guest.py") &&
                       project.exists("build/guest-audio-mac/ApfelkernAudio.driver"));
  drivers_->setChecked(drivers_->isEnabled());
  integration_ = new QCheckBox(tr("Enable Linux apps and Finder access to live Linux files (including edits)"), sourcePage);
  const bool built = project.exists("build/metal/driver/TuxMetadata") && project.exists("build/metal/bin/linux-apps") &&
                     project.exists("build/metal/bin/linux-portal/SurfaceHost");
  connect(drivers_, &QCheckBox::toggled, integration_, [this, built](bool enabled) {
    integration_->setEnabled(enabled && built);
    if (!enabled) integration_->setChecked(false);
  });
  integration_->setEnabled(built && drivers_->isChecked());
  sourceLayout->addWidget(drivers_);
  sourceLayout->addWidget(integration_);
  if (!built) sourceLayout->addWidget(new QLabel(tr("Linux integration needs scripts/build-desktop.sh with MACSDK set."), sourcePage));
  sourceLayout->addWidget(sourceState_);
  sourceLayout->addStretch(1);
  setPage(kSource, sourcePage);
  connect(fromApple_, &QRadioButton::toggled, sourcePage, [sourcePage] { sourcePage->check(); });
  connect(file_, &QLineEdit::textChanged, sourcePage, [sourcePage] { sourcePage->check(); });
  connect(folder_, &QLineEdit::textChanged, sourcePage, [sourcePage] { sourcePage->check(); });
  connect(fileBrowse_, &QPushButton::clicked, this, [this] {
    const QString file = QFileDialog::getOpenFileName(this, tr("Installer package"), QDir::homePath(),
                                                      tr("Installer packages (*.pkg);;All files (*)"));
    if (!file.isEmpty()) file_->setText(file);
  });
  connect(folderBrowse, &QPushButton::clicked, this, [this] {
    const QString dir = QFileDialog::getExistingDirectory(this, tr("Folder for the system"), QDir::homePath());
    if (!dir.isEmpty()) folder_->setText(dir);
  });

  auto* work = new WorkPage(this);
  work->setTitle(tr("Making the system"));
  auto* workLayout = new QVBoxLayout(work);
  step_ = new QLabel(work);
  QFont bold = step_->font();
  bold.setBold(true);
  step_->setFont(bold);
  bar_ = new QProgressBar(work);
  detail_ = new QLabel(work);
  detail_->setWordWrap(true);
  detail_->setTextInteractionFlags(Qt::TextSelectableByMouse);
  output_ = new QPlainTextEdit(work);
  output_->setReadOnly(true);
  output_->setMaximumBlockCount(500);
  again_ = new QPushButton(tr("Try again"), work);
  again_->hide();
  auto* againRow = new QHBoxLayout;
  againRow->addWidget(again_);
  againRow->addStretch(1);
  workLayout->addWidget(step_);
  workLayout->addWidget(bar_);
  workLayout->addWidget(detail_);
  workLayout->addLayout(againRow);
  workLayout->addWidget(output_, 1);
  setPage(kWork, work);
  connect(again_, &QPushButton::clicked, this, &SetupAssistant::begin);

  auto* done = new QWizardPage(this);
  done->setTitle(tr("The system is ready"));
  auto* doneLayout = new QVBoxLayout(done);
  auto* doneText = new QLabel(tr("The root folder is set in the configuration. The installer package stays in the folder "
                                 "of the system. Tuxintosh does not need it any more, so you can delete it."),
                              done);
  doneText->setWordWrap(true);
  startNow_ = new QCheckBox(tr("Start the system now"), done);
  startNow_->setChecked(true);
  doneLayout->addWidget(doneText);
  doneLayout->addWidget(startNow_);
  doneLayout->addStretch(1);
  setPage(kDone, done);

  net_ = new QNetworkAccessManager(this);
}

SetupAssistant::~SetupAssistant() { stopWork(); }

// A test: the assistant goes through its pages with these values, as a user does with Next.
void SetupAssistant::runTest(const QString& folder, const QString& package) {
  folder_->setText(folder);
  if (integration_->isEnabled()) integration_->setChecked(true);
  startNow_->setChecked(false);  // the test makes the system and does not run it
  if (!package.isEmpty()) {
    fromFile_->setChecked(true);
    file_->setText(package);
  }
  next();
  if (!page(kSource)->isComplete()) {
    fprintf(stderr, "setup test: %s\n", qPrintable(sourceState_->text()));
    QTimer::singleShot(0, this, &QWizard::reject);
    return;
  }
  next();
  auto* watch = new QTimer(this);
  connect(watch, &QTimer::timeout, this, [this] {
    if (done_) accept();
    else if (!working_ && !again_->isHidden()) {
      fprintf(stderr, "setup test: %s\n", qPrintable(detail_->text()));
      QWizard::reject();
    }
  });
  watch->start(200);
}

bool SetupAssistant::startNow() const { return startNow_->isChecked(); }
QString SetupAssistant::folder() const { return QDir::cleanPath(folder_->text().trimmed()); }
QString SetupAssistant::package() const {
  return fromApple_->isChecked() ? folder() + QStringLiteral("/InstallAssistant.pkg") : file_->text().trimmed();
}

void SetupAssistant::say(const QString& step, const QString& detail) {
  step_->setText(step);
  detail_->setText(detail);
}

// Cancel while the work runs: ask first, because the unpacked part is lost. The part of
// the download stays, and the next download continues after it.
void SetupAssistant::reject() {
  if (working_) {
    const auto answer = QMessageBox::question(this, windowTitle(),
                                              tr("The setup is not complete. Stop it? A download continues at the next setup."));
    if (answer != QMessageBox::Yes) return;
  }
  stopWork();
  QWizard::reject();
}

void SetupAssistant::stopWork() {
  working_ = false;
  if (reply_) {
    QNetworkReply* reply = reply_;
    reply_ = nullptr;
    reply->disconnect(this);
    reply->abort();
    reply->deleteLater();
  }
  part_.close();
  if (tool_) {
    QProcess* tool = tool_;
    tool_ = nullptr;
    tool->disconnect(this);
    tool->kill();
    tool->waitForFinished(5000);
    tool->deleteLater();
  }
  discardStage();
}

void SetupAssistant::discardStage() {
  tasks_.clear();
  if (stage_.isEmpty()) return;
  // Never race a retry or remove a pre-existing folder chosen by the user.
  QThreadPool::globalInstance()->start([path = stage_] { removeTree(path); });
  stage_.clear();
}

void SetupAssistant::fail(const QString& text) {
  working_ = false;
  bar_->setRange(0, 1);
  bar_->setValue(0);
  say(tr("The setup stopped"), text);
  again_->show();
  button(QWizard::BackButton)->setEnabled(true);
}

void SetupAssistant::begin() {
  if (working_ || done_) return;
  working_ = true;
  again_->hide();
  button(QWizard::BackButton)->setEnabled(false);
  if (!QDir().mkpath(folder())) {
    fail(tr("Cannot make the folder %1.").arg(QDir::toNativeSeparators(folder())));
    return;
  }
  if (!fromApple_->isChecked() || QFileInfo(package()).isFile()) {
    prepare();
    return;
  }
  tries_ = 0;
  download();
}

void SetupAssistant::download() {
  part_.setFileName(package() + QStringLiteral(".part"));
  if (!part_.open(QIODevice::WriteOnly | QIODevice::Append)) {
    fail(tr("Cannot write %1: %2").arg(QDir::toNativeSeparators(part_.fileName()), part_.errorString()));
    return;
  }
  const qint64 have = part_.size();
  if (source_.size > 0 && have == source_.size) {  // an earlier download ended before the rename
    downloadEnded();
    return;
  }
  QNetworkRequest request{QUrl(source_.url)};
  request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
  if (have > 0) request.setRawHeader("Range", "bytes=" + QByteArray::number(have) + "-");
  total_ = source_.size;
  speedClock_.start();
  speedBytes_ = have;
  speed_ = 0;
  bar_->setRange(0, 1000);
  say(tr("Downloading the installer package"), have > 0 ? tr("Continuing after %1").arg(amount(have)) : tr("Connecting"));
  reply_ = net_->get(request);
  connect(reply_, &QNetworkReply::readyRead, this, &SetupAssistant::received);
  connect(reply_, &QNetworkReply::finished, this, &SetupAssistant::downloadEnded);
}

void SetupAssistant::received() {
  if (!reply_) return;
  const int status = reply_->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
  if (status != 200 && status != 206) return;  // an error page is not a part of the package
  if (!reply_->property("seen").toBool()) {
    reply_->setProperty("seen", true);
    if (status == 200 && part_.size() > 0) {  // the server sends the whole file again, with no range
      part_.resize(0);
      speedBytes_ = 0;
    }
    // The size of the whole package: the end of Content-Range, or the length of a whole answer.
    const QByteArray range = reply_->rawHeader("Content-Range");
    const qint64 length = reply_->header(QNetworkRequest::ContentLengthHeader).toLongLong();
    if (status == 206 && range.contains('/')) total_ = range.mid(range.lastIndexOf('/') + 1).trimmed().toLongLong();
    else if (status == 200 && length > 0) total_ = length;
  }
  const QByteArray data = reply_->readAll();
  if (data.isEmpty()) return;
  if (part_.write(data) != data.size()) {
    const QString error = part_.errorString();
    stopWork();
    fail(tr("Cannot write the package: %1").arg(error));
    return;
  }
  tries_ = 0;
  const qint64 have = part_.size();
  if (speedClock_.elapsed() >= 1000) {
    const double now = (have - speedBytes_) * 1000.0 / speedClock_.elapsed();
    speed_ = speed_ > 0 ? speed_ * 0.7 + now * 0.3 : now;
    speedBytes_ = have;
    speedClock_.restart();
    QString detail = total_ > 0 ? tr("%1 of %2").arg(amount(have), amount(total_)) : amount(have);
    if (speed_ > 0) {
      detail += tr(", %1 each second").arg(amount(static_cast<qint64>(speed_)));
      if (total_ > have) {
        const qint64 seconds = static_cast<qint64>((total_ - have) / speed_);
        detail += seconds >= 3600 ? tr(", about %1 h %2 min left").arg(seconds / 3600).arg(seconds % 3600 / 60)
                                  : tr(", about %1 min left").arg(seconds / 60 + 1);
      }
    }
    detail_->setText(detail);
    if (total_ > 0) bar_->setValue(static_cast<int>(have * 1000 / total_));
  }
}

void SetupAssistant::downloadEnded() {
  QString problem;
  if (reply_) {
    received();
    if (!reply_) return;  // a write failed
    const int status = reply_->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    if (reply_->error() != QNetworkReply::NoError) problem = reply_->errorString();
    else if (status != 200 && status != 206) problem = tr("The server answered with the status %1.").arg(status);
    reply_->deleteLater();
    reply_ = nullptr;
  }
  part_.flush();
  const qint64 have = part_.size();
  part_.close();
  if (problem.isEmpty() && total_ > 0 && have != total_)
    problem = tr("The download ended after %1 of %2.").arg(amount(have), amount(total_));
  if (!problem.isEmpty()) {
    // The connection can break in a download of some hours. The next try continues.
    if (++tries_ < kMostTries) {
      say(tr("Downloading the installer package"), tr("%1 The download continues in 5 seconds.").arg(problem));
      QTimer::singleShot(5000, this, [this] {
        if (working_ && !reply_) download();
      });
      return;
    }
    fail(tr("%1 The part of the package stays, and the next try continues after it.").arg(problem));
    return;
  }
  QFile::remove(package());
  if (!QFile::rename(part_.fileName(), package())) {
    fail(tr("Cannot rename %1.").arg(QDir::toNativeSeparators(part_.fileName())));
    return;
  }
  prepare();
}

// fwprep makes the root under a second name, so that a root with the final name is always
// complete. The assistant made a folder with the second name itself, so it can remove it.
void SetupAssistant::prepare() {
  QTemporaryDir temp(folder() + "/.tuxintosh-XXXXXX");
  if (!temp.isValid()) { fail(temp.errorString()); return; }
  temp.setAutoRemove(false);
  stage_ = temp.path();
  const QString part = stage_ + "/root.part";
  const QDir project(source_.project);
  const QString python = QStringLiteral("/usr/bin/python3");
  const QString bundle = project.filePath("graphics/guest/reims-graphics.bundle");
  if (drivers_->isChecked() && !QFileInfo::exists(bundle + "/Contents/MacOS/reims-graphics"))
    tasks_.append({tr("Downloading and verifying graphics"), python, {"-IB", project.filePath("graphics/guest/extract_guest.py")}});
  tasks_.append({tr("Preparing macOS"), source_.fwprep, {"intel", "-root", part, "-session", source_.session, package()}});
  if (drivers_->isChecked()) {
    tasks_.append({tr("Installing graphics"), source_.fwprep, {"metal", "-root", part, "-bundle", bundle}});
    tasks_.append({tr("Installing audio"), source_.fwprep, {"audio", "-root", part, "-driver",
                   project.filePath("build/guest-audio-mac/ApfelkernAudio.driver")}});
  }
  if (integration_->isChecked())
    tasks_.append({tr("Installing Linux integration"), python, {"-IB", project.filePath("desktop/guest/install.py"),
                   "--root", part, "--driver", project.filePath("build/metal/driver")}});
  nextTool();
}

void SetupAssistant::nextTool() {
  const auto& task = tasks_.first();
  bar_->setRange(0, 0);
  say(task.title, QString());
  output_->appendPlainText(task.title);
  toolStep_.clear();
  toolLine_.clear();
  toolErrors_.clear();
  tool_ = new QProcess(this);
  // The launcher already owns the live boot lock. This unique, unpublished
  // root has its own state directory and installer lock until the rename.
  auto env = QProcessEnvironment::systemEnvironment();
  env.insert("XDG_STATE_HOME", stage_);
  tool_->setProcessEnvironment(env);
  connect(tool_, &QProcess::readyReadStandardOutput, this, &SetupAssistant::toolOutput);
  connect(tool_, &QProcess::readyReadStandardError, this, [this] {
    const QString text = QString::fromLocal8Bit(tool_->readAllStandardError());
    toolErrors_ = (toolErrors_ + text).right(2000);
    output_->appendPlainText(text.trimmed());
  });
  connect(tool_, &QProcess::finished, this, &SetupAssistant::toolEnded);
  connect(tool_, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
    if (error != QProcess::FailedToStart) return;
    tool_->deleteLater();
    tool_ = nullptr;
    const QString message = tr("Cannot start %1.").arg(tasks_.first().program);
    discardStage();
    fail(message);
  });
  tool_->start(task.program, task.args);
}

// fwprep writes "step NAME" at the start of a step and "progress A B" in it: bytes and
// files while it unpacks the system, done and all for the libraries.
void SetupAssistant::toolOutput() {
  toolLine_ += tool_->readAllStandardOutput();
  for (int end; (end = toolLine_.indexOf('\n')) >= 0;) {
    const QString line = QString::fromLocal8Bit(toolLine_.left(end)).trimmed();
    toolLine_.remove(0, end + 1);
    const QStringList words = line.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    if (words.size() == 2 && words[0] == QLatin1String("step")) {
      toolStep_ = words[1];
      bar_->setRange(0, 0);
      say(stepText(toolStep_), QString());
      output_->appendPlainText(stepText(toolStep_));
    } else if (words.size() == 3 && words[0] == QLatin1String("progress")) {
      const qint64 a = words[1].toLongLong(), b = words[2].toLongLong();
      if (toolStep_ == QLatin1String("system")) {
        detail_->setText(tr("%1 in %2 files").arg(amount(a)).arg(b));
      } else if (b > 0) {
        bar_->setRange(0, static_cast<int>(b));
        bar_->setValue(static_cast<int>(a));
      }
    } else if (!line.isEmpty()) {
      output_->appendPlainText(line);
    }
  }
}

void SetupAssistant::toolEnded(int status, QProcess::ExitStatus how) {
  tool_->deleteLater();
  tool_ = nullptr;
  const Task task = tasks_.takeFirst();
  if (how != QProcess::NormalExit || status != 0) {
    const QString reason = toolErrors_.trimmed().isEmpty() ? tr("Process failed.") : toolErrors_.trimmed();
    discardStage();
    fail(tr("%1 failed. %2").arg(task.title, reason));
    return;
  }
  if (!tasks_.isEmpty()) { nextTool(); return; }
  const QString root = folder() + QStringLiteral("/root");
  if (!QDir().rename(stage_ + "/root.part", root)) {
    discardStage();
    fail(tr("Cannot publish %1.").arg(QDir::toNativeSeparators(root)));
    return;
  }
  discardStage();
  root_ = root;
  working_ = false;
  done_ = true;
  bar_->setRange(0, 1);
  bar_->setValue(1);
  say(tr("The system is ready"), QDir::toNativeSeparators(root));
  static_cast<WorkPage*>(page(kWork))->changed();
  next();
}
