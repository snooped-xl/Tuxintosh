// SPDX-License-Identifier: GPL-3.0-or-later

#include "image_signature.h"
#include "loader.h"
#include "identity.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <alloca.h>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

#include "commpage.h"
#include "darwin.h"
#include "gpu.h"
#include "log.h"
#include "macho.h"
#include "path.h"
#include "realtime_video.h"
#ifdef __x86_64__
#include "hostlink.h"
#include "login_display.h"
#include "arch/x86_64/session_accounting.h"  // Tuxintosh
#endif
#include "signals.h"
#ifdef __x86_64__
#include <cpuid.h>

#include "sidt.h"  // Tuxintosh
#endif
#include "trap.h"
#include "vm.h"

// Tuxintosh: the shared cache this ikernel maps, by the processor it runs.
#ifdef __x86_64__
#define TUXINTOSH_CACHE_NAME "dyld_shared_cache_x86_64"
#else
#define TUXINTOSH_CACHE_NAME "dyld_shared_cache_arm64e"
#endif

namespace idroid::loader {

SharedCache g_cache;
uint32_t g_platform = 2;  // PLATFORM_IOS by default; updated from Mach-O version commands

namespace {

struct CacheMapping { uint64_t addr, size, file_off; uint32_t max_prot, init_prot; };

// Pre-parsed shared cache layout captured during the first full map_shared_cache() and
// inherited across fork(). Read-only/RX subcache segments + the read-only dynamic region
// stay mapped across exec_image(); only the writable segments (3 .dylddata files on iOS
// 27) are remapped fresh per process.
constexpr int kMaxWrFiles = 64;
constexpr int kMaxWrMaps = 256;
constexpr int kMaxRoRanges = 256;

struct WrMap {
  uint64_t addr, size, file_off;
  uint32_t init_prot;
  int file_idx;
};

char g_cache_dir[256];

// The cache's main file as the guest names it: in g_cache_dir, wherever that is.
// Tuxintosh: the name of the cache's main file. The macOS that Apple makes for Intel Macs has
// one cache, for the processors from Haswell on, and names it x86_64h. The cache for
// Rosetta is named x86_64. A directory has one or the other.
#ifdef __x86_64__
const char* g_cache_name = TUXINTOSH_CACHE_NAME;
const char* const kCacheNames[] = {TUXINTOSH_CACHE_NAME "h", TUXINTOSH_CACHE_NAME};
#else
const char* const g_cache_name = TUXINTOSH_CACHE_NAME;
const char* const kCacheNames[] = {TUXINTOSH_CACHE_NAME};
#endif

const char* cache_guest_path() {
  static char p[320];
  snprintf(p, sizeof p, "%s/%s", g_cache_dir, g_cache_name);
  return p;
}
char g_wr_files[kMaxWrFiles][path::kMax];
int g_nwr_files = 0;
WrMap g_wr_maps[kMaxWrMaps];
int g_nwr_maps = 0;
vm::Range g_ro_ranges[kMaxRoRanges];
int g_nro_ranges = 0;
bool g_cache_ready = false;
bool g_cache_overflow = false;

template <typename T>
T rd(const uint8_t* p) {
  T v;
  memcpy(&v, p, sizeof v);
  return v;
}

uint32_t be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }
uint64_t be64(const uint8_t* p) { return (uint64_t(be32(p)) << 32) | be32(p + 4); }

bool is_cache_file(const char* name) {
  size_t n = strlen(g_cache_name);
  if (strncmp(name, g_cache_name, n) != 0) return false;
  if (name[n] != 0 && name[n] != '.') return false;  // Tuxintosh: x86_64h.01 is not a file of x86_64
  const char* dot = strrchr(name, '.');
  if (!dot) return true;
  return strcmp(dot, ".atlas") != 0 && strcmp(dot, ".symbols") != 0 &&
         strcmp(dot, ".map") != 0 && strcmp(dot, ".json") != 0;
}

int to_host_prot(uint32_t p) {
  int r = 0;
  if (p & 1) r |= PROT_READ;
  if (p & 2) r |= PROT_WRITE;
  if (p & 4) r |= PROT_EXEC;
  return r;
}

void map_cache_file(const char* host_path, bool first) {
  int fd = open(host_path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) fatal("open %s: %s", host_path, strerror(errno));
  uint8_t hdr[0x200];
  if (pread(fd, hdr, sizeof hdr, 0) != sizeof hdr || memcmp(hdr, "dyld_v1", 7) != 0) {
    close(fd);
    return;
  }
  int wr_file_idx = -1;
  uint32_t moff = rd<uint32_t>(hdr + 0x10), mcount = rd<uint32_t>(hdr + 0x14);
  for (uint32_t i = 0; i < mcount; ++i) {
    uint8_t m[32];
    if (pread(fd, m, sizeof m, moff + i * 32) != sizeof m) fatal("short read %s", host_path);
    CacheMapping cm{rd<uint64_t>(m), rd<uint64_t>(m + 8), rd<uint64_t>(m + 16),
                    rd<uint32_t>(m + 24), rd<uint32_t>(m + 28)};
    if (!vm::range_in_guest(cm.addr, cm.size)) fatal("cache mapping %#llx outside the guest", (unsigned long long)cm.addr);
    // __TPRO_CONST and __DATA_CONST start read-only; dyld makes them writable with
    // mprotect when it must. TPRO hardware is not there: dyld is told so (no
    // dyld_hw_tpro in apple[]).
    void* r = mmap(reinterpret_cast<void*>(cm.addr), cm.size, to_host_prot(cm.init_prot),
                   MAP_PRIVATE | MAP_FIXED, fd, static_cast<off_t>(cm.file_off));
    if (r == MAP_FAILED) fatal("map %s @%#llx: %s", host_path, (unsigned long long)cm.addr, strerror(errno));
    vm::mark(cm.addr, cm.size, true);
    if (first && (!g_cache.base || cm.addr < g_cache.base)) g_cache.base = cm.addr;
    if ((cm.addr & (vm::kPage - 1)) || (cm.size & (vm::kPage - 1))) {
      g_cache_overflow = true;
    } else if ((cm.max_prot & 2) || (cm.init_prot & 2)) {
      if (wr_file_idx < 0) {
        if (g_nwr_files < kMaxWrFiles) {
          wr_file_idx = g_nwr_files++;
          snprintf(g_wr_files[wr_file_idx], sizeof g_wr_files[0], "%s", host_path);
        } else {
          g_cache_overflow = true;
        }
      }
      if (wr_file_idx >= 0 && g_nwr_maps < kMaxWrMaps) {
        g_wr_maps[g_nwr_maps++] = {cm.addr, cm.size, cm.file_off, cm.init_prot, wr_file_idx};
      } else {
        g_cache_overflow = true;
      }
    } else {
      if (g_nro_ranges < kMaxRoRanges) {
        g_ro_ranges[g_nro_ranges++] = {cm.addr, cm.addr + vm::round_up(cm.size)};
      } else {
        g_cache_overflow = true;
      }
    }
    ILOG(kLoad, "cache %s: %#llx+%#llx prot %u", strrchr(host_path, '/') + 1,
         (unsigned long long)cm.addr, (unsigned long long)cm.size, cm.init_prot);
  }
  if (first) {
    memcpy(g_cache.uuid, hdr + 0x58, 16);
    // dyldInCacheMH / dyldInCacheEntry (dyld_cache_header offsets 0x78/0x80, dyld-1378)
    g_cache.dyld_mh = rd<uint64_t>(hdr + 0x78);
    g_cache.dyld_entry = rd<uint64_t>(hdr + 0x80);
    g_cache.size = rd<uint64_t>(hdr + 0xE8);  // sharedRegionSize
    g_cache.dynamic_offset = rd<uint64_t>(hdr + 0x1F0);
    g_cache.dynamic_size = rd<uint64_t>(hdr + 0x1F8);
    struct stat st;
    fstat(fd, &st);
    // As the guest's stat reports it: dyld compares the two.
    g_cache.dev = static_cast<uint32_t>(trap::volume_dev(host_path));
    g_cache.ino = st.st_ino;
  }
  close(fd);
}

// The cache's dynamic region: on iOS launchd's dyld builds it and the kernel copies it
// next to the cache. Layout (dyld-1378 DynamicRegion, v3): magic[16], FileIdTuple
// {fsid_t, fsobj_id_t}, u32 osCryptexPathOffset, u32 cachePathOffset, u64 pad,
// u128 systemWideFunctionVariantFlags, u128 processorFunctionVariantFlags; strings after.
void make_dynamic_region(const char* guest_dir) {
  if (!g_cache.dynamic_offset || !g_cache.dynamic_size) return;
  uint64_t addr = g_cache.base + g_cache.dynamic_offset;
  uint64_t len = vm::round_up(g_cache.dynamic_size);
  if (mmap(reinterpret_cast<void*>(addr), len, PROT_READ | PROT_WRITE,
           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
    fatal("dynamic region: %s", strerror(errno));
  vm::mark(addr, len, true);
  auto* p = reinterpret_cast<uint8_t*>(addr);
  memcpy(p, "dyld_data    v3", 16);
  uint32_t fsid[2] = {static_cast<uint32_t>(g_cache.dev), 0};
  uint32_t objid[2] = {static_cast<uint32_t>(g_cache.ino), static_cast<uint32_t>(g_cache.ino >> 32)};
  memcpy(p + 16, fsid, 8);
  memcpy(p + 24, objid, 8);
  // The OS cryptex's path is empty where the cache is on the System volume (watchOS).
  static const char kCryptex[] = "/System/Cryptexes/OS";
  bool cryptex = strncmp(guest_dir, kCryptex, sizeof kCryptex - 1) == 0;
  uint32_t cryptex_off = 80;
  memcpy(p + 32, &cryptex_off, 4);
  strcpy(reinterpret_cast<char*>(p + cryptex_off), cryptex ? kCryptex : "");
  uint32_t cache_off = 256;
  memcpy(p + 36, &cache_off, 4);
  strcpy(reinterpret_cast<char*>(p + cache_off), cache_guest_path());
  mprotect(p, len, PROT_READ);
  register_file(g_cache.dev, g_cache.ino, cache_guest_path());
}

#ifndef __x86_64__  // Tuxintosh: arm64 code patches and the arm64 fast path, to the matching #endif
// Where there is a GPU, the window server composites with Metal as it does on a phone:
// the two functions of QuartzCore that fwprep turned to the CPU renderer in the cache's
// file (codePatches in tools/fwprep/cache.go) get their first instructions back, in this
// process's copy of the pages. A word that is neither the patch's nor the original's is
// another cache: left alone.
void restore_metal_compositor() {
  struct Word { uint64_t addr; uint32_t patched, original; };
  static const Word kWords[] = {
      {0x184301BB4, 0x140DBE09, 0xD503237F},  // AccelServer::renderer: b sw_renderer / pacibsp
      {0x1846BA540, 0xD2800000, 0xD503237F},  // CAMetalContextCreate: mov x0, #0 / pacibsp
      {0x1846BA544, 0xD65F03C0, 0xA9BE4FF4},  //   ret / stp x20, x19, [sp, #-0x20]!
  };
  for (const Word& w : kWords) {
    auto* p = reinterpret_cast<uint32_t*>(w.addr);
    if (!vm::range_in_guest(w.addr, 4) || (*p != w.patched && *p != w.original)) {
      logf("ikernel: the cache's QuartzCore is not the one known: the window server stays on the CPU");
      return;
    }
  }
  for (const Word& w : kWords)
    if (*reinterpret_cast<uint32_t*>(w.addr) != w.original && !vm::write_code(w.addr, &w.original, 4))
      fatal("cache code at %#llx: %s", (unsigned long long)w.addr, strerror(errno));
}

// The same for a cache whose patches fwprep keeps a list of its own for (a watch's: the
// window server's two, and the face gallery left empty): fwprep wrote what its patches
// replaced into a file beside the cache when it prepared this firmware (restoreFile in
// tools/fwprep/cache.go: "uuid HEX", then "ADDRESS WORD" a line), and those words go back, in
// this process's copy of the pages. Nothing of the firmware is in ikernel for it. The file
// must be this cache's, by the UUID in the cache's header; a root without one (prepared
// before fwprep kept it) stays as it is, drawn on the CPU. Where the window server is kept
// from the GPU (--gpu-not backboardd: a GPU that draws for the apps alone), the words are
// those of fwprep's second file, which has all but the window server's (appsRestoreFile).
void restore_replaced_words(const char* host_dir) {
  char p[path::kMax];
  snprintf(p, sizeof p, "%s/%s", host_dir,
           gpu::kept_from("backboardd") ? "idroid-restore-apps" : "idroid-restore");
  int fd = open(p, O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    logf("ikernel: no %s: the window server stays on the CPU", p);
    return;
  }
  char text[4096];
  ssize_t n = read(fd, text, sizeof text - 1);
  close(fd);
  if (n <= 0) return;
  text[n] = 0;
  static const char kHex[] = "0123456789abcdef";
  char uuid[40] = "uuid ";
  for (int i = 0; i < 16; i++) {
    uuid[5 + 2 * i] = kHex[g_cache.uuid[i] >> 4];
    uuid[6 + 2 * i] = kHex[g_cache.uuid[i] & 15];
  }
  uuid[37] = '\n';
  uuid[38] = 0;
  if (strncmp(text, uuid, 38) != 0) {
    logf("ikernel: %s is another cache's: the window server stays on the CPU", p);
    return;
  }
  struct Word { uint64_t addr; uint32_t word; };
  Word words[64];
  int count = 0;
  for (char* line = text + 38; *line && count < 64;) {
    char* end;
    uint64_t addr = strtoull(line, &end, 16);
    if (end == line || *end != ' ') break;
    char* word = end + 1;
    uint64_t w = strtoull(word, &end, 16);
    if (end == word || (*end != '\n' && *end != 0) || w > 0xFFFFFFFFull) break;
    if (!vm::range_in_guest(addr, 4) || (addr & 3)) {
      logf("ikernel: %s names %#llx, which is not the cache's code: nothing restored", p,
           (unsigned long long)addr);
      return;
    }
    words[count++] = {addr, static_cast<uint32_t>(w)};
    line = *end ? end + 1 : end;
  }
  for (int i = 0; i < count; i++)
    if (*reinterpret_cast<uint32_t*>(words[i].addr) != words[i].word &&
        !vm::write_code(words[i].addr, &words[i].word, 4))
      fatal("cache code at %#llx: %s", (unsigned long long)words[i].addr, strerror(errno));
  logf("ikernel: %d words of the cache restored for the GPU (%s)", count, p);
}

// Every iPhone's counter runs at 24 MHz, and the firmware's audio libraries were built
// knowing it: they turn mach_absolute_time() into seconds with a constant, 1/24000000, where
// other code asks mach_timebase_info. Where the guest's clock has another rate (the host's
// counter: 13, 19.2, 24, 38.4 or 1000 MHz) the two disagree. The haptic synthesizer takes its own
// time from the constant and an event's from the timebase: at 13 MHz every event is in its
// future, and none ever plays. The constants, literals each library keeps one of, get the
// clock's rate, in this process's copy of the pages (its children inherit it). The addresses
// are the known cache's, the literals of these values that the code next to them converts a
// time with; where one holds another value the cache is another, and none is touched. Not a
// patch of fwprep's (codePatches): the value is the device's that runs the system, and a
// cache may be prepared on another machine.
void set_counter_rate() {
  constexpr double kPhoneRate = 24000000.0;
  const double rate = static_cast<double>(commpage::frequency());
  if (rate == kPhoneRate) return;
  static const uint64_t kSecondsPerTick[] = {
      0x19F1C62F0,  // AudioToolboxCore
      0x1B2551B70,  // AudioToolbox (the haptic server and its synthesizer)
      0x1C1260F88,  // AVFAudio
      0x206EEF170,  // libAudioDSP
      0x20DB734B0,  // PHASE
      0x2265294A8,  // libEmbeddedSystemAUs
      0x22BEA84B8,  // CoreAudio
      0x22C2318F8,  // VoiceProcessor
      0x22C306EC0,  // CoreHaptics
      0x24BC61C90,  // CoreMIDI
      0x2833A3D10,  // GameControllerServer
      0x2C69B7320,  // libAudioDSPCore
  };
  static const uint64_t kTicksPerSecond[] = {
      0x19F1C5EF0,  // AudioToolboxCore
      0x1B2551A20,  // AudioToolbox
      0x1C1260F90,  // AVFAudio
      0x206EEFDD0,  // libAudioDSP
      0x2070822E8,  // AudioDSPGraph
      0x20DB73500,  // PHASE
      0x226528FE8,  // libEmbeddedSystemAUs
      0x22BEA82F8,  // CoreAudio
      0x22C231B98,  // VoiceProcessor
      0x2C0DB7CD8,  // caulk
  };
  auto holds = [](uint64_t addr, double v) {
    return vm::range_in_guest(addr, sizeof v) && !vm::is_free(addr, sizeof v) &&
           memcmp(reinterpret_cast<void*>(addr), &v, sizeof v) == 0;
  };
  bool known = true;
  for (uint64_t a : kSecondsPerTick) known = known && holds(a, 1 / kPhoneRate);
  for (uint64_t a : kTicksPerSecond) known = known && holds(a, kPhoneRate);
  if (!known) {
    logf("ikernel: the cache's audio libraries are not the ones known: their clock stays at 24 MHz");
    return;
  }
  auto put = [](uint64_t addr, double v) {
    if (!vm::write_code(addr, &v, sizeof v))
      fatal("cache constant at %#llx: %s", (unsigned long long)addr, strerror(errno));
  };
  for (uint64_t a : kSecondsPerTick) put(a, 1 / rate);
  for (uint64_t a : kTicksPerSecond) put(a, rate);
}

constexpr uint32_t kSvcInsn = 0xD4001001u;           // svc #0x80
constexpr uint32_t kMrsTpidrMask = 0xFFFFFFE0u;
constexpr uint32_t kMrsTpidrEl0 = 0xD53BD040u;       // mrs xN, tpidr_el0
constexpr uint32_t kMovFromXzr = 0xAA1F03E0u;        // mov xN, xzr

bool encode_b(uint64_t from, uint64_t to, uint32_t* out) {
  int64_t delta = static_cast<int64_t>(to - from);
  if ((delta & 3) != 0) return false;
  int64_t rel = delta >> 2;
  if (rel < -(1LL << 25) || rel >= (1LL << 25)) return false;
  *out = 0x14000000u | (static_cast<uint32_t>(rel) & 0x03FFFFFFu);
  return true;
}

bool is_safe_svc_next(uint32_t next) {
  return next == 0xD65F03C0u ||                      // ret
         next == 0xD65F0FFFu ||                      // retab
         next == 0xD65F0BFFu ||                      // retaa
         (next & 0xFF00001Fu) == 0x54000003u ||      // b.lo
         (next & 0xFF00001Fu) == 0x54000002u;        // b.hs
}

// Finds a free guest range of `len` bytes in the shared region within ARM64 `b` range
// (±120 MiB) of every address in [lo, hi).
uint64_t alloc_trampoline_near(uint64_t lo, uint64_t hi, uint64_t len) {
  constexpr uint64_t kMaxSpan = 0x07800000ull;  // 120 MiB (< 128 MiB B limit)
  uint64_t up_start = vm::round_up(hi);
  uint64_t up_end = lo + kMaxSpan;
  if (up_start < vm::kSharedRegionBase) up_start = vm::kSharedRegionBase;
  for (uint64_t a = up_start; a + len <= up_end && a + len <= vm::kNestingStart; a += vm::kPage) {
    if (vm::is_free(a, len)) return a;
  }
  uint64_t dn_end = hi > kMaxSpan ? hi - kMaxSpan : vm::kSharedRegionBase;
  if (dn_end < vm::kSharedRegionBase) dn_end = vm::kSharedRegionBase;
  uint64_t dn_start = vm::round_down(lo);
  if (dn_start >= len + dn_end) {
    for (uint64_t a = dn_start - len; a >= dn_end; a -= vm::kPage) {
      if (vm::is_free(a, len)) return a;
      if (a < dn_end + vm::kPage) break;
    }
  }
  return 0;
}

// Builds a userspace fast-svc trampoline page at `tramp` (size `tramp_len`) for `sites`.
// Layout:
//   +0x00..+0x17: shared 6-insn dispatcher (saves x15, loads pc_table[i] into fast_uc.pc, br host)
//   +0x18..+0x1F: .quad &idroid_fast_svc_entry
//   +0x20..      : N * 16-byte per-site thunks (mrs x17,tpidr_el0; str x16,[x17,#72]; movz x16,#i; b +0)
//   +pc_table_off: N * 8-byte return PCs (sites[i] + 4)
bool emit_svc_trampoline(uint64_t tramp, uint64_t tramp_len, const std::vector<uint64_t>& sites) {
  if (sites.empty() || sites.size() > 65535) return false;
  uint64_t pc_table_off = 0x20 + sites.size() * 16;
  uint64_t need = pc_table_off + sites.size() * 8;
  if (need > tramp_len || pc_table_off - 4 >= (1ull << 20)) return false;

  void* mem = mmap(reinterpret_cast<void*>(tramp), tramp_len, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  if (mem == MAP_FAILED) return false;

  auto* w = reinterpret_cast<uint32_t*>(tramp);
  constexpr uint32_t kOffTmp15 = static_cast<uint32_t>(__builtin_offsetof(ThreadHost, tmp_x15));
  constexpr uint32_t kOffTmp16 = static_cast<uint32_t>(__builtin_offsetof(ThreadHost, tmp_x16));
  constexpr uint32_t kOffFastPc = static_cast<uint32_t>(__builtin_offsetof(ThreadHost, fast_uc) +
                                                        __builtin_offsetof(ucontext_t, uc_mcontext) +
                                                        __builtin_offsetof(mcontext_t, pc));
  uint32_t imm_adr = static_cast<uint32_t>(pc_table_off - 4);
  w[0] = 0xF9000000u | ((kOffTmp15 / 8) << 10) | (17u << 5) | 15u;  // str x15, [x17, #TH_TMP15]
  w[1] = 0x10000000u | ((imm_adr & 3u) << 29) | (((imm_adr >> 2) & 0x7FFFFu) << 5) | 15u;  // adr x15, pc_table
  w[2] = 0xF87079F0u;  // ldr x16, [x15, x16, lsl #3]
  w[3] = 0xF9000000u | ((kOffFastPc / 8) << 10) | (17u << 5) | 16u;  // str x16, [x17, #TH_FAST_PC]
  w[4] = 0x58000000u | (2u << 5) | 16u;  // ldr x16, [pc, #8] (+0x18)
  w[5] = 0xD61F0200u;  // br x16
  uint64_t host_entry = reinterpret_cast<uint64_t>(&idroid_fast_svc_entry);
  memcpy(reinterpret_cast<void*>(tramp + 0x18), &host_entry, 8);

  for (size_t i = 0; i < sites.size(); ++i) {
    uint64_t t_addr = tramp + 0x20 + i * 16;
    uint32_t* tw = reinterpret_cast<uint32_t*>(t_addr);
    tw[0] = kMrsTpidrEl0 | 17u;  // mrs x17, tpidr_el0
    tw[1] = 0xF9000000u | ((kOffTmp16 / 8) << 10) | (17u << 5) | 16u;  // str x16, [x17, #TH_TMP16]
    tw[2] = 0xD2800000u | (static_cast<uint32_t>(i) << 5) | 16u;  // movz x16, #i
    if (!encode_b(t_addr + 12, tramp, &tw[3])) {
      munmap(mem, tramp_len);
      return false;
    }
    uint64_t ret_pc = sites[i] + 4;
    memcpy(reinterpret_cast<void*>(tramp + pc_table_off + i * 8), &ret_pc, 8);
  }

  __builtin___clear_cache(reinterpret_cast<char*>(tramp), reinterpret_cast<char*>(tramp + tramp_len));
  if (mprotect(mem, tramp_len, PROT_READ | PROT_EXEC) != 0) {
    munmap(mem, tramp_len);
    return false;
  }
  vm::mark(tramp, tramp_len, true);
  return true;
}

void patch_pages_words(std::vector<std::pair<uint64_t, uint32_t>>& patches) {
  if (patches.empty()) return;
  std::sort(patches.begin(), patches.end());
  uint8_t page_buf[vm::kPage];
  for (size_t i = 0; i < patches.size();) {
    uint64_t page = vm::round_down(patches[i].first);
    memcpy(page_buf, reinterpret_cast<const void*>(page), vm::kPage);
    size_t j = i;
    while (j < patches.size() && vm::round_down(patches[j].first) == page) {
      uint64_t off = patches[j].first - page;
      memcpy(page_buf + off, &patches[j].second, 4);
      ++j;
    }
    if (!vm::write_code(page, page_buf, vm::kPage))
      fatal("fast-svc patch page %#llx: %s", (unsigned long long)page, strerror(errno));
    i = j;
  }
}

// Rewrites `mrs xN, tpidr_el0` -> `mov xN, xzr` (so TPIDR_EL0 can hold ThreadHost* in
// guest mode) and redirects `svc #0x80` in libsystem_kernel.dylib and in-cache dyld to
// userspace trampolines, bypassing seccomp/SIGSYS on >99% of guest traps.
void patch_shared_cache_fast_svc() {
  const uint64_t base = g_cache.base;
  if (!base) return;
  uint32_t images[2];  // imagesOffset, imagesCount
  memcpy(images, reinterpret_cast<const void*>(base + 0x1c0), sizeof images);
  if (images[1] > 20000) return;

  std::vector<std::pair<uint64_t, uint32_t>> word_patches;
  size_t total_svc = 0, total_tpidr = 0;

  for (uint32_t idx = 0; idx < images[1]; ++idx) {
    struct { uint64_t address, mod_time, inode; uint32_t path_offset, pad; } info;
    memcpy(&info, reinterpret_cast<const void*>(base + images[0] + idx * sizeof info), sizeof info);
    const char* name = reinterpret_cast<const char*>(base + info.path_offset);
    bool do_svc = (strcmp(name, "/usr/lib/system/libsystem_kernel.dylib") == 0 ||
                   strcmp(name, "/usr/lib/dyld") == 0);
    bool do_tpidr = do_svc ||
                    strcmp(name, "/usr/lib/system/libsystem_malloc.dylib") == 0 ||
                    strcmp(name, "/usr/lib/system/libdispatch.dylib") == 0 ||
                    strcmp(name, "/usr/lib/system/libsystem_pthread.dylib") == 0;
    if (!do_svc && !do_tpidr) continue;

    uint32_t mh[8];
    memcpy(mh, reinterpret_cast<const void*>(info.address), sizeof mh);
    if (mh[0] != 0xFEEDFACF || mh[5] > (1u << 20)) continue;
    const uint8_t* cmds = reinterpret_cast<const uint8_t*>(info.address + 32);

    std::vector<uint64_t> svc_sites;
    for (uint32_t at = 0, k = 0; k < mh[4] && at + 8 <= mh[5]; ++k) {
      uint32_t cmd = rd<uint32_t>(cmds + at), len = rd<uint32_t>(cmds + at + 4);
      if (len < 8 || len > mh[5] - at) break;
      if (cmd == 0x19 && len >= 72) {  // LC_SEGMENT_64
        uint32_t initprot = rd<uint32_t>(cmds + at + 60);
        uint32_t nsects = rd<uint32_t>(cmds + at + 64);
        if (initprot & 4) {
          for (uint32_t s = 0; s < nsects && 72 + (s + 1) * 80ull <= len; ++s) {
            const uint8_t* sect = cmds + at + 72 + s * 80;
            uint64_t saddr = rd<uint64_t>(sect + 32);
            uint64_t ssize = rd<uint64_t>(sect + 40);
            uint32_t sflags = rd<uint32_t>(sect + 64);
            if (!(sflags & 0x80000400u) || ssize < 4) continue;
            const auto* w = reinterpret_cast<const uint32_t*>(saddr);
            uint64_t nw = ssize / 4;
            for (uint64_t i = 0; i < nw; ++i) {
              uint32_t insn = w[i];
              if (do_tpidr && (insn & kMrsTpidrMask) == kMrsTpidrEl0) {
                word_patches.emplace_back(saddr + i * 4, kMovFromXzr | (insn & 31u));
                ++total_tpidr;
              } else if (do_svc && insn == kSvcInsn && i + 1 < nw && is_safe_svc_next(w[i + 1])) {
                // Keep sigreturn (184) and indirect syscall (0) on the SIGSYS path so Linux's
                // rt_sigreturn restores all 31 GPRs (including live x17), FPCR/FPSR, and uc_sigmask.
                uint32_t prev = i > 0 ? w[i - 1] : 0;
                bool skip_fast = (prev == 0xD2801710u || prev == 0x52801710u ||  // movz x16/w16, #184
                                  prev == 0xD2800010u || prev == 0x52800010u);   // movz x16/w16, #0
                if (!skip_fast) svc_sites.push_back(saddr + i * 4);
              }
            }
          }
        }
      }
      at += len;
    }

    if (!svc_sites.empty()) {
      uint64_t tramp_len = vm::round_up(0x20 + svc_sites.size() * 24);
      uint64_t tramp = alloc_trampoline_near(svc_sites.front(), svc_sites.back() + 4, tramp_len);
      if (tramp && emit_svc_trampoline(tramp, tramp_len, svc_sites)) {
        if (g_nro_ranges < kMaxRoRanges) {
          g_ro_ranges[g_nro_ranges++] = {tramp, tramp + tramp_len};
        } else {
          g_cache_overflow = true;
        }
        for (size_t i = 0; i < svc_sites.size(); ++i) {
          uint32_t b_insn = 0;
          if (encode_b(svc_sites[i], tramp + 0x20 + i * 16, &b_insn)) {
            word_patches.emplace_back(svc_sites[i], b_insn);
            ++total_svc;
          }
        }
      }
    }
  }

  patch_pages_words(word_patches);
  ILOG(kLoad, "fast-svc: patched %zu svc + %zu tpidr_el0 sites in shared cache", total_svc, total_tpidr);
}

#endif  // !__x86_64__

#ifdef __x86_64__
// Tuxintosh: the fast system calls (PLAN.md, phase 5; the x86_64 form of
// patch_shared_cache_fast_svc above). The `syscall` instructions of libsystem_kernel and of
// the cache's dyld are rewritten to jump to a trampoline each, which jumps to
// idroid_fast_syscall_entry (arch/x86_64/entry.S): no SIGSYS for them. A `syscall` is two
// bytes and a jump five, so the instruction before it goes into the trampoline too. Two
// forms are rewritten, which are all but two of the 696 sites of the 27.2.1 cache:
//   a   mov %rcx, %r10 ; syscall       (49 89 ca | 0f 05)        5 bytes
//   b   mov $number, %eax ; syscall    (b8 imm32 | 0f 05)        7 bytes
// and only where a `jae` or a `ret` follows, as in every stub. sigreturn and the indirect
// system call stay on the signal path, as on arm64. Every site left out still works: it
// takes the signal.
// A trampoline is 32 bytes:
//   +0   the instruction that was before the `syscall` (form a padded with two nops)
//   +5   lea SITE_END(%rip), %rcx       where the call returns to
//   +12  lea -14(%rip), %r11            this trampoline's +5: where a restart runs it again
//   +19  jmp *ENTRY(%rip)               the entry's address is in the page's first 8 bytes
// The trampolines are in the hole after the main file's text, which the cache leaves
// empty up to its next mapping and which is within a jump's reach of both images.
struct SyscallSite { uint64_t start, end; uint8_t first[5]; };

// The rewritable `syscall` sites in the code sections of the Mach-O image at `image`.
void find_syscall_sites(uint64_t image, std::vector<SyscallSite>& sites) {
  uint32_t mh[8];
  memcpy(mh, reinterpret_cast<const void*>(image), sizeof mh);
  if (mh[0] != 0xFEEDFACF || mh[5] > (1u << 20)) return;
  const uint8_t* cmds = reinterpret_cast<const uint8_t*>(image + 32);
  for (uint32_t at = 0, k = 0; k < mh[4] && at + 8 <= mh[5]; ++k) {
    uint32_t cmd = rd<uint32_t>(cmds + at), len = rd<uint32_t>(cmds + at + 4);
    if (len < 8 || len > mh[5] - at) break;
    if (cmd == 0x19 && len >= 72 && (rd<uint32_t>(cmds + at + 60) & 4)) {  // LC_SEGMENT_64, executable
      uint32_t nsects = rd<uint32_t>(cmds + at + 64);
      for (uint32_t s = 0; s < nsects && 72 + (s + 1) * 80ull <= len; ++s) {
        const uint8_t* sect = cmds + at + 72 + s * 80;
        uint64_t saddr = rd<uint64_t>(sect + 32), ssize = rd<uint64_t>(sect + 40);
        if (!(rd<uint32_t>(sect + 64) & 0x80000400u) || ssize < 16) continue;  // instructions
        const auto* b = reinterpret_cast<const uint8_t*>(saddr);
        for (uint64_t i = 8; i + 3 <= ssize; ++i) {
          if (b[i] != 0x0f || b[i + 1] != 0x05 || (b[i + 2] != 0x73 && b[i + 2] != 0xc3)) continue;
          SyscallSite site{0, saddr + i + 2, {0x90, 0x90, 0x90, 0x90, 0x90}};
          uint32_t number = 1;  // not known: neither of the two kept on the signal path
          if (b[i - 3] == 0x49 && b[i - 2] == 0x89 && b[i - 1] == 0xca) {
            site.start = saddr + i - 3;
            memcpy(site.first, b + i - 3, 3);
            if (b[i - 8] == 0xb8) number = rd<uint32_t>(b + i - 7);
          } else if (b[i - 5] == 0xb8) {
            site.start = saddr + i - 5;
            memcpy(site.first, b + i - 5, 5);
            number = rd<uint32_t>(b + i - 4);
          } else {
            continue;
          }
          if (number == 0x20000b8 /* sigreturn */ || number == 0x2000000 /* syscall */) continue;
          sites.push_back(site);
        }
      }
    }
    at += len;
  }
}

uint64_t fast_syscall_tramp_len(size_t nsites) { return vm::round_up(32 + nsites * 32); }

// Writes the trampolines for `sites` at `tramp` (fast_syscall_tramp_len bytes, free) and
// rewrites each site to jump to its trampoline. Every site must be below `tramp` and within
// a jump's reach of its end.
void emit_fast_syscall(const std::vector<SyscallSite>& sites, uint64_t tramp) {
  const uint64_t tramp_len = fast_syscall_tramp_len(sites.size());
  auto* t = static_cast<uint8_t*>(mmap(reinterpret_cast<void*>(tramp), tramp_len, PROT_READ | PROT_WRITE,
                                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0));
  if (t == MAP_FAILED) fatal("fast system call trampolines: %s", strerror(errno));
  const uint64_t entry = reinterpret_cast<uint64_t>(&idroid_fast_syscall_entry);
  memcpy(t, &entry, 8);
  for (size_t n = 0; n < sites.size(); ++n) {
    uint8_t* p = t + 32 + n * 32;
    const uint64_t at = tramp + 32 + n * 32;
    memcpy(p, sites[n].first, 5);
    const int32_t to_end = static_cast<int32_t>(sites[n].end - (at + 12));
    p[5] = 0x48, p[6] = 0x8d, p[7] = 0x0d;
    memcpy(p + 8, &to_end, 4);
    const int32_t to_again = -14;
    p[12] = 0x4c, p[13] = 0x8d, p[14] = 0x1d;
    memcpy(p + 15, &to_again, 4);
    const int32_t to_entry = static_cast<int32_t>(tramp - (at + 25));
    p[19] = 0xff, p[20] = 0x25;
    memcpy(p + 21, &to_entry, 4);
    memset(p + 25, 0xcc, 7);
  }
  if (mprotect(t, tramp_len, PROT_READ | PROT_EXEC) != 0) fatal("fast system call trampolines: %s", strerror(errno));
  for (size_t n = 0; n < sites.size(); ++n) {
    uint8_t jump[7] = {0xe9, 0, 0, 0, 0, 0x90, 0x90};
    const int32_t rel = static_cast<int32_t>(tramp + 32 + n * 32 - (sites[n].start + 5));
    memcpy(jump + 1, &rel, 4);
    if (!vm::write_code(sites[n].start, jump, sites[n].end - sites[n].start))
      fatal("fast system call site %#llx: %s", (unsigned long long)sites[n].start, strerror(errno));
  }
}

bool sites_reach(const std::vector<SyscallSite>& sites, uint64_t tramp, uint64_t tramp_len) {
  for (const SyscallSite& site : sites)
    if (!(site.start < tramp && tramp + tramp_len - site.start < 0x7ff00000ull)) return false;
  return true;
}

// The address of the image `name` in the cache whose main file starts at `base`, or 0.
// Only the first `len` bytes of the file are read (a mapping of the guest can be shorter).
uint64_t cache_image(uint64_t base, const char* name, uint64_t len = ~0ull) {
  uint32_t images[2];  // imagesOffset, imagesCount
  memcpy(images, reinterpret_cast<const void*>(base + 0x1c0), sizeof images);
  if (images[1] > 20000 || images[0] + images[1] * 32ull > len) return 0;
  const size_t name_len = strlen(name) + 1;
  for (uint32_t idx = 0; idx < images[1]; ++idx) {
    struct { uint64_t address, mod_time, inode; uint32_t path_offset, pad; } info;
    memcpy(&info, reinterpret_cast<const void*>(base + images[0] + idx * sizeof info), sizeof info);
    if (info.path_offset + name_len > len) continue;
    if (memcmp(reinterpret_cast<const char*>(base + info.path_offset), name, name_len) == 0) return info.address;
  }
  return 0;
}

void patch_shared_cache_fast_syscall() {
  if (getenv("TUXINTOSH_NO_FAST_SYSCALL")) return;
  const uint64_t base = g_cache.base;
  if (!base) return;
  uint32_t maps[2];  // mappingOffset, mappingCount
  memcpy(maps, reinterpret_cast<const void*>(base + 0x10), sizeof maps);
  if (maps[1] < 2) return;
  struct { uint64_t addr, size, file_off; uint32_t max_prot, init_prot; } text, after;
  memcpy(&text, reinterpret_cast<const void*>(base + maps[0]), sizeof text);
  memcpy(&after, reinterpret_cast<const void*>(base + maps[0] + sizeof text), sizeof after);

  std::vector<SyscallSite> sites;
  for (const char* name : {"/usr/lib/system/libsystem_kernel.dylib", "/usr/lib/dyld"})
    if (uint64_t image = cache_image(base, name)) find_syscall_sites(image, sites);
  if (sites.empty()) return;

  const uint64_t tramp = vm::round_up(text.addr + text.size), tramp_len = fast_syscall_tramp_len(sites.size());
  const uint64_t dyn = g_cache.dynamic_offset ? base + g_cache.dynamic_offset : 0;
  bool fits = tramp + tramp_len <= after.addr && !(dyn && dyn < tramp + tramp_len && tramp < dyn + g_cache.dynamic_size);
  fits = fits && sites_reach(sites, tramp, tramp_len);
  if (!fits || g_nro_ranges >= kMaxRoRanges) {
    logf("ikernel: no room for the fast system call trampolines: every call takes the signal");
    return;
  }
  emit_fast_syscall(sites, tramp);
  g_ro_ranges[g_nro_ranges++] = {tramp, tramp + tramp_len};
  ILOG(kLoad, "fast system calls: %zu sites, trampolines at %#llx", sites.size(), (unsigned long long)tramp);
}

// The main file of a cache that the guest maps itself (dyld_sim maps the cache of the iOS
// simulator), and whether its libsystem_kernel is rewritten.
uint64_t g_guest_cache_base = 0;
bool g_guest_cache_done = false;

// True when [lo, hi) is only addresses that the host reserved with no access and with no
// file (the hole of a cache, between its mappings), or trampolines of an earlier rewrite: a
// program that xpcproxy starts in place keeps the high range of the old one.
bool only_reserved(uint64_t lo, uint64_t hi) {
  FILE* f = fopen("/proc/self/maps", "re");
  if (!f) return false;
  char line[512];
  uint64_t covered = lo;
  bool ok = true;
  while (ok && covered < hi && fgets(line, sizeof line, f)) {
    unsigned long long a, b, ino;
    char perms[8];
    if (sscanf(line, "%llx-%llx %7s %*s %*s %llu", &a, &b, perms, &ino) != 4) continue;
    if (b <= covered || a >= hi) continue;
    if (a > covered || ino != 0 || (strcmp(perms, "---p") != 0 && strcmp(perms, "r-xp") != 0)) ok = false;
    covered = b;
  }
  fclose(f);
  return ok && covered >= hi;
}
#endif

}  // namespace

namespace {
struct KnownFile { uint64_t dev, ino; char path[512]; };
KnownFile g_known[16];
int g_nknown;
}  // namespace

void register_file(uint64_t dev, uint64_t ino, const char* guest_path) {
  if (g_nknown < 16) {
    g_known[g_nknown] = {dev, ino, {}};
    snprintf(g_known[g_nknown].path, sizeof g_known[0].path, "%s", guest_path);
    ++g_nknown;
  }
}

const char* known_path(uint64_t dev, uint64_t ino) {
  for (int i = 0; i < g_nknown; ++i)
    if (static_cast<uint32_t>(g_known[i].dev) == static_cast<uint32_t>(dev) && g_known[i].ino == ino)
      return g_known[i].path;
  return nullptr;
}

#ifdef __x86_64__
namespace {
// What Apple's x86_64h code is built for: the instructions that came with Haswell.
bool host_is_haswell(char* missing = nullptr, size_t missing_cap = 0) {
  if (missing && missing_cap) missing[0] = '\0';
  auto add = [&](const char* feat) {
    if (!missing || !missing_cap) return;
    const size_t cur = strlen(missing);
    snprintf(missing + cur, missing_cap - cur, "%s%s", cur ? ", " : "", feat);
  };
  bool ok = true;
  uint32_t a = 0, b = 0, c = 0, d = 0;
  if (!__get_cpuid(1, &a, &b, &c, &d)) {
    add("CPUID");
    return false;
  }
  if (!(c & (1u << 20))) { add("SSE4.2"); ok = false; }
  if (!(c & (1u << 23))) { add("POPCNT"); ok = false; }
  if (!(c & (1u << 22))) { add("MOVBE"); ok = false; }
  if (!(c & (1u << 27))) { add("OSXSAVE"); ok = false; }
  if (!(c & (1u << 28))) { add("AVX"); ok = false; }
  if (!(c & (1u << 29))) { add("F16C"); ok = false; }
  if (!(c & (1u << 12))) { add("FMA"); ok = false; }
  if (c & (1u << 27)) {
    uint32_t xlo = 0, xhi = 0;
    __asm__ volatile("xgetbv" : "=a"(xlo), "=d"(xhi) : "c"(0));
    if ((xlo & 0x6u) != 0x6u) { add("XCR0-YMM"); ok = false; }
  }
  if (!__get_cpuid_count(7, 0, &a, &b, &c, &d)) {
    add("BMI1, AVX2, BMI2");
    ok = false;
  } else {
    if (!(b & (1u << 3))) { add("BMI1"); ok = false; }
    if (!(b & (1u << 5))) { add("AVX2"); ok = false; }
    if (!(b & (1u << 8))) { add("BMI2"); ok = false; }
  }
  if (!__get_cpuid(0x80000001, &a, &b, &c, &d) || !(c & (1u << 5))) {
    add("LZCNT");
    ok = false;
  }
  return ok;
}
}  // namespace
#endif

int guest_cpu_subtype() {
#ifdef __x86_64__
  // CPU_SUBTYPE_X86_64_H where the root has the cache for it, as an Intel Mac says of
  // itself. The root with the cache for Rosetta is told what Rosetta says: no Haswell.
  size_t n = strlen(g_cache_name);
  return g_cache_name[n - 1] == 'h' ? 8 : 3;
#else
  return 2;
#endif
}

const char* shared_cache_dir() {
  // iOS keeps the cache in the OS cryptex; watchOS keeps it on System; macOS uses System/Library/dyld.
  static const char* const kDirs[] = {
      "/System/Cryptexes/OS/System/Library/Caches/com.apple.dyld",
      "/System/Cryptexes/OS/System/Library/dyld",
      "/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld",
      "/System/Library/Caches/com.apple.dyld",
  };
  static const char* found = nullptr;
  if (found) return found;
  for (const char* d : kDirs) {
    for (const char* name : kCacheNames) {
      char guest[path::kMax], host[path::kMax];
      snprintf(guest, sizeof guest, "%s/%s", d, name);
      if (path::resolve(guest, true, host) == 0 && access(host, R_OK) == 0) return found = d;
    }
  }
  return found = kDirs[0];
}

void map_shared_cache(const char* guest_dir) {
  g_nknown = 0;
  g_cache = SharedCache{};
  g_nwr_files = 0;
  g_nwr_maps = 0;
  g_nro_ranges = 0;
  g_cache_ready = false;
  g_cache_overflow = false;
  snprintf(g_cache_dir, sizeof g_cache_dir, "%s", guest_dir);
  char host[path::kMax];
  if (path::resolve(guest_dir, true, host) != 0) fatal("cache dir %s", guest_dir);
  DIR* d = opendir(host);
  if (!d) fatal("cache dir %s: %s", host, strerror(errno));
  char main_path[path::kMax];
#ifdef __x86_64__  // Tuxintosh: prefer baseline x86_64 cache on non-Haswell hosts if present
  char missing[128] = {};
  const bool haswell = host_is_haswell(missing, sizeof missing);
  const char* const order[2] = {
      haswell ? kCacheNames[0] : kCacheNames[1],
      haswell ? kCacheNames[1] : kCacheNames[0],
  };
  for (const char* name : order) {
    snprintf(main_path, sizeof main_path, "%s/%s", host, name);
    if (access(main_path, R_OK) == 0) {
      g_cache_name = name;
      break;
    }
  }
  if (guest_cpu_subtype() == 8 && !haswell)
    fatal("%s is code for Haswell and later processors (missing host CPU features: %s)", main_path, missing);
#endif
  snprintf(main_path, sizeof main_path, "%s/%s", host, g_cache_name);
  map_cache_file(main_path, true);
  if (!g_cache.base) fatal("no shared cache at %s", main_path);
  while (dirent* e = readdir(d)) {
    if (!is_cache_file(e->d_name) || strcmp(e->d_name, g_cache_name) == 0) continue;
    char p[path::kMax];
    snprintf(p, sizeof p, "%s/%s", host, e->d_name);
    map_cache_file(p, false);
  }
  closedir(d);
#ifndef __x86_64__  // Tuxintosh: none of these patches is for the x86_64 cache
  if (gpu::present()) {
    // An iPad's QuartzCore is the phone's, at the phone's addresses (restore_metal_compositor
    // looks before it writes). macOS has no CPU-only QuartzCore patches to undo.
    if (identity::ios()) restore_metal_compositor();
    else if (!identity::mac()) restore_replaced_words(host);
  }
  if (identity::phone()) set_counter_rate();
  patch_shared_cache_fast_svc();
#else
  patch_shared_cache_fast_syscall();
  // Tuxintosh: the processor number of the nano allocator, with no trap (sidt.h). The
  // libsystem_malloc of the iOS simulator has no sidt.
  // The call stays outside ILOG, which does not evaluate its arguments when the group is off.
  if (uint64_t image = cache_image(g_cache.base, "/usr/lib/system/libsystem_malloc.dylib")) {
    const size_t sidt_sites = tuxintosh::rewrite_sidt(image);
    ILOG(kLoad, "sidt: %zu sites rewritten", sidt_sites);
  }
#endif
  make_dynamic_region(guest_dir);
  if (g_cache.dynamic_offset && g_cache.dynamic_size) {
    uint64_t daddr = g_cache.base + g_cache.dynamic_offset;
    uint64_t dlen = vm::round_up(g_cache.dynamic_size);
    if ((daddr & (vm::kPage - 1)) == 0 && g_nro_ranges < kMaxRoRanges) {
      g_ro_ranges[g_nro_ranges++] = {daddr, daddr + dlen};
    } else {
      g_cache_overflow = true;
    }
  }
  if (!g_cache_overflow && g_nro_ranges > 0) {
    std::sort(g_ro_ranges, g_ro_ranges + g_nro_ranges,
              [](const vm::Range& a, const vm::Range& b) { return a.lo < b.lo; });
    int merged = 0;
    for (int i = 0; i < g_nro_ranges; ++i) {
      if (merged > 0 && g_ro_ranges[i].lo <= g_ro_ranges[merged - 1].hi) {
        if (g_ro_ranges[i].hi > g_ro_ranges[merged - 1].hi)
          g_ro_ranges[merged - 1].hi = g_ro_ranges[i].hi;
      } else {
        g_ro_ranges[merged++] = g_ro_ranges[i];
      }
    }
    g_nro_ranges = merged;
    bool overlap = false;
    for (int m = 0; m < g_nwr_maps && !overlap; ++m) {
      uint64_t mlo = g_wr_maps[m].addr, mhi = mlo + vm::round_up(g_wr_maps[m].size);
      for (int r = 0; r < g_nro_ranges; ++r) {
        if (mlo < g_ro_ranges[r].hi && g_ro_ranges[r].lo < mhi) { overlap = true; break; }
      }
    }
    if (!overlap) {
      vm::set_ro_cache_ranges(g_ro_ranges, g_nro_ranges);
      g_cache_ready = true;
    }
  }
  ILOG(kLoad, "shared cache base %#llx size %#llx dyld %#llx entry %#llx (ro %d ranges, wr %d maps/%d files)",
       (unsigned long long)g_cache.base, (unsigned long long)g_cache.size,
       (unsigned long long)g_cache.dyld_mh, (unsigned long long)g_cache.dyld_entry,
       g_nro_ranges, g_nwr_maps, g_nwr_files);
}

void reset_and_map_shared_cache(const char* guest_dir) {
  if (g_cache_ready && !vm::ro_cache_dirty() && strcmp(guest_dir, g_cache_dir) == 0) {
    vm::reset_keeping(g_ro_ranges, g_nro_ranges);
    g_nknown = 0;
    register_file(g_cache.dev, g_cache.ino, cache_guest_path());
    for (int f = 0; f < g_nwr_files; ++f) {
      int fd = open(g_wr_files[f], O_RDONLY | O_CLOEXEC);
      if (fd < 0) fatal("open %s: %s", g_wr_files[f], strerror(errno));
      for (int m = 0; m < g_nwr_maps; ++m) {
        if (g_wr_maps[m].file_idx != f) continue;
        const WrMap& wm = g_wr_maps[m];
        void* r = mmap(reinterpret_cast<void*>(wm.addr), wm.size, to_host_prot(wm.init_prot),
                       MAP_PRIVATE | MAP_FIXED, fd, static_cast<off_t>(wm.file_off));
        if (r == MAP_FAILED)
          fatal("remap %s @%#llx: %s", g_wr_files[f], (unsigned long long)wm.addr, strerror(errno));
        vm::mark(wm.addr, wm.size, true);
      }
      close(fd);
    }
    ILOG(kLoad, "shared cache reused (%d ro ranges kept, %d wr maps from %d files)",
         g_nro_ranges, g_nwr_maps, g_nwr_files);
    return;
  }
  vm::reset();
  vm::clear_ro_cache_dirty();
  map_shared_cache(guest_dir);
}

#ifdef __x86_64__
// Tuxintosh: dyld_sim maps the shared cache of the iOS simulator itself, file by file, with
// mmap. Its libsystem_kernel has the same stubs as the one of macOS, and without a rewrite
// each system call of a simulator process takes the signal. When the guest maps the main
// file of a cache, this remembers where its libsystem_kernel is. When it maps the text of
// the file that holds that image, the stubs are rewritten as in patch_shared_cache_fast_syscall.
// The trampolines go at the end of the hole after that text, below the file's next mapping.
// dyld_sim maps the cache before it starts a second thread, so no thread runs the code.
namespace {
uint64_t g_guest_kernel_image = 0;
}

void note_code_mapping(uint64_t addr, uint64_t len, uint64_t off) {
  if (off != 0 || len < vm::kPage || memcmp(reinterpret_cast<const void*>(addr), "dyld_v1 ", 8) != 0) return;
  if (getenv("TUXINTOSH_NO_FAST_SYSCALL")) return;
  uint32_t maps[2], images[2];  // mappingOffset, mappingCount; imagesOffset, imagesCount
  memcpy(maps, reinterpret_cast<const void*>(addr + 0x10), sizeof maps);
  memcpy(images, reinterpret_cast<const void*>(addr + 0x1c0), sizeof images);
  if (maps[1] < 2 || maps[0] + 64ull > len) return;
  struct { uint64_t addr, size, file_off; uint32_t max_prot, init_prot; } text, after;
  memcpy(&text, reinterpret_cast<const void*>(addr + maps[0]), sizeof text);
  memcpy(&after, reinterpret_cast<const void*>(addr + maps[0] + sizeof text), sizeof after);
  // dyld_sim also maps a cache file where the file does not say: only the text of a cache at
  // its own address is rewritten.
  if (text.addr != addr || text.file_off != 0) return;
  if (images[1]) g_guest_kernel_image = cache_image(addr, "/usr/lib/system/libsystem_kernel.dylib", len);
  const uint64_t image = g_guest_kernel_image;
  if (!image || text.size > len || image < addr || image >= addr + text.size) return;
  g_guest_kernel_image = 0;

  std::vector<SyscallSite> sites;
  find_syscall_sites(image, sites);
  if (sites.empty()) return;
  const uint64_t tramp_len = fast_syscall_tramp_len(sites.size());
  const uint64_t tramp = vm::round_down(after.addr - tramp_len);
  if (after.addr <= text.addr + text.size || tramp < vm::round_up(text.addr + text.size) ||
      !sites_reach(sites, tramp, tramp_len) || !only_reserved(tramp, tramp + tramp_len)) {
    logf("ikernel: no room for the fast system call trampolines of a mapped cache");
    return;
  }
  emit_fast_syscall(sites, tramp);
  ILOG(kLoad, "fast system calls of a mapped cache: %zu sites, trampolines at %#llx", sites.size(),
       (unsigned long long)tramp);
}
#endif

void rewrite_tpidrro(uint64_t addr, uint64_t len) {
#ifdef __x86_64__
  // Tuxintosh: nothing to rewrite. The guest's thread pointer is the gs base.
  (void)addr;
  (void)len;
#else
  // mrs xN, tpidrro_el0 -> mov xN, x18 (guest thread pointer lives in x18);
  // mrs xN, tpidr_el0   -> mov xN, xzr (guest CPU 0; TPIDR_EL0 holds ThreadHost*).
  auto* w = reinterpret_cast<uint32_t*>(addr);
  uint64_t n = len / 4, hits = 0;
  for (uint64_t i = 0; i < n; ++i) {
    if ((w[i] & 0xFFFFFFE0u) == 0xD53BD060u) {
      w[i] = 0xAA1203E0u | (w[i] & 31);
      ++hits;
    } else if ((w[i] & kMrsTpidrMask) == kMrsTpidrEl0) {
      w[i] = kMovFromXzr | (w[i] & 31);
      ++hits;
    }
  }
  if (hits) {
    __builtin___clear_cache(reinterpret_cast<char*>(addr), reinterpret_cast<char*>(addr + len));
    ILOG(kLoad, "rewrote %llu tpidr reads at %#llx", (unsigned long long)hits, (unsigned long long)addr);
  }
#endif
}

// Tuxintosh: exec and spawn must reject a library before replacing the
// caller or returning a child PID. Inspect the same slice in both paths.
// The caller owns fd, and read_script_line handles the interpreter later.
static int image_header(int fd, uint32_t filetype, bool scripts, struct stat& st,
                        uint64_t& base, uint64_t& limit, macho::Header& header) {
  if (fstat(fd, &st) != 0) return darwin::err(errno);
  if (!S_ISREG(st.st_mode)) return 13;  // EACCES
  base = 0;
  limit = st.st_size > 0 ? static_cast<uint64_t>(st.st_size) : 0;
  auto read_at = [fd](void* buf, size_t len, uint64_t off) {
    ssize_t n;
    do {
      n = pread(fd, buf, len, static_cast<off_t>(off));
    } while (n < 0 && errno == EINTR);
    return n;
  };
  uint8_t h[macho::kHeaderSize];
  ssize_t got = read_at(h, sizeof h, 0);
  if (got < 0) return darwin::err(errno);
  if (scripts && got >= 2 && h[0] == '#' && h[1] == '!') return 0;
  if (got < 8) return 8;
  const uint32_t magic = be32(h);
  if (magic == 0xCAFEBABE || magic == 0xCAFEBABF) {
    const bool wide = magic == 0xCAFEBABF;
    const uint32_t n = be32(h + 4), stride = wide ? 32 : 20;
    const uint64_t file_size = limit;
    if (!n || n > 64 || 8 + n * stride > file_size) return 8;
    bool found = false;
    for (uint32_t i = 0; i < n; ++i) {
      uint8_t arch[32];
      if (read_at(arch, stride, 8 + i * stride) != stride) return 8;
      if (be32(arch) != macho::kCpuTypeNative) continue;
      const uint64_t off = wide ? be64(arch + 8) : be32(arch + 8);
      const uint64_t size = wide ? be64(arch + 16) : be32(arch + 12);
      if (off > file_size || size > file_size - off) continue;
      // Keep the existing preference for the native arm64e slice on arm64.
      const bool preferred = macho::kCpuTypeNative == macho::kCpuTypeArm64 &&
                             (be32(arch + 4) & 0x00ffffff) == 2;
      if (!found || preferred) {
        base = off;
        limit = size;
        found = true;
        if (preferred || macho::kCpuTypeNative == macho::kCpuTypeX86_64 || !identity::mac()) break;
      }
    }
    if (!found) return 86;
    if (limit < sizeof h) return 8;
    got = read_at(h, sizeof h, base);
    if (got < 0) return darwin::err(errno);
  }
  if (got < 8 || rd<uint32_t>(h) != macho::kMagic64) return 8;
  if (rd<uint32_t>(h + 4) != macho::kCpuTypeNative) return 86;
  if (got != sizeof h) return 8;
  header = macho::parse_header(h);
  if (header.filetype != filetype || !macho::commands_in_file(header.sizeofcmds, limit) ||
      header.ncmds > header.sizeofcmds / macho::kCommandHeaderSize) return 8;
  return 0;
}

static constexpr uint64_t kMainStackTop = 0x170000000ull;

#ifdef __x86_64__
static constexpr uint64_t kMaxMainStack = 64ull << 20;

// Some linkers (including Go's) use a small __PAGEZERO. The guest VM starts
// at 4 GiB, so mapping each segment at its preferred address would discard
// the Mach header and possibly the entire image. Move the whole PIE by one
// delta and let dyld apply its normal rebases against the original header.
static int executable_slide(const macho::Header& header, const uint8_t* cmds, uint64_t limit,
                            uint64_t* slide) {
  uint64_t preferred = UINT64_MAX, low = UINT64_MAX, high = 0, guard = 0;
  bool dyld = false;
  for (uint32_t i = 0, off = 0; i < header.ncmds; ++i) {
    uint32_t cmd, size = macho::command_at(cmds, header.sizeofcmds, off, &cmd);
    if (!size) return 8;
    const uint8_t* c = cmds + off;
    off += size;
    if (cmd == 0xe /* LC_LOAD_DYLINKER */ && size >= 12) dyld = true;
    if (cmd != 0x19 /* LC_SEGMENT_64 */) continue;
    if (size < 72) return 8;
    const uint64_t addr = rd<uint64_t>(c + 24), mem = rd<uint64_t>(c + 32);
    if (!mem) continue;  // File-only data, e.g. Go's __DWARF, is never mapped.
    const uint64_t pos = rd<uint64_t>(c + 40), bytes = rd<uint64_t>(c + 48);
    if (!pos && bytes) {
      if (preferred != UINT64_MAX) return 8;
      if (addr >= vm::kGuestLo) return 0;  // Normal image, keep its layout.
      if (!(header.flags & 0x200000 /* MH_PIE */) ||
          bytes < macho::kHeaderSize + uint64_t(header.sizeofcmds)) return 8;
      preferred = addr;
    }
    if (!addr && !bytes && !rd<uint32_t>(c + 60)) {
      guard = std::max(guard, mem);
      continue;
    }
    if (addr != vm::round_down(addr) || addr >= vm::kGuestHi || mem > vm::kGuestHi - addr ||
        bytes > mem || pos > limit || bytes > limit - pos) return 8;
    low = std::min(low, addr);
    high = std::max(high, addr + mem);
  }
  // Only dyld can rebase the image. Keep the null guard outside the mapped
  // span and leave room for the largest main stack and its guard page.
  if (!dyld || preferred == UINT64_MAX || low != preferred || guard > preferred) return 8;
  constexpr uint64_t stack_guard = kMainStackTop - kMaxMainStack - vm::kPage;
  if (high - low > stack_guard - vm::kGuestLo || !vm::is_free(vm::kGuestLo, high - low)) return 12;
  *slide = vm::kGuestLo - preferred;
  return 0;
}
#endif

static int map_macho(const char* guest_path, uint32_t filetype, Image* out) {
  char host[path::kMax];
  if (int e = path::resolve(guest_path, true, host)) return e;
#ifdef __x86_64__
  int fd = filetype == 2 ? open_session_image(guest_path, host, hostlink::g_dual_panel)
                         : open(host, O_RDONLY | O_CLOEXEC);
#else
  int fd = open(host, O_RDONLY | O_CLOEXEC);
#endif
  if (fd < 0) return darwin::err(errno);
  struct stat st;
  uint64_t base, limit;
  macho::Header header;
  if (int e = image_header(fd, filetype, false, st, base, limit, header)) {
    close(fd);
    return e;
  }
  if (base) ILOG(kLoad, "fat %s: slice at %#llx+%#llx", guest_path,
                 (unsigned long long)base, (unsigned long long)limit);
  uint32_t ncmds = header.ncmds, sizeofcmds = header.sizeofcmds;
  std::vector<uint8_t> command_bytes(sizeofcmds);
  uint8_t* cmds = command_bytes.data();
  if (pread(fd, cmds, sizeofcmds, static_cast<off_t>(base) + macho::kHeaderSize) !=
      static_cast<ssize_t>(sizeofcmds)) { close(fd); return 8; }
  uint64_t mh = 0, entry = 0;
  uint32_t platform = 0;
  bool loads_dyld = false;
  uint64_t stack_size = 0;
  const long host_page = sysconf(_SC_PAGESIZE);
  // dyld is linked at 0: slide it to a free range above the executable, as XNU does.
  uint64_t slide = 0, dyld_tramp = 0;
#ifdef __x86_64__
  if (filetype == 2) {
    if (int e = executable_slide(header, cmds, limit, &slide)) { close(fd); return e; }
  }
#endif
  if (filetype == 7) {
    uint64_t total = 0;
    for (uint32_t i = 0, off = 0; i < ncmds; ++i) {
      uint32_t cmd, size = macho::command_at(cmds, sizeofcmds, off, &cmd);
      if (!size) { close(fd); return 8; }
      if (cmd == 0x19 /* LC_SEGMENT_64 */) {
        if (size < 72 /* sizeof(segment_command_64) */) { close(fd); return 8; }
        uint64_t end = rd<uint64_t>(cmds + off + 24) + rd<uint64_t>(cmds + off + 32);
        if (end > total) total = end;
      }
      off += size;
    }
    uint64_t aligned_total = vm::round_up(total);
    slide = vm::allocate(aligned_total + vm::kPage, 0x104000000ull);
    if (!slide) { close(fd); return 12; }
    dyld_tramp = slide + aligned_total;
  }
  for (uint32_t i = 0, off = 0; i < ncmds; ++i) {
    uint32_t cmd, size = macho::command_at(cmds, sizeofcmds, off, &cmd);
    if (!size) { close(fd); return 8; }
#ifdef __x86_64__
    if (filetype == 2)
      out->media_link = std::max(out->media_link, static_cast<uint8_t>(video::mediaLink(cmd, cmds + off, size)));
#endif
    if (cmd == 0x32 /* LC_BUILD_VERSION */ && size >= 12) {
      platform = rd<uint32_t>(cmds + off + 8);
    } else if (cmd == 0x24 /* LC_VERSION_MIN_MACOSX */ && size >= 16 && !platform) {
      platform = 1;  // macOS targets before LC_BUILD_VERSION
    } else if (cmd == 0xe /* LC_LOAD_DYLINKER */) {
      if (size < 12) { close(fd); return 8; }
      loads_dyld = true;
    } else if (cmd == 0x80000028 /* LC_MAIN */ && size >= 24) {
      stack_size = rd<uint64_t>(cmds + off + 16);
    }
#ifdef __x86_64__
    // Tuxintosh: x86_THREAD_STATE64 (flavor 4): rip after rax..r15.
    if (cmd == 0x5 /* LC_UNIXTHREAD */ && size >= 16 + 21 * 8 && rd<uint32_t>(cmds + off + 8) == 4) {
      entry = rd<uint64_t>(cmds + off + 16 + 16 * 8) + slide;
    }
#else
    if (cmd == 0x5 /* LC_UNIXTHREAD */ && size >= 16 + 34 * 8 /* flavor, count, ARM_THREAD_STATE64 */ &&
        rd<uint32_t>(cmds + off + 8) == 6 /* ARM_THREAD_STATE64 */) {
      entry = rd<uint64_t>(cmds + off + 16 + 32 * 8) + slide;  // pc after x0..x28, fp, lr, sp
    }
#endif
    if (cmd == 0x19 /* LC_SEGMENT_64 */) {
      if (size < 72 /* sizeof(segment_command_64) */) { close(fd); return 8; }
      const uint8_t* c = cmds + off;
      char name[17] = {};
      memcpy(name, c + 8, 16);
      uint64_t vmaddr = rd<uint64_t>(c + 24) + slide, vmsize = rd<uint64_t>(c + 32);
      uint64_t fileoff = rd<uint64_t>(c + 40), filesize = rd<uint64_t>(c + 48);
      uint32_t initprot = rd<uint32_t>(c + 60);
      if (vmsize && vmaddr >= vm::kGuestLo) {
        if (!vm::range_in_guest(vmaddr, vmsize)) { close(fd); return 8; }
        uint64_t mapped = 0;
        if (filesize) {
          if (base && (fileoff > limit || filesize > limit - fileoff)) { close(fd); return 8; }
          mapped = (filesize + host_page - 1) & ~(host_page - 1);
          int prot = to_host_prot(initprot) | (initprot ? PROT_READ : 0);
          void* r = mmap(reinterpret_cast<void*>(vmaddr), mapped, prot | PROT_WRITE,
                         MAP_PRIVATE | MAP_FIXED, fd, static_cast<off_t>(base + fileoff));
          if (r == MAP_FAILED) { close(fd); return darwin::err(errno); }
          if (mapped > filesize) memset(reinterpret_cast<void*>(vmaddr + filesize), 0, mapped - filesize);
          if (initprot & 4) {
            rewrite_tpidrro(vmaddr, filesize);
#ifndef __x86_64__  // Tuxintosh: no fast path yet
            if (filetype == 7 && dyld_tramp) {
              // Rewrite standalone /usr/lib/dyld's svc #0x80 sites to the adjacent trampoline page.
              auto* w = reinterpret_cast<uint32_t*>(vmaddr);
              uint64_t nw = filesize / 4;
              std::vector<uint64_t> sites;
              for (uint64_t k = 0; k + 1 < nw; ++k) {
                if (w[k] == kSvcInsn && is_safe_svc_next(w[k + 1])) sites.push_back(vmaddr + k * 4);
              }
              constexpr size_t kMaxOnePage = (vm::kPage - 0x20) / 24;
              if (!sites.empty() && sites.size() <= kMaxOnePage &&
                  emit_svc_trampoline(dyld_tramp, vm::kPage, sites)) {
                for (size_t k = 0; k < sites.size(); ++k) {
                  uint32_t b_insn = 0;
                  if (encode_b(sites[k], dyld_tramp + 0x20 + k * 16, &b_insn)) {
                    *reinterpret_cast<uint32_t*>(sites[k]) = b_insn;
                  }
                }
                __builtin___clear_cache(reinterpret_cast<char*>(vmaddr),
                                        reinterpret_cast<char*>(vmaddr + filesize));
                ILOG(kLoad, "fast-svc: patched %zu svc sites in dyld @%#llx", sites.size(),
                     (unsigned long long)dyld_tramp);
                dyld_tramp = 0;  // consumed
              }
            }
#endif
          }
          mprotect(r, mapped, prot);
          if (fileoff == 0) mh = vmaddr;
        }
        if (vmsize > mapped) {
          void* r = mmap(reinterpret_cast<void*>(vmaddr + mapped), vmsize - mapped,
                         to_host_prot(initprot), MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
          if (r == MAP_FAILED) { close(fd); return darwin::err(errno); }
        }
        vm::mark(vmaddr, vmsize, true);
        ILOG(kLoad, "exe %s %#llx+%#llx prot %u", name, (unsigned long long)vmaddr,
             (unsigned long long)vmsize, initprot);
      }
    }
    off += size;
  }
#ifdef __x86_64__
  // Tuxintosh: use the descriptor that supplied the mapped image.
  if (mh && filetype == 2 && platform == 1)
    out->accounting_login = tuxintosh::accounting::image(fd, guest_path, host);
#endif
  // Use exactly the open Mach-O that supplied the executable mappings.
  // A later path lookup can name a different build after an atomic update.
  if (mh && filetype == 2) trap::capture_signature(fd, st, guest_path);
  close(fd);
  if (!mh) return 8;
  out->mh = mh;
  out->entry = entry;
  out->loads_dyld = loads_dyld;
  out->stack_size = stack_size;
  if (!platform) platform = 2;  // PLATFORM_IOS default
  out->platform = platform;
  if (filetype == 2 && platform) g_platform = platform;
  const uint32_t dev = static_cast<uint32_t>(trap::volume_dev(host));
  register_file(dev, st.st_ino, guest_path);
  out->dev = dev;
  out->ino = st.st_ino;
  return 0;
}

bool executable_slice(int fd, uint64_t& base, uint64_t& length) {
  struct stat st;
  macho::Header header;
  return image_header(fd, 2 /* MH_EXECUTE */, false, st, base, length, header) == 0;
}

int bad_arch(const char* host_path) {
  // Tuxintosh: preflight without executing, mapping or changing guest state.
  int fd = open(host_path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0) return darwin::err(errno);
  struct stat st;
  uint64_t base, limit;
  macho::Header header;
  const int result = image_header(fd, 2 /* MH_EXECUTE */, true, st, base, limit, header);
  close(fd);
  return result;
}

int map_executable(const char* guest_path, Image* out) { return map_macho(guest_path, 2, out); }
int map_dylinker(const char* guest_path, Image* out) { return map_macho(guest_path, 7, out); }

uint64_t build_stack(const Image& exe, const char* guest_path, int argc, const char* const* argv,
                     const char* const* envp, uint64_t* stack_lo, uint64_t* stack_hi, uint32_t main_thread_port) {
  constexpr uint64_t kTop = kMainStackTop;
  uint64_t size = 8 << 20;
#ifdef __x86_64__
  // Expand a Mac program's main stack for the linker's -stack_size.
  // Keep at least the default for arguments and dyld. Bound before rounding
  // (i386/vmparam.h: DFLSSIZ 8 MiB, MAXSSIZ 64 MiB) and retain the guard.
  if (exe.platform == 1 && exe.stack_size > size) {
    uint64_t requested = vm::round_up(std::min(exe.stack_size, kMaxMainStack));
    if (vm::is_free(kTop - requested - vm::kPage, requested + vm::kPage))
      size = requested;
  }
#endif
  uint64_t lo = kTop - size;
  if (!vm::is_free(lo - vm::kPage, size + vm::kPage)) fatal("stack range taken");
  vm::mark(lo - vm::kPage, size + vm::kPage, true);  // guard page stays PROT_NONE
  if (mmap(reinterpret_cast<void*>(lo), size, PROT_READ | PROT_WRITE,
           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
    fatal("stack: %s", strerror(errno));
  *stack_lo = lo;
  *stack_hi = kTop;

  uint64_t rnd[6];
  getrandom(rnd, sizeof rnd, 0);
  char exec_apple[path::kMax + 32];
  snprintf(exec_apple, sizeof exec_apple, "executable_path=%s", guest_path);
  char apple[12][160];
  int napple = 0;
  snprintf(apple[napple++], 160, "ptr_munge=0x%llx", (unsigned long long)rnd[0]);
  snprintf(apple[napple++], 160, "main_stack=0x%llx,0x%llx,0x%llx,0x%llx",
           (unsigned long long)kTop, (unsigned long long)size, (unsigned long long)lo, 0ull);
  snprintf(apple[napple++], 160, "executable_file=0x%llx,0x%llx", (unsigned long long)exe.dev,
           (unsigned long long)exe.ino);
  snprintf(apple[napple++], 160, "dyld_file=0x%llx,0x%llx", (unsigned long long)g_cache.dev,
           (unsigned long long)g_cache.ino);
  snprintf(apple[napple++], 160, "executable_cdhash=%040llx", 0ull);
  snprintf(apple[napple++], 160, "executable_boothash=%040llx", 0ull);
#ifndef __x86_64__  // Tuxintosh
  snprintf(apple[napple++], 160, "arm64e_abi=os");
#endif
  snprintf(apple[napple++], 160, "th_port=0x%x", main_thread_port);
  snprintf(apple[napple++], 160, "stack_guard=0x%llx", (unsigned long long)(rnd[1] & ~0xFFull));
  snprintf(apple[napple++], 160, "malloc_entropy=0x%llx,0x%llx", (unsigned long long)rnd[2],
           (unsigned long long)rnd[3]);

#ifdef __x86_64__
  // Keep this selection local to one Intel app's launch. Leave dyld policy,
  // explicit loader settings, and all other guest programs alone.
  std::vector<const char*> compatible;
  const char* binding = nullptr;
  if (exe.platform == 1) {
    auto driver = video::driverFor(guest_path, static_cast<video::MediaLink>(exe.media_link), argc, argv, envp);
    binding = video::driverBinding(driver, envp);
  }
  if (binding) {
    for (auto p = envp; p && *p; ++p) compatible.push_back(*p);
    compatible.push_back(binding);
    compatible.push_back(nullptr);
    envp = compatible.data();
  }
#endif
  int nenv = 0;
  while (envp && envp[nenv]) ++nenv;

  // Strings at the top, then the pointer block below them.
  // Tuxintosh: the strings go up in memory in the order argv, envp, apple, as XNU puts them.
  // libuv takes argv[0] to the end of the last argument as one block, and clears it when a
  // program sets its title (npm does). With the strings in the other order, the size is wrong.
  uint64_t sp = kTop;
  for (int i = 0; i < argc; ++i) sp -= strlen(argv[i]) + 1;
  for (int i = 0; i < nenv; ++i) sp -= strlen(envp[i]) + 1;
  sp -= strlen(exec_apple) + 1;
  for (int i = 0; i < napple; ++i) sp -= strlen(apple[i]) + 1;
  const uint64_t strings = sp;
  uint64_t next = strings;
  auto push_str = [&](const char* s) {
    size_t n = strlen(s) + 1;
    uint64_t at = next;
    next += n;
    memcpy(reinterpret_cast<void*>(at), s, n);
    return at;
  };
  uint64_t* ptrs = static_cast<uint64_t*>(alloca(sizeof(uint64_t) * (argc + nenv + napple + 8)));
  int np = 0;
  ptrs[np++] = exe.mh;
  ptrs[np++] = static_cast<uint64_t>(argc);
  for (int i = 0; i < argc; ++i) ptrs[np++] = push_str(argv[i]);
  ptrs[np++] = 0;
  for (int i = 0; i < nenv; ++i) ptrs[np++] = push_str(envp[i]);
  ptrs[np++] = 0;
  ptrs[np++] = push_str(exec_apple);
  for (int i = 0; i < napple; ++i) ptrs[np++] = push_str(apple[i]);
  ptrs[np++] = 0;
  sp &= ~15ull;
  sp -= np * 8;
  sp &= ~15ull;
  memcpy(reinterpret_cast<void*>(sp), ptrs, np * 8);
  return sp;
}

}  // namespace idroid::loader
