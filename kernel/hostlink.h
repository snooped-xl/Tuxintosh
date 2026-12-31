// SPDX-License-Identifier: GPL-3.0-or-later

// The host's end of the device's panel. The phone has a display and a touch sensor wired
// to the SoC; here both end at a TCP socket on the loopback interface, where host programs
// (the Android app showing the screen, a tool beside it) take the frames the framebuffer
// presents and send the touches the digitizer reports.
//
// Server to client, 16-byte headers:
//   a frame: u32 'IDFB', u32 width, u32 height, u32 sequence, then width * height * 4
//     bytes of RGBA (sent when the picture is not the one sent last);
//   the panel's power: u32 'IDPW', u32 on, u32 refresh rate, u32 capability (off: the screen is dark
//     whatever the last frame was; the rate, in Hz, is how often iOS draws at most, which
//     is what the client's screen should refresh at: 0 from a server that does not say);
//   a motion sensor's rate: u32 'IDSR', u32 sensor (1 accelerometer, 2 gyro, 3 magnetometer,
//     4 device motion, 5 orientation), u32 microseconds between the samples iOS wants of it,
//     0: none (sensor off), u32 0. Sent when it changes and, for the sensors that are on, to
//     a client that connects.
// Client to server, 20 bytes each but 'IDDM':
//   a touch change: u32 'IDTC', u32 finger, u32 phase (0 down, 1 move, 2 up, 3 cancel), f32 x,
//     f32 y (0..1 across the panel, origin top left);
//   when the touch changes and sensor samples that follow happened: u32 'IDTM', u64
//     nanoseconds of the host's monotonic clock (CLOCK_MONOTONIC, which Android's input
//     events are stamped with), u64 0. A screen gives a frame's samples all at once:
//     without their times iOS sees them bunched, and a finger's speed is taken from the
//     times. 0, and a client that never says: each happened when it arrived;
//   a button change: u32 'IDKY', u32 HID usage page, u32 usage, u32 down, u32 0;
//   a wheel's turn: u32 'IDCR', f32 how far (a watch's Digital Crown: positive scrolls
//     down), optional f32 horizontal turn, then zeros;
//   a motion sensor's sample: u32 'IDSN', u32 sensor (as 'IDSR'), f32 x, f32 y, f32 z, in
//     iOS's terms: the device's axes (x to the right, y to the top of the screen, z out of
//     it), and g (the phone lying face up reads z -1), radians a second (counterclockwise
//     about the axis seen from its end), microtesla. Orientation: x is which way up the phone
//     is held, as UIDeviceOrientation numbers it (1 portrait, 2 upside down, 3 landscape with
//     the top to the left, 4 to the right, 5 face up, 6 face down), sent when it changes;
//   a device motion sample, 48 bytes: u32 'IDDM', f32 attitude (a quaternion x, y, z, w, from
//     a reference frame with z vertical to the device's axes), f32 rotation rate x, y, z
//     (radians a second, without the gyro's bias), f32 user acceleration x, y, z (g, without
//     gravity, as the accelerometer's), u32 0;
//   which pictures it takes: u32 'IDNP', u32 1, then zeros: none that the GPU's host shows
//     itself (the display link, kernel/display_link.h), which the app that shows those has
//     no use for. With u32 0, every picture again.
// Tuxintosh: capability is 0 or 'IDBX'. See link/panel_link.h for the opt-in BGRX rectangles.
// All little-endian. The process whose framebuffer or digitizer client comes first
// (backboardd) serves the socket.
//
// Tuxintosh: --speaker-socket selects a private Unix socket. Without it the
// speaker uses loopback on the port after the panel's. The audio driver in
// the guest (guest/audio) writes what the audio server mixes for the built-in speaker to
// /dev/idroid-audio: 16 bytes that say what the samples are (u32 'IDAU', u32 sample rate,
// u32 channels, u32 bits per sample), then interleaved PCM, one write per IO cycle while
// there is sound. Intel uses 32-bit floats, earlier builds use signed PCM16.
// The process that opens the device serves the socket: a client
// gets the 16 bytes, then the samples as they are played. One that does not keep up loses
// whole cycles, never part of one.
//
// The battery's fuel gauge uses a Unix socket in the Android app's private directory.
// The host's battery (Android's BatteryManager) is the phone's. The client writes one 40-byte
// record whenever it changes: u32 'IDBT', then i32 each: percent, BatteryManager status,
// plugged (BatteryManager.BATTERY_PLUGGED_* bits), present, temperature (0.1 degrees
// Celsius), millivolts, milliamps (into the battery: negative while it discharges), the
// charge left in mAh and the charge cycles (-1 each: not known). The first process (launchd)
// serves it from the start: a process reads whether there is a battery once (MobileGestalt's
// gas-gauge-battery, from BatteryInstalled), so the first reading must come before them.
//
// The camera LED torch uses a second Unix socket in the Android app's private directory
// (--torch-socket, served from the first process). Client (Android's TorchLink) to server,
// 16-byte status records: u32 'IDTS', u32 flags (bit 0 available, bit 1 on, bit 2 has flash,
// bit 3 capability reported, bit 4 bridge enabled),
// u32 max strength (API 33+ FLASH_INFO_STRENGTH_MAXIMUM_LEVEL, 1 if on/off only, 0 if no
// flash), f32 level (0..1). Server to client, 12-byte request records: u32 'IDTR', u32 op
// (0: explicit off, 1: on, 2: release if still owned by iDroid), f32 level (0..1). All
// little-endian; peer UID checked with SO_PEERCRED. Guest processes open /dev/idroid-torch
// (kernel/torch.h) to read status and write requests (op 0 or 1).
#pragma once
#include <cstddef>
#include <cstdint>
// Tuxintosh: shared panel timing bounds.
#include "../link/panel_link.h"

namespace idroid::hostlink {

inline constexpr int kDefaultPort = 27042;
extern bool g_dual_panel;  // TUX_DUAL_DISPLAY=1, read once in the dedicated session.
extern bool g_unpaced;  // Tuxintosh: no artificial wait in the native panel or display pipe.
extern bool g_early_readback;
extern bool g_prepare_scanout;
extern int g_port;        // --panel-port; 0: no socket
extern int g_refresh_hz;  // --refresh: the panel's refresh rate

// The motion sensors, by their number in 'IDSR' and 'IDSN'.
enum Sensor : int { kAccelerometer = 1, kGyro = 2, kMagnetometer = 3, kDeviceMotion = 4, kOrientation = 5 };
inline constexpr int kSensors = 5;

struct Input {
  enum Kind : uint32_t { kTouch, kKey, kDisconnected, kWheel, kSensor, kDeviceMotion, kPointer } kind;
  int source;  // panel connection that owns the contact until lift or disconnect
  // Tuxintosh: pointer (a mouse of the host): x, y across the picture (0..1), a: the buttons that are
  // down (1 left, 2 right, 4 middle). With b = 1, x and y are signed relative counts. With b = 2 they already include host acceleration.
  uint32_t a, b;  // touch: finger, phase; key: usage page << 16 | usage, down; sensor: Sensor
  float x, y, z;  // touch: x, y; wheel: x, y in scroll units; sensor: x, y, z
  float motion[10];  // device motion: attitude x, y, z, w, rotation rate, user acceleration
  uint64_t time_ns;  // touch, sensor, device motion: when, on the host's monotonic clock (0: now)
};
using InputSink = void (*)(const Input&);

// Starts serving (once per process). Input goes to the sink, on the link's thread.
void start();
void set_input_sink(InputSink sink);

// Serves the battery link from the first process, which lives as long as the system: the
// gauge has its first reading before the processes that read it start. Readings go to
// kernel/battery.h.
bool serve_battery(const char* path);
void battery_before_fork();
void battery_after_fork(bool child);

// Serves the torch link from the first process. Status goes to and requests come from
// kernel/torch.h.
bool serve_torch(const char* path);
void torch_before_fork();
void torch_after_fork(bool child);

// Internal poll-loop state for the torch link (exposed for host unit testing).
struct TorchSession {
  int ls = -1;
  int wake = -1;
  uint32_t uid = 0;
  int32_t self_host_pid = 0;
  int client = -1;
  int owner_pidfd = -1;
  int32_t watched_pid = 0;
  uint8_t rec[16] = {};
  size_t have = 0;
  uint32_t sent_cmd_gen = 0;

  void clear_owner_watch();
  bool sync_owner_watch(uint32_t op, int32_t owner_pid);
  void drop_client();
  void send_desired();
  bool handle_poll(short ls_revents, short wake_revents, short client_revents, short owner_revents,
                   int polled_client, int polled_owner_pidfd, int32_t polled_owner_pid);
  void shutdown();
};

// The panel is switched on or off (it starts on).
void power(bool on);

// How often iOS wants a motion sensor's samples (microseconds between them, 0: none).
void sensor_interval(Sensor sensor, uint32_t us);

// The picture: what the framebuffer shows now, BGRA8 or RGBA16F rows. The link
// reads it between lock and unlock (lock: false if there is none), when it is told the
// picture changed and has a client to send it to: at most kMaxFps times a second, and
// not at all if what it reads is what it sent last.
struct Picture {
  const uint8_t* pixels;
  uint32_t width, height;
  uint64_t bytes_per_row;
  bool rgba16f;
};

#ifdef __x86_64__
// A successful take hands the primary panel one owned descriptor. Closing
// the descriptor does not release the GPU slot. Only the matching consumer
// completion can retire it. A disconnected consumer's slots stay retired.
struct GpuFrame {
  int fd = -1;
  uint32_t slot = 0, width = 0, height = 0;
  uint64_t size = 0, offset = 0, serial = 0;
};
void set_gpu_panel(bool enabled);
bool take_gpu_frame(GpuFrame* out);
void release_gpu_slot(uint32_t slot);
#endif
// Tuxintosh: the framebuffer and the native panel client follow --refresh.
#ifdef __x86_64__
inline constexpr int kMaxFps = kPanelMaxHz;
#else
inline constexpr int kMaxFps = kPanelLegacyFps;
#endif
inline int panelRefreshHz() {
  return g_refresh_hz >= kPanelMinHz && g_refresh_hz <= kPanelMaxHz ? g_refresh_hz : kPanelDefaultHz;
}
inline int panelSendHz(bool native) {
  const int limit = native ? kMaxFps : kPanelLegacyFps;
  const int hz = panelRefreshHz();
  return hz < limit ? hz : limit;
}

// Tuxintosh: each poller and sender has its own clock. Carry the fractional ns
// so that 72 ticks take exactly one second. Resume immediately after idle time
// without trying to catch up on frames that the client never saw.
class PanelPacer {
 public:
  uint64_t deadline(uint64_t now, int hz) {
    constexpr uint64_t second = 1000000000;
    if (hz != hz_ || (now > next_ && now - next_ >= second / (2 * hz))) {
      hz_ = hz;
      next_ = now;
      remainder_ = 0;
    }
    const uint64_t due = next_;
    const uint64_t step = second + remainder_;
    next_ += step / hz;
    remainder_ = step % hz;
    return due;
  }
  void wait(int hz);

 private:
  int hz_ = 0;
  uint64_t next_ = 0, remainder_ = 0;
};

// One readback dispatch batch per head per virtual refresh. A transaction that
// arrives between ticks may start immediately, but it uses that interval's
// slot. No accumulated credits after idle, and no sliding-deadline drift.
struct PanelReadbackSlot {
  uint64_t last = 0;
  int rate = 0;
  static uint64_t index(uint64_t now, int hz) {
    constexpr uint64_t second = 1000000000;
    return now / second * hz + now % second * hz / second;
  }
  bool available(uint64_t now, int hz) const {
    return rate != hz || last != index(now, hz);
  }
  // A flip can reach the pipe before its GPU writes reach the host.
  // Allow one eighth of a refresh (up to 1 ms) for submission during
  // continuous updates. After idle, wait for VBL and allow at least half
  // a refresh (up to 3 ms) even if the flip arrives just before VBL.
  // The reader still synchronizes with the GPU before publishing.
  uint64_t earlyReadAt(uint64_t now, uint64_t due, int hz) const {
    if (rate == hz && last + 1 == index(due - 1, hz)) {
      const uint64_t eighth = 1000000000ull / (8 * hz);
      return now + (eighth < 1000000 ? eighth : 1000000);
    }
    const uint64_t half = 1000000000ull / (2 * hz);
    const uint64_t idle = now + (half < 3000000 ? half : 3000000);
    return idle > due ? idle : due;
  }
  void take(uint64_t now, int hz) {
    last = index(now, hz);
    rate = hz;
  }
};

// Tuxintosh: one-shot Intel VBL requests share the guest's absolute clock.
// In benchmark mode a transaction can wake the worker early. Keep the original
// deadline across those wakes so continuous submissions cannot starve the VBL.
struct PanelVBlank {
  // Overlap part of the transfer with the end of the current refresh.
  // Leave most of the interval to render, even at very high refresh rates.
  static uint64_t prepareAt(uint64_t deadline, int hz) {
    const uint64_t third = 1000000000ull / (3 * hz);
    const uint64_t lead = third < 4200000 ? third : 4200000;
    return deadline > lead ? deadline - lead : 0;
  }

  uint64_t due = 0, next = 0;
  int rate = 0;

  void schedule(uint64_t now, int hz, bool unpaced, bool requested) {
    if (unpaced && !requested) {
      *this = {};
      return;
    }
    if (due && rate == hz && now < next) return;
    constexpr uint64_t second = 1000000000;
    const uint64_t phase = now % second;
    // If a readback ran past multiple ticks, report the latest elapsed tick.
    const bool late = due && rate == hz;
    const uint64_t tick = phase * hz / second + (late ? 0 : 1);
    due = now - phase + (tick * second + hz - 1) / hz;
    next = now - phase + ((tick + 1) * second + hz - 1) / hz;
    rate = hz;
  }
};
void set_scanout(bool (*lock)(Picture*, unsigned), void (*unlock)(), unsigned head = 0);
// The picture changed. `shown_by_host`: the GPU's host shows this one itself, so only a client
// that takes those too reads it.
// An early Intel flip has already used this head's readback slot.
void changed(bool shown_by_host = false, unsigned head = 0, bool early_flip = false);

// Opens the speaker (kAudioDevice in devfs): the descriptor the guest writes to, with
// O_CLOEXEC if asked. Writes never wait. -1 with errno on failure.
inline constexpr char kAudioDevice[] = "/dev/idroid-audio";
bool set_speaker_socket(const char* path);  // Tuxintosh: absolute host path, before startup
int audio_open(bool cloexec);

// The speaker's volume, from the driver in the guest to the app that plays its sound:
// /dev/idroid-volume, 8-byte records, u32 'IDVL' and f32 (0..1), one when iOS's volume
// changes. The app reads them from a socket beside the root (g_volume_socket).
inline constexpr char kVolumeDevice[] = "/dev/idroid-volume";
inline constexpr uint32_t kVolumeMagic = 0x4C564449;  // 'IDVL'
extern const char* g_volume_socket;
int volume_open(bool cloexec);
void volume_before_fork();
void volume_after_fork(bool child);

}  // namespace idroid::hostlink
