// SPDX-License-Identifier: GPL-3.0-or-later

// Linux client for the speaker in kernel/hostlink.cpp. PA_STREAM_PLAYBACK
// goes to the user's default PulseAudio or PipeWire-Pulse output.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <pulse/error.h>
#include <pulse/simple.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static void play(int fd) {
  const uint32_t expected[] = {0x55414449, 48000, 2};  // IDAU
  uint32_t format[4];
  if (recv(fd, format, sizeof format, MSG_WAITALL) != sizeof format ||
      memcmp(format, expected, sizeof expected) || (format[3] != 16 && format[3] != 32)) return;

  // The Intel HAL uses native float32. Keep compatibility with earlier PCM16 builds.
  const uint32_t frame = 2 * format[3] / 8;
  const pa_sample_spec spec = {format[3] == 32 ? PA_SAMPLE_FLOAT32LE : PA_SAMPLE_S16LE, 48000, 2};
  // 50 ms target buffer. Prebuffer just one frame so short UI sounds play.
  const pa_buffer_attr attr = {4800 * frame, 2400 * frame, frame, 240 * frame, UINT32_MAX};
  pa_simple* stream = NULL;
  unsigned char pcm[4096];
  size_t tail = 0;
  struct pollfd p = {fd, POLLIN, 0};
  int err = 0;
  fprintf(stderr, "Apfelkern audio connected (48 kHz, stereo, %s)\n",
          format[3] == 32 ? "float32" : "PCM16");
  for (;;) {
    int n = poll(&p, 1, stream ? 2000 : -1);
    if (n < 0 && errno == EINTR) continue;
    if (n < 0) break;
    if (!n) {
      pa_simple_free(stream);
      stream = NULL;
      continue;
    }
    ssize_t count = recv(fd, pcm + tail, sizeof pcm - tail, 0);
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0) break;
    size_t bytes = tail + (size_t)count;
    tail = bytes % frame;
    bytes -= tail;
    if (!bytes) continue;
    if (!stream) {
      // Idle HAL cycles must not keep a host device awake.
      size_t i = 0;
      while (i < bytes && !pcm[i]) ++i;
      if (i == bytes) {
        memmove(pcm, pcm + bytes, tail);
        continue;
      }
      stream = pa_simple_new(NULL, "Apfelkern", PA_STREAM_PLAYBACK, NULL,
                             "macOS", &spec, NULL, &attr, &err);
      if (!stream) {
        fprintf(stderr, "Apfelkern audio output failed: %s\n", pa_strerror(err));
        sleep(2);
        break;
      }
      fprintf(stderr, "Apfelkern audio playback started\n");
    }
    if (pa_simple_write(stream, pcm, bytes, &err) < 0) {
      fprintf(stderr, "Apfelkern audio write failed: %s\n", pa_strerror(err));
      break;
    }
    memmove(pcm, pcm + bytes, tail);
  }
  if (stream) pa_simple_free(stream);
}

static int same_user(int fd) {
  struct ucred peer;
  socklen_t size = sizeof peer;
  return getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) == 0 &&
         size == sizeof peer && peer.uid == getuid();
}

int main(int argc, char** argv) {
  const char* path = argc == 2 && argv[1][0] == '/' ? argv[1] : NULL;
  struct sockaddr_un local = {.sun_family = AF_UNIX};
  char* end = NULL;
  long port = argc == 2 && !path ? strtol(argv[1], &end, 10) : 27042;
  if (argc > 2 || (path && (strlen(path) >= sizeof local.sun_path || !strrchr(path, '/')[1])) ||
      (end && *end) || port < 1 || port >= 65535) {
    fprintf(stderr, "usage: apfelkern-audio [/absolute/speaker.sock | panel-port]\n");
    return 2;
  }
  if (path) memcpy(local.sun_path, path, strlen(path) + 1);
  pid_t parent = getppid();
  if (prctl(PR_SET_PDEATHSIG, SIGTERM) || parent <= 1 || getppid() != parent) return 1;
  const struct sockaddr_in addr = {.sin_family = AF_INET,
      .sin_addr.s_addr = htonl(INADDR_LOOPBACK), .sin_port = htons((uint16_t)(port + 1))};
  const struct sockaddr* target = path ? (const struct sockaddr*)&local : (const struct sockaddr*)&addr;
  socklen_t size = path ? sizeof local : sizeof addr;
  for (;;) {
    int fd = socket(path ? AF_UNIX : AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return 1;
    if (!connect(fd, target, size) && (!path || same_user(fd))) play(fd);
    close(fd);
    usleep(400000);  // The HAL service starts after launchd and can restart independently.
  }
}
