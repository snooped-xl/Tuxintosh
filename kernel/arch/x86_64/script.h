// SPDX-License-Identifier: GPL-3.0-or-later
// Tuxintosh: exec of a script, a text file that starts with "#!".
#pragma once

#include <cstddef>

namespace tuxintosh {
// The first line of a script names its interpreter and can name arguments for it:
// "#!/usr/bin/perl -w". Line is that line of the host file after the "#!".
struct ScriptLine {
  static constexpr int kMaxWords = 8;
  char text[512];          // the words, each with a zero byte at its end
  const char* word[kMaxWords];  // word[0] is the guest path of the interpreter
  int nwords;
};

// Reads the first line of the file. Returns 0 if the file is not a script, 1 if `out` has
// the line, and a Darwin errno (ENOEXEC) for a script with no interpreter or with a line
// that is too long.
int read_script_line(const char* host_path, ScriptLine* out);

// The argument list of the interpreter: its words, the path of the script, then the
// arguments of the caller after the first one. `argv` is the list of the caller (strings
// from strdup, a null pointer at its end). The function frees the list and its first string
// and returns a new list of the same form. Allocation failure releases the whole
// input list and returns nullptr.
char** script_argv(char** argv, const ScriptLine& line, const char* script_path);
}  // namespace tuxintosh
