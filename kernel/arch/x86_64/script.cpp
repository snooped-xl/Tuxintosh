// SPDX-License-Identifier: GPL-3.0-or-later
// Apfelkern: exec of a script, a text file that starts with "#!".
//
// XNU starts the interpreter that the first line names, and gives it the words of the line,
// the path of the script and the arguments of the caller. iDroid has no such path: a shell
// reads the line itself after ENOEXEC, so scripts that a shell starts work without it. A
// program that starts a script with posix_spawn needs the kernel. The installer of macOS
// does that with the preinstall and postinstall scripts of a package.
//
// The behavior is that of execve(2) of macOS: the line ends at the first newline, blanks
// separate the words, and the line has at most 512 bytes. This is new code.
#include "script.h"

#include <fcntl.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>

namespace apfelkern {
namespace {
constexpr int kENOEXEC = 8;  // Darwin and Linux have the same number
}

int read_script_line(const char* host_path, ScriptLine* out) {
  int fd = open(host_path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return 0;  // the caller made sure that the file can be run
  char buf[sizeof out->text + 2];
  ssize_t n = pread(fd, buf, sizeof buf, 0);
  close(fd);
  if (n < 2 || buf[0] != '#' || buf[1] != '!') return 0;
  const char* end = static_cast<const char*>(memchr(buf + 2, '\n', static_cast<size_t>(n) - 2));
  if (!end) {
    if (static_cast<size_t>(n) == sizeof buf) return kENOEXEC;  // the line is too long
    end = buf + n;
  }
  size_t len = static_cast<size_t>(end - (buf + 2));
  memcpy(out->text, buf + 2, len);
  out->text[len] = 0;
  out->nwords = 0;
  char* p = out->text;
  while (true) {
    while (*p == ' ' || *p == '\t' || *p == '\r') *p++ = 0;
    if (!*p) break;
    if (out->nwords == ScriptLine::kMaxWords) return kENOEXEC;
    out->word[out->nwords++] = p;
    while (*p && *p != ' ' && *p != '\t' && *p != '\r') ++p;
  }
  return out->nwords ? 1 : kENOEXEC;
}

char** script_argv(char** argv, const ScriptLine& line, const char* script_path) {
  int argc = 0;
  while (argv && argv[argc]) ++argc;
  const int rest = argc > 1 ? argc - 1 : 0;
  char** r = static_cast<char**>(calloc(static_cast<size_t>(line.nwords + 1 + rest + 1), sizeof(char*)));
  int k = 0;
  for (int i = 0; i < line.nwords; ++i) r[k++] = strdup(line.word[i]);
  r[k++] = strdup(script_path);
  for (int i = 1; i < argc; ++i) r[k++] = argv[i];
  if (argc > 0) free(argv[0]);
  free(argv);
  return r;
}
}  // namespace apfelkern
