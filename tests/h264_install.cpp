// SPDX-License-Identifier: GPL-3.0-or-later
// Synthetic filesystem. Do not use an installed Mac root here.
#include "h264_bundle.h"
#include <cassert>
#include <filesystem>
#include <fstream>
#include <string_view>

namespace fs = std::filesystem;
namespace idroid::trap {
// File integrity is tested separately. Exercise the filesystem guard with
// a pattern fixture in place of the pinned driver.
bool matches_digest(const uint8_t* data, size_t len, const char* expected) {
  return strlen(expected) == 64 && (!len || data[0] == 42);
}
}

int main() {
  using tuxintosh::h264::File;
  using tuxintosh::h264::files;
  using tuxintosh::h264::prepared;
  const char* root = "./guest";
  assert(!fs::exists(root));
  assert(!prepared(root));
  for (const auto& f : files) {
    assert(!prepared(root));
    auto path = root / fs::path(f.path);
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << std::string(f.size, '*');
    assert(chmod(path.c_str(), f.mode) == 0);
  }
  assert(prepared(root));
  auto pref = root / fs::path(files[4].path);
  fs::create_hard_link(pref, "linked");
  assert(!prepared(root));
  fs::remove("linked");
  auto p = pref.parent_path();
  fs::rename(p, p.string()+".real");
  fs::create_directory_symlink("Preferences.real", p);
  assert(!prepared(root));
  fs::remove(p);
  fs::rename(p.string()+".real", p);
  assert(prepared(root));
  auto alt = fs::path(root) / "Library/GPUBundles";
  fs::create_directories(alt);
  assert(prepared(root));
  fs::create_symlink("missing", alt / "reims-graphics.bundle");
  assert(!prepared(root));
  fs::remove(alt / "reims-graphics.bundle");
  assert(prepared(root));
  auto copy_bundle = [&](const char* bundle, const File& f) {
    auto rel = fs::path(f.path).lexically_relative("System/Library/Extensions/reims-graphics.bundle");
    auto dst = alt / bundle / rel;
    fs::create_directories(dst.parent_path());
    fs::copy_file(root / fs::path(f.path), dst, fs::copy_options::overwrite_existing);
    chmod(dst.c_str(), f.mode);
    return dst;
  };
  for (size_t i = 0; i < 4; ++i) copy_bundle("reims-graphics.bundle", files[i]);
  auto hevc = alt / "AppleIntelSKLGraphicsVADriver.bundle/Contents/MacOS/AppleIntelSKLGraphicsVADriver";
  fs::create_directories(hevc.parent_path());
  fs::copy_file(root / fs::path(files[1].path), hevc, fs::copy_options::overwrite_existing);
  chmod(hevc.c_str(), files[1].mode);
  assert(prepared(root));
  std::fstream(hevc, std::ios::in | std::ios::out).put('!');
  assert(!prepared(root));
  std::ofstream(hevc, std::ios::binary) << std::string(files[1].size, '*');
  assert(prepared(root));
  fs::remove_all(alt);
  assert(prepared(root));
  assert(chmod(pref.c_str(), 0666) == 0);
  assert(!prepared(root));
  assert(chmod(pref.c_str(), 0644) == 0);
  std::fstream(pref, std::ios::in | std::ios::out).put('!');
  assert(!prepared(root));
  std::ofstream(pref) << '*';
  assert(!prepared(root));
  fs::remove(pref);
  assert(mkfifo(pref.c_str(),0600) == 0);
  assert(!prepared(root));
}
