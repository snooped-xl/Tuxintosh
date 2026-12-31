// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Optional Linux host telemetry. No pixels, window names or input. One record
// per *newly painted* Qt swap, independent of the FPS overlay. A Qt swap is
// the end of our software path, not a physical display timestamp.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

class PanelTiming {
  static uint64_t now() {
    timespec t{};
    if (clock_gettime(CLOCK_MONOTONIC, &t)) return 0;
    return uint64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
  }

  struct Stages {
    uint64_t entry = 0, upload = 0, uploaded = 0, compose = 0;
    bool full = false, rotated = false;
  };

  struct Sink {
    int channel = -1, log = -1, stages = -1;
    size_t stageBytes = 16 * 1024 * 1024;
    sockaddr_un dest{};
    size_t remaining = 16 * 1024 * 1024;
    uint64_t sequence[2]{};

    static bool privateParent(const char* path) {
      if (!path || *path != '/') return false;
      const char* slash = strrchr(path, '/');
      struct stat st{};
      return slash != path && slash[1] && !lstat(std::string(path, slash).c_str(), &st)
          && S_ISDIR(st.st_mode) && st.st_uid == getuid() && !(st.st_mode & 0077);
    }

    Sink() {
      const auto* path = getenv("TUX_PANEL_TIMING_SOCKET");
      if (privateParent(path) && strlen(path) < sizeof dest.sun_path) {
        dest.sun_family = AF_UNIX;
        memcpy(dest.sun_path, path, strlen(path) + 1);
        channel = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
      }
      // Developer capture only. Never truncate an existing trace. The normal
      // feedback path is a best-effort datagram and does not touch a log.
      const auto* file = getenv("TUX_PANEL_TIMING_LOG");
      if (privateParent(file))
        log = open(file, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
      const auto* detail = getenv("TUX_PANEL_STAGES");
      if (log >= 0 && detail && !strcmp(detail, "1"))
        stages = open((std::string(file) + ".stages").c_str(),
                      O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    }
    ~Sink() {
      if (stages >= 0) close(stages);
      if (channel >= 0) close(channel);
      if (log >= 0) close(log);
    }

    // Wall timestamps of host calls only. GPU execution can overlap.
    void publishStages(bool head, const Stages& st) {
      if (stages < 0 || log < 0 || !st.entry) return;
      char line[192];
      const int n = snprintf(line, sizeof line, "S1 %d %llu %llu %llu %llu %llu %d %d\n",
          int(head), (unsigned long long)sequence[head], (unsigned long long)st.entry,
          (unsigned long long)st.upload, (unsigned long long)st.uploaded,
          (unsigned long long)st.compose, int(st.full), int(st.rotated));
      if (n <= 0 || size_t(n) >= sizeof line || size_t(n) > stageBytes ||
          write(stages, line, n) != n) {
        close(stages);
        stages = -1;
      } else {
        stageBytes -= n;
      }
    }

    void publish(bool head, uint64_t arrival, uint64_t painted, uint64_t swapped,
                 bool active, int width, int height) {
      char line[160];
      const int n = snprintf(line, sizeof line, "T1 %d %llu %llu %llu %d\n", int(head),
          (unsigned long long)++sequence[head], (unsigned long long)arrival,
          (unsigned long long)swapped, int(active));
      if (n <= 0 || size_t(n) >= sizeof line) return;
      if (channel >= 0)
        sendto(channel, line, n, MSG_DONTWAIT | MSG_NOSIGNAL,
               reinterpret_cast<const sockaddr*>(&dest), sizeof dest);
      if (log < 0) return;
      const int suffix = snprintf(line + n-1, sizeof line - n+1, " %llu %d %d\n",
                                  (unsigned long long)painted, width, height);
      const size_t size = n - 1 + suffix;
      if (suffix <= 0 || size >= sizeof line || size > remaining ||
          write(log, line, size) != ssize_t(size)) {
        close(log);
        log = -1;
      } else {
        remaining -= size;
      }
    }
  };

  static Sink* destination() {
    static Sink shared; // Accessed only from the GUI thread.
    return (shared.channel >= 0 || shared.log >= 0) ? &shared : nullptr;
  }

  Sink* sink_ = destination();
  uint64_t received_ = 0, pending_ = 0, painted_ = 0;
  int width_ = 0, height_ = 0;
  Stages drawing_, ready_;

 public:
  bool pending() const { return pending_ != 0; }
  bool staging() const { return sink_ && sink_->stages >= 0; }
  void beginPaint() {
    if (!received_ || !staging()) return;
    drawing_ = {};
    drawing_.entry = now();
  }
  void beginUpload() {
    if (received_ && staging()) drawing_.upload = now();
  }
  void endUpload(bool full, bool rotated) {
    if (!received_ || !staging()) return;
    drawing_.uploaded = now();
    drawing_.full = full;
    drawing_.rotated = rotated;
  }
  void composing() {
    if (pending_ && staging() && !ready_.compose) ready_.compose = now();
  }
  void clear() { received_ = pending_ = 0; }
  void received() { if (sink_) received_ = now(); }
  void painted(int width, int height) {
    if (!received_) return;
    pending_ = received_;
    received_ = 0;
    painted_ = now();
    if (staging()) ready_ = drawing_;
    width_ = width;
    height_ = height;
  }
  void swapped(bool head, bool active) {
    if (!pending_) return;
    sink_->publish(head, pending_, painted_, now(), active, width_, height_);
    if (staging()) sink_->publishStages(head, ready_);
    pending_ = 0;
  }
};
