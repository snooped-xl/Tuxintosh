// SPDX-License-Identifier: GPL-3.0-or-later
// c++ -std=c++20 -O2 -pthread -ffunction-sections -fdata-sections -Wl,--gc-sections tests/intel_speaker.cpp -o build/host/check-speaker
// Host only: synthetic records, private test sockets, no player or audio device.
#if defined(__GNUC__) && !defined(__clang__)
using __fp16 = _Float16;  // Host GCC spelling of the unused panel format.
#endif
#include "../kernel/hostlink.cpp"
#include <cassert>
#include <dirent.h>
#include <thread>

namespace {
std::atomic<unsigned> warnings{}, listeners{}, formats{};
}
namespace idroid {
uint32_t g_log_mask = 0;
void logf(const char* fmt, ...) {
  if (strstr(fmt, "private socket unavailable")) ++warnings;
  if (strstr(fmt, "audio link on private Unix socket")) ++listeners;
  if (strstr(fmt, "speaker:")) ++formats;
}
}

using namespace idroid::hostlink;
static void wait_for(std::atomic<unsigned>& n, unsigned expected) {
  for (int i = 0; i < 500 && n.load() < expected; ++i) usleep(10000);
  assert(n.load() == expected);
}

static int open_count() {
  DIR* dir = opendir("/proc/self/fd");
  assert(dir);
  int count = 0;
  while (readdir(dir)) ++count;
  closedir(dir);
  return count;
}

struct MockHAL {
  int device[2];
  uint32_t format[4]{kAudioMagic, 48000, 2, 32};
  std::thread thread;
  explicit MockHAL(unsigned bits = 32) {
    format[3] = bits;
    assert(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, device));
    thread = std::thread(audio_main, reinterpret_cast<void*>(static_cast<intptr_t>(device[0])));
    assert(write(device[1], format, sizeof format) == sizeof format);
  }
  int connect_player() const {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(fd >= 0 && !connect(fd, reinterpret_cast<sockaddr*>(&g_speaker_address), sizeof g_speaker_address));
    uint32_t received[4]{};
    assert(recv(fd, received, sizeof received, MSG_WAITALL) == sizeof received);
    assert(!memcmp(received, format, sizeof format));
    return fd;
  }
  void check_packet(int client) const {
    uint64_t marker = 0x123456789abcdefULL, got = 0;
    assert(write(device[1], &marker, sizeof marker) == sizeof marker);
    assert(recv(client, &got, sizeof got, MSG_WAITALL) == sizeof got && got == marker);
  }
  void stop() {
    close(device[1]);
    thread.join();
  }
};

int main() {
  alarm(15);
  // A short absolute path works even when the workspace path exceeds sun_path.
  char tmp[] = "/proc/self/cwd/build/host/speaker-XXXXXX";
  assert(mkdtemp(tmp));
  std::string name = std::string(tmp) + "/speaker";
  assert(set_speaker_socket(name.c_str()));
  const char* path = name.c_str();
  int dir = open(tmp, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  assert(dir >= 0);
  const int baseline = open_count();

  // During an overlap the new HAL must neither steal the endpoint nor
  // lose the header while discarding old cycles. Its format differs.
  MockHAL first(16);
  wait_for(listeners, 1);
  int client = first.connect_player();
  first.check_packet(client);
  MockHAL second;
  wait_for(warnings, 1);
  wait_for(formats, 2);
  for (int i = 0; i < 45; ++i) {
    uint64_t discarded = 0;
    assert(write(second.device[1], &discarded, sizeof discarded) == sizeof discarded);
    usleep(4000);
  }
  assert(listeners == 1 && warnings == 1);
  first.check_packet(client);
  first.stop();
  close(client);
  wait_for(listeners, 2);  // no new cycles to wake poll
  for (int i = 0; i < 2; ++i) {
    int player = second.connect_player();
    second.check_packet(player);
    close(player);
  }
  struct stat st{};
  assert(!lstat(path, &st) && S_ISSOCK(st.st_mode) && (st.st_mode & 0777) == 0600);
  // A file which replaced our node must survive listener teardown.
  assert(!unlink(path));
  int file = open(path, O_CREAT | O_EXCL | O_CLOEXEC | O_WRONLY, 0600);
  assert(file >= 0);
  close(file);
  second.stop();
  assert(!lstat(path, &st) && S_ISREG(st.st_mode) && open_count() == baseline);

  // A failed bind must release the directory lock and the candidate FD
  // between attempts. Neither the file nor a symlink may be removed.
  MockHAL waiting;
  wait_for(warnings, 2);
  wait_for(formats, 3);
  assert(!flock(dir, LOCK_EX | LOCK_NB) && open_count() == baseline + 2);
  assert(!lstat(path, &st) && S_ISREG(st.st_mode) && !unlink(path));
  assert(!symlink("other", path));
  assert(!flock(dir, LOCK_UN));
  usleep(180000);
  assert(!lstat(path, &st) && S_ISLNK(st.st_mode) && !unlink(path));
  // A previously closed listener's stale socket may be replaced.
  int stale = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  assert(stale >= 0 && !bind(stale, reinterpret_cast<sockaddr*>(&g_speaker_address), sizeof g_speaker_address));
  close(stale);
  wait_for(listeners, 3);
  int player = waiting.connect_player();
  waiting.check_packet(player);
  close(player);
  waiting.stop();
  assert(lstat(path, &st) == -1 && errno == ENOENT && open_count() == baseline);

  // Device closure must wake a blocked retry without a client. A directory
  // with group access is not a private endpoint even if the file is absent.
  assert(!fchmod(dir, 0750));
  MockHAL denied;
  wait_for(warnings, 3);
  wait_for(formats, 4);
  denied.stop();
  assert(listeners == 3 && lstat(path, &st) == -1 && errno == ENOENT);
  assert(open_count() == baseline && !flock(dir, LOCK_EX | LOCK_NB));
  close(dir);
  assert(!rmdir(tmp));
  puts("Speaker overlap, idle rebind, client reconnect, private paths and cleanup passed");
}
