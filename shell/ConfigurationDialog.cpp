// SPDX-License-Identifier: GPL-3.0-or-later

#include "ConfigurationDialog.h"
#include "panel_link.h"

#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QVBoxLayout>

ConfigurationDialog::ConfigurationDialog(const Configuration& c, const QString& defaultRoot,
                                         const QString& defaultPanel, QWidget* parent)
    : QDialog(parent), defaultRoot_(defaultRoot) {
  setWindowTitle(tr("Configuration"));
  auto* all = new QVBoxLayout(this);

  auto* system = new QGroupBox(tr("System"), this);
  auto* systemForm = new QFormLayout(system);
  root_ = new QLineEdit(c.root, system);
  root_->setPlaceholderText(defaultRoot.isEmpty() ? tr("No root folder") : defaultRoot);
  root_->setMinimumWidth(360);
  auto* browse = new QPushButton(tr("Choose…"), system);
  auto* rootRow = new QHBoxLayout;
  rootRow->addWidget(root_, 1);
  rootRow->addWidget(browse);
  systemForm->addRow(tr("Root folder:"), rootRow);
  rootState_ = new QLabel(system);
  rootState_->setWordWrap(true);
  systemForm->addRow(QString(), rootState_);
  clipboard_ = new QCheckBox(tr("Share the text of the clipboard with the system"), system);
  clipboard_->setChecked(c.clipboard);
  systemForm->addRow(QString(), clipboard_);
  share_ = new QLineEdit(c.share, system);
  share_->setPlaceholderText(tr("No shared folder"));
  auto* shareBrowse = new QPushButton(tr("Choose…"), system);
  auto* shareRow = new QHBoxLayout;
  shareRow->addWidget(share_, 1);
  shareRow->addWidget(shareBrowse);
  systemForm->addRow(tr("Shared folder:"), shareRow);
  shareState_ = new QLabel(system);
  shareState_->setWordWrap(true);
  systemForm->addRow(QString(), shareState_);
  connect(shareBrowse, &QPushButton::clicked, this, [this] {
    const QString start = share_->text().isEmpty() ? QDir::homePath() : share_->text();
    const QString dir = QFileDialog::getExistingDirectory(this, tr("Shared folder"), start);
    if (!dir.isEmpty()) share_->setText(dir);
  });
  connect(share_, &QLineEdit::textChanged, this, &ConfigurationDialog::check);
  all->addWidget(system);

  auto* screen = new QGroupBox(tr("Screen"), this);
  auto* screenForm = new QFormLayout(screen);
  panel_ = new QComboBox(screen);
  panel_->setEditable(true);
  for (const char* size : {"1280x800", "1440x900", "1680x1050", "1920x1080", "1920x1200", "2560x1440"})
    panel_->addItem(QLatin1String(size));
  panel_->setCurrentText(c.panel.isEmpty() ? defaultPanel : c.panel);
  screenForm->addRow(tr("Size:"), panel_);
  refresh_ = new QSpinBox(screen);
  // The step before 10 Hz is the default, saved as zero in the configuration.
  refresh_->setRange(kPanelMinHz - 1, kPanelMaxHz);
  refresh_->setSpecialValueText(tr("Default (%1 Hz)").arg(kPanelDefaultHz));
  refresh_->setSuffix(tr(" Hz"));
  refresh_->setValue(c.refresh);
  screenForm->addRow(tr("Refresh rate:"), refresh_);
  all->addWidget(screen);

  auto* log = new QGroupBox(tr("Kernel log"), this);
  auto* logBox = new QVBoxLayout(log);
  for (int i = 0; i < kLogCategoryCount; ++i) {
    const QString name = QLatin1String(kLogCategories[i].name);
    auto* box = new QCheckBox(QStringLiteral("%1: %2").arg(name, QCoreApplication::translate("Configuration", kLogCategories[i].text)), log);
    box->setProperty("category", name);
    box->setChecked(c.log.contains(name));
    logBox->addWidget(box);
    log_ << box;
  }
  auto* onlyForm = new QFormLayout;
  only_ = new QLineEdit(c.only, log);
  only_->setPlaceholderText(tr("All programs"));
  onlyForm->addRow(tr("Only these programs:"), only_);
  logBox->addLayout(onlyForm);
  auto* onlyHelp = new QLabel(tr("Names with commas between them, for example: Finder,Dock"), log);
  logBox->addWidget(onlyHelp);
  all->addWidget(log);

  auto* note = new QLabel(tr("A change applies when the kernel starts the next time."), this);
  all->addWidget(note);
  auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
  ok_ = buttons->button(QDialogButtonBox::Ok);
  all->addWidget(buttons);

  connect(browse, &QPushButton::clicked, this, &ConfigurationDialog::browse);
  connect(root_, &QLineEdit::textChanged, this, &ConfigurationDialog::check);
  connect(panel_, &QComboBox::currentTextChanged, this, &ConfigurationDialog::check);
  connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
  connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
  check();
}

void ConfigurationDialog::browse() {
  const QString start = root_->text().isEmpty() ? defaultRoot_ : root_->text();
  const QString dir = QFileDialog::getExistingDirectory(this, tr("Root folder"), start);
  if (!dir.isEmpty()) root_->setText(dir);
}

// Says what the root folder is, and keeps OK off while the screen size has no valid form.
void ConfigurationDialog::check() {
  const QString root = root_->text().trimmed().isEmpty() ? defaultRoot_ : root_->text().trimmed();
  if (root.isEmpty())
    rootState_->setText(tr("No root folder is set. The kernel starts without a system."));
  else if (QFileInfo::exists(root + QStringLiteral("/sbin/launchd")))
    rootState_->setText(tr("This folder has a prepared system."));
  else
    rootState_->setText(tr("This folder has no prepared system (no /sbin/launchd)."));
  const QString share = share_->text().trimmed();
  if (share.isEmpty())
    shareState_->setText(tr("The system has no folder of this computer."));
  else if (!QFileInfo(share).isDir())
    shareState_->setText(tr("This folder does not exist. The system starts without a shared folder."));
  else
    shareState_->setText(tr("The system shows this folder as \"Shared\" on its Desktop. The programs of the system can "
                            "read, change and delete the files in it."));
  if (ok_) ok_->setEnabled(validPanel(panel_->currentText().trimmed()));
}

Configuration ConfigurationDialog::configuration() const {
  Configuration c;
  c.root = root_->text().trimmed();
  c.panel = panel_->currentText().trimmed();
  c.refresh = refresh_->value() < kPanelMinHz ? 0 : refresh_->value();
  for (const QCheckBox* box : log_)
    if (box->isChecked()) c.log << box->property("category").toString();
  c.only = only_->text().trimmed();
  c.clipboard = clipboard_->isChecked();
  c.share = share_->text().trimmed();
  return c;
}
