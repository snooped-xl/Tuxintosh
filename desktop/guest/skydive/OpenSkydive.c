// SPDX-License-Identifier: GPL-3.0-or-later
// Ask the installed Mac client to arrange the companion launch. It handles
// sign-in, bundle refresh, permission prompts and the settings connection.
#include <stdio.h>
#include <unistd.h>

int main(void) {
  execl("/usr/bin/open", "open", "-a", "/Applications/ChatGPT.app", "codex://skydive", (char *)0);
  perror("Open Skydive");
  return 1;
}
