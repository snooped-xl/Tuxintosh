// SPDX-License-Identifier: GPL-3.0-or-later

// The configuration of the window: what the user chose in the configuration dialog. It is
// kept in the configuration file of the user (QSettings, ~/.config/Apfelkern/Apfelkern.conf). An
// option on the command line is for one run and is not kept.
#pragma once
#include <QString>
#include <QStringList>

struct Configuration {
  QString root;        // the prepared firmware root; empty: the default of the program
  QString panel;       // the size of the guest's screen, WxH; empty: the default
  int refresh = 0;     // the refresh rate of the guest's screen in Hz; 0: the default of ikernel
  QStringList log;     // the log categories of ikernel (--log)
  QString only;        // the guest programs that the trace covers (--only); empty: all
  bool clipboard = true;  // share the text of the clipboard with the guest
  QString share;       // a folder of the host that the guest has on its Desktop; empty: none

  static Configuration load();
  void save() const;
};

// The log categories of ikernel that the dialog offers, with what each one logs.
struct LogCategory {
  const char* name;
  const char* text;
};
extern const LogCategory kLogCategories[];
extern const int kLogCategoryCount;

// Whether a text is a screen size as ikernel takes it: WxH, each from 320 to 8192.
bool validPanel(const QString& panel);
