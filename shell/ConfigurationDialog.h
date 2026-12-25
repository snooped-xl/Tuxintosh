// SPDX-License-Identifier: GPL-3.0-or-later

// The configuration dialog: the root folder, the screen of the guest, and the log of ikernel.
#pragma once
#include <QDialog>
#include <QList>

#include "Configuration.h"

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QSpinBox;

class ConfigurationDialog : public QDialog {
  Q_OBJECT
 public:
  // `defaultRoot` and `defaultPanel` are what the program uses for an empty value.
  ConfigurationDialog(const Configuration& configuration, const QString& defaultRoot, const QString& defaultPanel,
                      QWidget* parent = nullptr);
  Configuration configuration() const;

 private:
  void browse();
  void check();

  QString defaultRoot_;
  QLineEdit* root_;
  QLabel* rootState_;
  QComboBox* panel_;
  QSpinBox* refresh_;
  QList<QCheckBox*> log_;
  QLineEdit* only_;
  QCheckBox* clipboard_;
  QLineEdit* share_;
  QLabel* shareState_;
  QPushButton* ok_ = nullptr;
};
