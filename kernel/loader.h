// SPDX-License-Identifier: GPL-3.0-or-later

// Builds a guest process image: the shared cache, the commpages, the main executable and
// the initial stack dyld expects (KernelArgs).
#pragma once
#include <cstdint>

namespace idroid::loader {

struct SharedCache {
  uint64_t base = 0;   // mapped address of the first subcache header
  uint64_t size = 0;   // shared region size (end of the last mapping - base)
  uint8_t uuid[16] = {};
  uint64_t dyld_entry = 0;  // dyldInCacheEntry
  uint64_t dyld_mh = 0;     // dyldInCacheMH
  uint64_t dev = 0, ino = 0;
  uint64_t dynamic_offset = 0, dynamic_size = 0;
};
extern SharedCache g_cache;
extern uint32_t g_platform;  // target platform: 1 macOS, 2 iOS
inline bool is_macos() { return g_platform == 1; }

// (device, inode) -> guest path for the files the kernel opened itself (fsgetpath).
void register_file(uint64_t dev, uint64_t ino, const char* guest_path);
const char* known_path(uint64_t dev, uint64_t ino);

// Maps every subcache found in the guest directory with the cache (resolved under the
// root). Fatal on failure.
// The guest directory of the firmware's shared cache (the OS cryptex's, or the System
// volume's where the firmware has no cryptex).
const char* shared_cache_dir();
// Tuxintosh: the subtype of the processor that the guest is told it runs on (host_info,
// hw.cpusubtype), which is how dyld chooses the cache's name.
int guest_cpu_subtype();
void map_shared_cache(const char* guest_dir);
// Resets guest VM and prepares the shared cache for a fresh exec: when this process
// inherited pristine read-only/RX shared cache mappings, keeps them intact and only
// remaps the writable subcache data segments; otherwise performs a full vm::reset +
// map_shared_cache.
void reset_and_map_shared_cache(const char* guest_dir);

// Return the file offset and length of the native MH_EXECUTE slice chosen
// by the loader. This is metadata only. The caller keeps ownership of fd.
bool executable_slice(int fd, uint64_t& base, uint64_t& length);

struct Image {
  uint8_t media_link = 0;  // strongest media dependency of this Mach-O slice
  bool accounting_login = false;  // Tuxintosh: measured executable, never a process name
  uint64_t mh = 0;  // address of the image's mach_header_64
  uint64_t entry = 0;  // LC_UNIXTHREAD pc, slid
  bool loads_dyld = false;  // LC_LOAD_DYLINKER, including pre-LC_MAIN executables
  uint64_t stack_size = 0;  // LC_MAIN request, zero means default
  uint64_t dev = 0, ino = 0;
  uint32_t platform = 2;  // build or legacy platform (default PLATFORM_IOS)
};
// Maps /usr/lib/dyld (MH_DYLINKER) at a slide. Returns 0 or a Darwin errno.
int map_dylinker(const char* guest_path, Image* out);
// Rewrites `mrs xN, tpidrro_el0` to `mov xN, x18` in a writable code range.
void rewrite_tpidrro(uint64_t addr, uint64_t len);
#ifdef __x86_64__
// Tuxintosh: the guest mapped code from a file at addr (len bytes, file offset off). If it is
// the shared cache of the iOS simulator, rewrites its system call stubs (loader.cpp).
void note_code_mapping(uint64_t addr, uint64_t len, uint64_t off);
#endif
// Maps a thin or fat arm64/arm64e MH_EXECUTE. Returns 0 or a Darwin errno.
int map_executable(const char* guest_path, Image* out);
// Tuxintosh: before execve or posix_spawn, reject unrecognized images (ENOEXEC)
// and incompatible Mach-O architectures (EBADARCH). Script lines are checked
// separately by read_script_line. Full mapping validation remains in map_macho.
int bad_arch(const char* host_path);

// Allocates the main thread's stack and writes KernelArgs:
//   [mh] [argc] argv... 0 envp... 0 apple... 0
// Returns the initial sp.
uint64_t build_stack(const Image& exe, const char* guest_path, int argc, const char* const* argv,
                     const char* const* envp, uint64_t* stack_lo, uint64_t* stack_hi, uint32_t main_thread_port);

}  // namespace idroid::loader
