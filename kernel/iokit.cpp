// SPDX-License-Identifier: GPL-3.0-or-later

#include "identity.h"
#include "iokit.h"
#include "mac_context.h"
#include "registry_search.h"
#ifdef __x86_64__
#include "pc_hardware.h"  // Tuxintosh: validated physical monitor dimensions.
#endif

#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <ctime>
#include <fcntl.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include "battery.h"
#include "commpage.h"
#include "gpu.h"
#include "gl_drawable.h"
#include "h264_caps.h"
#include "h264_registry.h"
#include "hostlink.h"
#include "iosurface.h"
#include "ipc.h"
#include "lock.h"
#include "log.h"
#include "object_list.h"
#include "path.h"
#include "proc.h"
#include "shm.h"
#include "signals.h"
#include "shm.h"
#include "vm.h"

namespace idroid::iokit {

// Optional CLI override for the built-in panel geometry (--panel WxH[@PPI]); 0 falls back to identity::get().
uint32_t g_panel_width = 0;
uint32_t g_panel_height = 0;
uint32_t g_panel_ppi = 0;
int g_touch_rotate = 0;
bool g_enable_battery = false;

namespace {
std::atomic<bool>* g_panel_on;
}

void init_panel_power() {
  // As iBoot leaves the display. All IOMobileFramebuffer clients see the same panel.
  g_panel_on = new (shm::alloc(sizeof(*g_panel_on))) std::atomic<bool>(true);
}

namespace {

// Whether this process has met `key` before: for a diagnostic that says the same thing each
// time it is asked. (No lock: a fork may come at any moment. With no room left: no.)
bool said_before(uint64_t key) {
  static std::atomic<uint64_t> seen[512];
  key |= 1;
  for (uint32_t k = 0; k < 8; ++k) {
    std::atomic<uint64_t>& slot = seen[(key + k) % 512];
    uint64_t have = slot.load(std::memory_order_relaxed);
    if (have == key) return true;
    if (!have && slot.compare_exchange_strong(have, key)) return false;
    if (have == key) return true;
  }
  return false;
}

using mig::Kobj;
using mig::ReplySpec;
using mig::Request;

constexpr int32_t kIOReturnBadArgument = static_cast<int32_t>(0xe00002c2);
constexpr int32_t kIOReturnUnsupported = static_cast<int32_t>(0xe00002c7);
constexpr int32_t kIOReturnNotFound = static_cast<int32_t>(0xe00002f0);
constexpr int32_t kIOReturnNoResources = static_cast<int32_t>(0xe00002be);
constexpr int32_t kIOReturnIPCError = static_cast<int32_t>(0xe00002bf);
constexpr int32_t kIOReturnNoDevice = static_cast<int32_t>(0xe00002c0);
constexpr int32_t kIOReturnNoMemory = static_cast<int32_t>(0xe00002bd);
constexpr int32_t kIOReturnNoSpace = static_cast<int32_t>(0xe00002db);
constexpr uint32_t kWrappedKeyMagic = 0x574b4449;  // 'IDKW': AppleKeyStore wrapped keys

// The built-in panel the framebuffer service reports: CLI --panel override or the root's device (identity.h).
#define kPanelWidth (g_panel_width ? g_panel_width : identity::get().panel_width)
#define kPanelHeight (g_panel_height ? g_panel_height : identity::get().panel_height)
#define kPanelPpi (g_panel_ppi ? g_panel_ppi : identity::get().panel_ppi)

// ---- values (OSObject trees) ---------------------------------------------------------------

struct Value {
  enum T : uint8_t { kNone, kDict, kArray, kSet, kNumber, kString, kData, kBool } t = kNone;
  uint64_t num = 0;
  uint32_t bits = 64;
  bool b = false;
  std::string s;  // string or data bytes
  std::vector<std::pair<std::string, Value>> dict;
  std::vector<Value> arr;

  const Value* get(const char* key) const {
    for (const auto& kv : dict)
      if (kv.first == key) return &kv.second;
    return nullptr;
  }

  // IOKit's serializer marks a floating-point CFNumber by its size, 63 bits for a double and
  // 31 for a float, and sends its bits as they are (Flutter gives an IOSurface's width and
  // height as doubles).
  bool is_float() const { return bits == 63 || bits == 31; }

  // The number's value as a double.
  double real() const {
    if (bits == 63) {
      double d;
      memcpy(&d, &num, 8);
      return d;
    }
    if (bits == 31) {
      float f;
      memcpy(&f, &num, 4);
      return f;
    }
    return static_cast<double>(static_cast<int64_t>(num));
  }

  // The number as an integer: a floating-point one truncated toward zero, and one out of range
  // (or NaN) the largest, which no size or count is.
  uint64_t integer() const {
    if (!is_float()) return num;
    double d = real();
    return d > -9.2e18 && d < 9.2e18 ? static_cast<uint64_t>(static_cast<int64_t>(d)) : UINT64_MAX;
  }
};

bool equal(const Value& a, const Value& b) {
  if (a.t != b.t) {
    // a string matches data holding the same bytes (device tree properties are data)
    auto bytes = [](const Value& v, std::string* out) {
      if (v.t == Value::kString) { *out = v.s; return true; }
      if (v.t == Value::kData) {
        *out = v.s;
        while (!out->empty() && out->back() == 0) out->pop_back();
        return true;
      }
      return false;
    };
    std::string x, y;
    return bytes(a, &x) && bytes(b, &y) && x == y;
  }
  switch (a.t) {
    case Value::kNumber: return a.is_float() || b.is_float() ? a.real() == b.real() : a.num == b.num;
    case Value::kBool: return a.b == b.b;
    case Value::kString: case Value::kData: return a.s == b.s;
    case Value::kArray: case Value::kSet:
      if (a.arr.size() != b.arr.size()) return false;
      for (size_t i = 0; i < a.arr.size(); ++i)
        if (!equal(a.arr[i], b.arr[i])) return false;
      return true;
    case Value::kDict:
      if (a.dict.size() != b.dict.size()) return false;
      for (const auto& kv : a.dict) {
        const Value* o = b.get(kv.first.c_str());
        if (!o || !equal(kv.second, *o)) return false;
      }
      return true;
    default: return true;
  }
}

// OSSerializeBinary.
class BinParser {
 public:
  BinParser(const uint8_t* p, size_t n) : p_(p), n_(n) {}
  bool parse(Value* out) {
    if (n_ < 4 || (p_[0] != 0xd3 && p_[0] != 0xd4)) return false;
    pos_ = 4;
    bool end;
    return one(out, &end);
  }

 private:
  bool word(uint32_t* w) {
    if (pos_ + 4 > n_) return false;
    memcpy(w, p_ + pos_, 4);
    pos_ += 4;
    return true;
  }
  bool one(Value* v, bool* end) {
    uint32_t key;
    if (!word(&key)) return false;
    uint32_t type = key & 0x7F000000u, len = key & 0x00FFFFFFu;
    *end = key & 0x80000000u;
    size_t padded = (len + 3) & ~3u;
    size_t my_index = objs_.size();
    objs_.emplace_back();
    switch (type) {
      case 0x01000000: case 0x02000000: case 0x03000000: {
        v->t = type == 0x01000000 ? Value::kDict : type == 0x02000000 ? Value::kArray : Value::kSet;
        bool e = len == 0;
        while (!e) {
          if (v->t == Value::kDict) {
            Value k;
            bool ke;
            if (!one(&k, &ke)) return false;
            Value val;
            if (!one(&val, &e)) return false;
            std::string ks = k.s;
            if (k.t == Value::kString && !ks.empty() && ks.back() == 0) ks.pop_back();
            v->dict.emplace_back(ks, std::move(val));
          } else {
            Value val;
            if (!one(&val, &e)) return false;
            v->arr.push_back(std::move(val));
          }
        }
        break;
      }
      case 0x04000000:  // number: len = bits, 8 bytes follow
        if (pos_ + 8 > n_) return false;
        v->t = Value::kNumber;
        v->bits = len;
        memcpy(&v->num, p_ + pos_, 8);
        pos_ += 8;
        break;
      case 0x08000000:  // symbol (length includes the NUL)
        if (pos_ + padded > n_) return false;
        v->t = Value::kString;
        v->s.assign(reinterpret_cast<const char*>(p_ + pos_), len ? len - 1 : 0);
        pos_ += padded;
        break;
      case 0x09000000:  // string
      case 0x0A000000:  // data
        if (pos_ + padded > n_) return false;
        v->t = type == 0x09000000 ? Value::kString : Value::kData;
        v->s.assign(reinterpret_cast<const char*>(p_ + pos_), len);
        pos_ += padded;
        break;
      case 0x0B000000:
        v->t = Value::kBool;
        v->b = len != 0;
        break;
      case 0x0C000000:  // reference to an earlier object
        if (len >= my_index) return false;
        *v = objs_[len];
        objs_.pop_back();
        return true;
      default:
        return false;
    }
    objs_[my_index] = *v;
    return true;
  }
  const uint8_t* p_;
  size_t n_, pos_ = 0;
  std::vector<Value> objs_;
};

void ser(std::vector<uint8_t>& o, const Value& v, bool last) {
  auto word = [&](uint32_t w) { o.insert(o.end(), reinterpret_cast<uint8_t*>(&w), reinterpret_cast<uint8_t*>(&w) + 4); };
  auto bytes = [&](const void* p, size_t n) {
    o.insert(o.end(), static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n);
    while (o.size() & 3) o.push_back(0);
  };
  uint32_t e = last ? 0x80000000u : 0;
  switch (v.t) {
    case Value::kDict: {
      word(0x01000000u | e | static_cast<uint32_t>(v.dict.size()));
      for (size_t i = 0; i < v.dict.size(); ++i) {
        word(0x08000000u | static_cast<uint32_t>(v.dict[i].first.size() + 1));
        bytes(v.dict[i].first.c_str(), v.dict[i].first.size() + 1);
        ser(o, v.dict[i].second, i + 1 == v.dict.size());
      }
      break;
    }
    case Value::kArray: case Value::kSet:
      word((v.t == Value::kArray ? 0x02000000u : 0x03000000u) | e | static_cast<uint32_t>(v.arr.size()));
      for (size_t i = 0; i < v.arr.size(); ++i) ser(o, v.arr[i], i + 1 == v.arr.size());
      break;
    case Value::kNumber:
      word(0x04000000u | e | v.bits);
      bytes(&v.num, 8);
      break;
    case Value::kString:
      word(0x09000000u | e | static_cast<uint32_t>(v.s.size()));
      bytes(v.s.data(), v.s.size());
      break;
    case Value::kData:
      word(0x0A000000u | e | static_cast<uint32_t>(v.s.size()));
      bytes(v.s.data(), v.s.size());
      break;
    case Value::kBool:
      word(0x0B000000u | e | (v.b ? 1 : 0));
      break;
    default:
      word(0x0A000000u | e);
      break;
  }
}

std::vector<uint8_t> serialize(const Value& v) {
  std::vector<uint8_t> o = {0xd3, 0, 0, 0};
  ser(o, v, true);
  return o;
}

#include "surface_values.inc"

// IOKit's XML (OSSerialize): no plist wrapper.
void xml(std::string& o, const Value& v) {
  auto esc = [&](const std::string& s) {
    for (char ch : s) {
      if (ch == '<') o += "&lt;";
      else if (ch == '>') o += "&gt;";
      else if (ch == '&') o += "&amp;";
      else o += ch;
    }
  };
  static const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  switch (v.t) {
    case Value::kDict:
      o += "<dict>";
      for (const auto& kv : v.dict) {
        o += "<key>";
        esc(kv.first);
        o += "</key>";
        xml(o, kv.second);
      }
      o += "</dict>";
      break;
    case Value::kArray: case Value::kSet:
      o += v.t == Value::kArray ? "<array>" : "<set>";
      for (const auto& x : v.arr) xml(o, x);
      o += v.t == Value::kArray ? "</array>" : "</set>";
      break;
    case Value::kNumber: {
      char b[64];
      snprintf(b, sizeof b, "<integer size=\"%u\">0x%llx</integer>", v.bits, (unsigned long long)v.num);
      o += b;
      break;
    }
    case Value::kString: o += "<string>"; esc(v.s); o += "</string>"; break;
    case Value::kBool: o += v.b ? "<true/>" : "<false/>"; break;
    case Value::kData: {
      o += "<data>";
      const auto* d = reinterpret_cast<const uint8_t*>(v.s.data());
      size_t n = v.s.size();
      for (size_t i = 0; i < n; i += 3) {
        uint32_t x = d[i] << 16 | (i + 1 < n ? d[i + 1] << 8 : 0) | (i + 2 < n ? d[i + 2] : 0);
        o += kB64[(x >> 18) & 63];
        o += kB64[(x >> 12) & 63];
        o += i + 1 < n ? kB64[(x >> 6) & 63] : '=';
        o += i + 2 < n ? kB64[x & 63] : '=';
      }
      o += "</data>";
      break;
    }
    default: break;
  }
}

// A small XML reader for matching dictionaries.
class XmlParser {
 public:
  explicit XmlParser(const std::string& s) : s_(s) {}
  bool parse(Value* v) { skip(); return value(v); }

 private:
  void skip() { while (p_ < s_.size() && (s_[p_] == ' ' || s_[p_] == '\n' || s_[p_] == '\t' || s_[p_] == '\r')) ++p_; }
  bool tag(std::string* name, bool* close, bool* empty) {
    skip();
    if (p_ >= s_.size() || s_[p_] != '<') return false;
    size_t e = s_.find('>', p_);
    if (e == std::string::npos) return false;
    std::string t = s_.substr(p_ + 1, e - p_ - 1);
    p_ = e + 1;
    *close = !t.empty() && t[0] == '/';
    *empty = !t.empty() && t.back() == '/';
    if (*close) t = t.substr(1);
    if (*empty) t.pop_back();
    size_t sp = t.find_first_of(" \t");
    *name = sp == std::string::npos ? t : t.substr(0, sp);
    return true;
  }
  std::string text() {
    size_t e = s_.find('<', p_);
    std::string t = s_.substr(p_, e - p_);
    p_ = e;
    std::string r;
    for (size_t i = 0; i < t.size(); ++i) {
      if (t[i] == '&') {
        if (!t.compare(i, 4, "&lt;")) { r += '<'; i += 3; continue; }
        if (!t.compare(i, 4, "&gt;")) { r += '>'; i += 3; continue; }
        if (!t.compare(i, 5, "&amp;")) { r += '&'; i += 4; continue; }
      }
      r += t[i];
    }
    return r;
  }
  bool value(Value* v) {
    std::string name;
    bool close, empty;
    if (!tag(&name, &close, &empty) || close) return false;
    if (name == "true" || name == "false") { v->t = Value::kBool; v->b = name == "true"; return true; }
    if (name == "dict" || name == "array" || name == "set") {
      v->t = name == "dict" ? Value::kDict : name == "array" ? Value::kArray : Value::kSet;
      if (empty) return true;
      while (true) {
        size_t save = p_;
        std::string n2;
        bool c2, e2;
        if (!tag(&n2, &c2, &e2)) return false;
        if (c2) return true;
        if (v->t == Value::kDict) {
          if (n2 != "key") return false;
          std::string k = text();
          tag(&n2, &c2, &e2);
          Value val;
          if (!value(&val)) return false;
          v->dict.emplace_back(k, std::move(val));
        } else {
          p_ = save;
          Value val;
          if (!value(&val)) return false;
          v->arr.push_back(std::move(val));
        }
      }
    }
    std::string t = empty ? std::string() : text();
    if (!empty) { std::string n2; bool c2, e2; tag(&n2, &c2, &e2); }
    if (name == "string") { v->t = Value::kString; v->s = t; return true; }
    if (name == "integer") { v->t = Value::kNumber; v->num = strtoull(t.c_str(), nullptr, 0); return true; }
    if (name == "data") {
      v->t = Value::kData;
      uint32_t acc = 0;
      int nbits = 0;
      for (char ch : t) {
        const char* k = strchr("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/", ch);
        if (!k || !ch) continue;
        acc = acc << 6 | static_cast<uint32_t>(k - "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/");
        nbits += 6;
        if (nbits >= 8) { nbits -= 8; v->s += static_cast<char>((acc >> nbits) & 0xFF); }
      }
      return true;
    }
    v->t = Value::kString;
    v->s = t;
    return true;
  }
  const std::string& s_;
  size_t p_ = 0;
};

// ---- registry ---------------------------------------------------------------------------------

struct Node {
  std::string name, cls;
  std::vector<std::string> chain;
  uint64_t id = 0;
  int planes = 0;  // 1 IOService, 2 IODeviceTree
  Value props;
  int parent = -1;
  std::vector<int> children;
};

std::vector<Node> g_nodes;
int g_dt_root = -1;
int g_battery = -1;  // the power source (kernel/battery.h)
std::atomic<bool> g_loaded{false};
Lock g_load_lock;

int add_node(const Value& v, int parent) {
  int idx = static_cast<int>(g_nodes.size());
  g_nodes.emplace_back();
  Node n;
  if (const Value* x = v.get("name")) n.name = x->s;
  if (const Value* x = v.get("class")) n.cls = x->s;
  if (const Value* x = v.get("chain"))
    for (const auto& c : x->arr) n.chain.push_back(c.s);
  if (const Value* x = v.get("id")) n.id = x->num;
  if (const Value* x = v.get("planes")) n.planes = static_cast<int>(x->num);
  if (const Value* x = v.get("props")) n.props = *x;
  n.parent = parent;
  g_nodes[idx] = std::move(n);
  if (const Value* x = v.get("children"))
    for (const auto& c : x->arr) {
      int ci = add_node(c, idx);
      g_nodes[idx].children.push_back(ci);
    }
  if (g_nodes[idx].name == "device-tree" && g_dt_root < 0) g_dt_root = idx;
  return idx;
}

void add_virtual_services() {
  int platform = -1;
  // Tuxintosh: the prepared Intel registry uses the PCI display as the provider.
  // Unlike the phone device tree, it has neither AppleARMPE nor a mobile HID root.
  int display = -1;
  uint64_t top = 0;
  for (size_t i = 0; i < g_nodes.size(); ++i) {
    if (platform < 0 && g_nodes[i].cls == "AppleARMPE") platform = static_cast<int>(i);
    if (g_nodes[i].cls == "IOPCIDevice" && g_nodes[i].name == "display")
      display = static_cast<int>(i);
    if (g_nodes[i].id > top) top = g_nodes[i].id;
  }
  const bool intel = platform < 0 && display >= 0;
  if (intel && gpu::present()) platform = display;
  if (platform < 0) return;
  auto publish = [&](Node n) {
    n.id = ++top;
    n.planes = 1;
    n.props.t = Value::kDict;
    n.parent = platform;
    g_nodes[platform].children.push_back(static_cast<int>(g_nodes.size()));
    g_nodes.push_back(std::move(n));
  };

  if (!intel) {
    Node hid;
    hid.name = hid.cls = "IOHIDResource";
    hid.chain = {"IOHIDResource", "IOService", "IORegistryEntry", "OSObject"};
    publish(std::move(hid));

    if (identity::mac()) {
      Node disk;
      disk.name = disk.cls = "IOBlockStorageDriver";
      disk.chain = {"IOBlockStorageDriver", "IOService", "IORegistryEntry", "OSObject"};
      publish(std::move(disk));
    }
  }

  // Metal looks up the guest driver bundle on an IOAcceleratorES service.
  if (!gpu::present()) return;
  auto str = [](const char* s) {
    Value v;
    v.t = Value::kString;
    v.s = s;
    return v;
  };
  auto num = [](uint64_t x, uint32_t bits = 64) {
    Value v;
    v.t = Value::kNumber;
    v.num = x;
    v.bits = bits;
    return v;
  };
  constexpr uint64_t kVideoRendererID = 0x1020004ull;
  const gpu::VideoCapsSummary vc = intel ? gpu::video_caps() : gpu::VideoCapsSummary{};
  Node n;
  n.name = n.cls = "RgfxAccelerator";
  n.chain = {"RgfxAccelerator", "IOGPU", gpu::kServiceClass, "IOGraphicsAccelerator2",
             "IOAccelerator", "IOService", "IORegistryEntry", "OSObject"};
  n.props.dict = {{"IOClass", str("RgfxAccelerator")},
                  {"IOProviderClass", str(intel ? "IOPCIDevice" : "IOResources")},
                  {"IOMatchCategory", str(intel ? "IOAccelerator" : gpu::kServiceClass)},
                  {"MetalPluginName", str("reims-graphics")},
                  {"MetalPluginClassName", str("RgfxMetalDevice")}};
  if (intel) {
    // Tuxintosh: intel_display::attach can publish a second display port.
    Value ports;
    ports.t = Value::kNumber;
    ports.num = 1;
    ports.bits = 32;
    n.props.dict.emplace_back("DisplayPortCount", ports);
    if (gpu::native_opengl())
      n.props.dict.emplace_back("IOGLBundleName", str("AppleMetalOpenGLRenderer"));
    n.props.dict.emplace_back("CFBundleIdentifier", str("ai.aneesiqbal.ReimsGraphics"));
    if (gpu::native_h264()) tuxintosh::h264::publish(n.props, str);
    if (vc.decodes_video && tuxintosh::h264::requested(std::getenv("TUX_NATIVE_H264"))) {
      // Match reims-vgpu's RgfxAccelerator::publishVideoCodecs() so AppleGVA /
      // VideoToolbox loads /Library/GPUBundles/reims-graphics.bundle's
      // AVD_CreateAVDAccelerator for hardware H.264/HEVC decode & encode.
      auto add_prop = [&](const char* key, Value value) {
        for (const auto& item : n.props.dict)
          if (item.first == key) return;
        n.props.dict.emplace_back(key, std::move(value));
      };
      add_prop("IODVDBundleName", str("reims-graphics"));
      add_prop("IOGVACodec", str("RgfxVideo"));
      add_prop("IOVARendererID", num(kVideoRendererID, 64));
      if (vc.encodes_h264) {
        Value h264;
        h264.t = Value::kDict;
        h264.dict = {{"VTRating", num(350, 32)}, {"VTQualityRating", num(50, 32)}};
        add_prop("IOGVAH264EncodeCapabilities", std::move(h264));
      }
      if (vc.hevc_decode_profile_count > 0) {
        Value profiles;
        profiles.t = Value::kArray;
        Value details;
        details.t = Value::kDict;
        Value profile_detail;
        profile_detail.t = Value::kDict;
        profile_detail.dict = {{"VTMaxDecodeLevel", num(vc.hevc_decode_max_level, 32)}};
        for (uint32_t i = 0; i < vc.hevc_decode_profile_count; ++i) {
          profiles.arr.push_back(num(vc.hevc_decode_profiles[i], 32));
          details.dict.emplace_back(std::to_string(vc.hevc_decode_profiles[i]), profile_detail);
        }
        Value caps;
        caps.t = Value::kDict;
        caps.dict = {{"VTSupportedProfileArray", std::move(profiles)},
                     {"VTPerProfileDetails", std::move(details)}};
        add_prop("IOGVAHEVCDecode", str("1"));
        add_prop("IOGVAHEVCDecodeCapabilities", std::move(caps));
      }
    }
  }
  const int rgfx_index = static_cast<int>(g_nodes.size());
  publish(std::move(n));
  if (intel && vc.decodes_video && vc.hevc_encode_max_level > 0) {
    // Match RgfxAccelerator::publishHevcEncoder(): plain IOService child nub
    // named IntelAccelerator for AppleGVAHEVCEncoder without affecting Metal.
    Node hevc_nub;
    hevc_nub.name = "IntelAccelerator";
    hevc_nub.cls = "IOService";
    hevc_nub.chain = {"IOService", "IORegistryEntry", "OSObject"};
    hevc_nub.id = ++top;
    hevc_nub.planes = 1;
    hevc_nub.parent = rgfx_index;
    hevc_nub.props.t = Value::kDict;
    Value profiles;
    profiles.t = Value::kArray;
    profiles.arr.push_back(num(1, 32));
    profiles.arr.push_back(num(2, 32));
    Value detail;
    detail.t = Value::kDict;
    detail.dict = {{"VTMaxEncodeLevel", num(vc.hevc_encode_max_level, 32)}};
    Value details;
    details.t = Value::kDict;
    details.dict = {{"1", detail}, {"2", detail}};
    Value caps;
    caps.t = Value::kDict;
    caps.dict = {{"VTSupportedProfileArray", std::move(profiles)},
                 {"VTPerProfileDetails", std::move(details)},
                 {"VTRating", num(350, 32)},
                 {"VTQualityRating", num(50, 32)}};
    hevc_nub.props.dict = {{"IOGVACodec", str("Gen9")},
                           {"IOGVAHEVCEncode", str("2")},
                           {"IOVARendererID", num(kVideoRendererID, 64)},
                           {"IOGVAHEVCEncodeCapabilities", std::move(caps)}};
    g_nodes[rgfx_index].children.push_back(static_cast<int>(g_nodes.size()));
    g_nodes.push_back(std::move(hevc_nub));
  }
}

bool conforms(const Node& n, const std::string& cls);
// The network stack's service, as XNU publishes it at boot. configd's InterfaceNamer waits
// for it before it publishes State:/Plugin/InterfaceNamer; without it, only after its
// stack timeout (300 s), and SCNetworkInterfaceCopyAll (Settings, ...) waits that long for
// the key. With the service and no IONetworkInterface to name, the key comes at once.
// Added here rather than by fwprep so that a root prepared before has it too. Attached to
// IOResources, its provider (IONetworkingFamily matches it there).
void add_network_stack() {
  int resources = -1;
  int platform = -1;
  bool have_stack = false;
  bool have_iface = false;
  uint64_t top = 0;
  for (size_t i = 0; i < g_nodes.size(); ++i) {
    if (g_nodes[i].cls == "IONetworkStack") have_stack = true;
    if (g_nodes[i].cls == "IONetworkInterface") have_iface = true;
    if (resources < 0 && g_nodes[i].cls == "IOResources") resources = static_cast<int>(i);
    if (platform < 0 && g_nodes[i].cls == "AppleARMPE") platform = static_cast<int>(i);
    if (g_nodes[i].id > top) top = g_nodes[i].id;
  }
  auto str = [](const char* s) {
    Value v;
    v.t = Value::kString;
    v.s = s;
    return v;
  };
  auto num = [](uint64_t x, uint32_t bits = 64) {
    Value v;
    v.t = Value::kNumber;
    v.num = x;
    v.bits = bits;
    return v;
  };
  auto flag = [](bool b) {
    Value v;
    v.t = Value::kBool;
    v.b = b;
    return v;
  };
  auto bytes = [](const uint8_t* p, size_t n) {
    Value v;
    v.t = Value::kData;
    v.s.assign(reinterpret_cast<const char*>(p), n);
    return v;
  };
  if (!have_stack && resources >= 0) {
    Node n;
    n.name = n.cls = "IONetworkStack";
    n.chain = {"IONetworkStack", "IOService", "IORegistryEntry", "OSObject"};
    n.id = ++top;
    n.planes = 1;
    n.props.t = Value::kDict;
    n.props.dict = {{"IOClass", str("IONetworkStack")},
                    {"IOProviderClass", str("IOResources")},
                    {"IOMatchCategory", str("IONetworkStack")},
                    {"IOUserClientClass", str("IONetworkStackUserClient")}};
    n.parent = resources;
    g_nodes[resources].children.push_back(static_cast<int>(g_nodes.size()));
    g_nodes.push_back(std::move(n));
  }
  if (!have_iface && platform >= 0) {
    // configd's SCNetworkInterfaceCreateWithIONetworkInterfaceObject walks up two
    // IOService parents: interface (IOEthernetInterface "en0") -> controller
    // (IOEthernetController) -> bus. Keep the bus named "ethernet" rather than "wlan"
    // so launchd does not spawn wifid (which hangs clients when no Wi-Fi hardware exists).
    static constexpr uint8_t kEn0Mac[6] = {0x02, 0xd2, 0x7a, 0x00, 0x00, 0x01};
    int bus_idx = static_cast<int>(g_nodes.size());
    Node bus;
    bus.name = "idroid-net";
    bus.cls = "IOService";
    bus.chain = {"IOService", "IORegistryEntry", "OSObject"};
    bus.id = ++top;
    bus.planes = 1;
    bus.props.t = Value::kDict;
    bus.props.dict = {{"name", str("ethernet")}};
    bus.parent = platform;
    g_nodes[platform].children.push_back(bus_idx);
    g_nodes.push_back(std::move(bus));

    int ctl_idx = static_cast<int>(g_nodes.size());
    Node ctl;
    ctl.name = ctl.cls = "IOEthernetController";
    ctl.chain = {"IOEthernetController", "IONetworkController", "IOService", "IORegistryEntry", "OSObject"};
    ctl.id = ++top;
    ctl.planes = 1;
    ctl.props.t = Value::kDict;
    ctl.props.dict = {{"IOClass", str("IOEthernetController")},
                      {"IOProviderClass", str("IOService")},
                      {"IOMACAddress", bytes(kEn0Mac, sizeof kEn0Mac)},
                      {"IOBuiltin", flag(true)}};
    ctl.parent = bus_idx;
    g_nodes[bus_idx].children.push_back(ctl_idx);
    g_nodes.push_back(std::move(ctl));

    int if_idx = static_cast<int>(g_nodes.size());
    Node iface;
    iface.name = "en0";
    iface.cls = "IOEthernetInterface";
    iface.chain = {"IOEthernetInterface", "IONetworkInterface", "IOService", "IORegistryEntry", "OSObject"};
    iface.id = ++top;
    iface.planes = 1;
    iface.props.t = Value::kDict;
    iface.props.dict = {{"IOClass", str("IOEthernetInterface")},
                        {"IOProviderClass", str("IOEthernetController")},
                        {"BSD Name", str("en0")},
                        {"IOInterfaceNamePrefix", str("en")},
                        {"IOInterfaceUnit", num(0)},
                        {"IOInterfaceType", num(6)},
                        {"IOBuiltin", flag(true)},
                        {"IOPrimaryInterface", flag(true)},
                        {"IOMACAddress", bytes(kEn0Mac, sizeof kEn0Mac)}};
    iface.parent = ctl_idx;
    g_nodes[ctl_idx].children.push_back(if_idx);
    g_nodes.push_back(std::move(iface));
  }
}

// The SMC's keys endpoint, which every device has and the firmware's daemons open without
// checking: libSMC matches "AppleSMC" and treats a failed open as an error of each call, and
// PerfPowerServices walks the keys by index (SMCGetKeyFromIndex) until the SMC answers that the
// index is out of range, so without the service it never stops. Nothing here models the SMC's
// keys: the endpoint has none (its client's selector 2). It hangs below IOResources, in the
// IOService plane: the device tree's "smc" node is in IODeviceTree's alone.
// Tuxintosh: registry entry from tiann/iDroid 0318f3a5ea84.
// fwprep creates a password-backed local Mac account, independently of
// the phone passcode model. Inspect only the directory service's authority
// metadata. Do not parse, cache or log credential material.
static bool configured_mac_password() {
  if (!identity::mac()) return false;
  char hp[path::kMax];
  if (path::resolve("/private/var/db/dslocal/nodes/Default/users/darwin.plist", false, hp,
                    nullptr, nullptr, true)) return false;
  int fd = open(hp, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0) return false;
  struct stat st{};
  bool found = false;
  if (!fstat(fd, &st) && S_ISREG(st.st_mode) && !(st.st_mode & 0022) &&
      st.st_size > 0 && st.st_size <= 1024*1024) {
    const size_t bytes = size_t(st.st_size);
    void* map = mmap(nullptr, bytes, PROT_READ, MAP_PRIVATE, fd, 0);
    if (map != MAP_FAILED) {
      constexpr char field[] = "authentication_authority", auth[] = ";ShadowHash;";
      found = memmem(map, bytes, field, sizeof(field)-1) &&
              memmem(map, bytes, auth, sizeof(auth)-1);
      munmap(map, bytes);
    }
  }
  close(fd);
  return found;
}

void add_credential_manager() {
  int parent = -1;
  uint64_t top = 0;
  for (size_t i = 0; i < g_nodes.size(); ++i) {
    if (g_nodes[i].cls == "AppleCredentialManager") return;
    if (parent < 0 && g_nodes[i].cls == "IOResources") parent = static_cast<int>(i);
    if (g_nodes[i].id > top) top = g_nodes[i].id;
  }
  if (parent < 0) return;
  auto str = [](const char* s) {
    Value v;
    v.t = Value::kString;
    v.s = s;
    return v;
  };
  Node n;
  n.name = n.cls = "AppleCredentialManager";
  n.chain = {"AppleCredentialManager", "IOService", "IORegistryEntry", "OSObject"};
  n.id = top + 1;
  n.planes = 1;
  n.props.t = Value::kDict;
  n.props.dict = {{"IOClass", str("AppleCredentialManager")},
                  {"IOProviderClass", str("IOResources")},
                  {"IOUserClientClass", str("AppleCredentialManagerUserClient")}};
  n.parent = parent;
  g_nodes[parent].children.push_back(static_cast<int>(g_nodes.size()));
  g_nodes.push_back(std::move(n));
}

mac_context::Table* contexts;

void add_smc() {
  int parent = -1;
  uint64_t top = 0;
  for (size_t i = 0; i < g_nodes.size(); ++i) {
    if (conforms(g_nodes[i], "AppleSMC")) return;
    if (parent < 0 && g_nodes[i].cls == "IOResources") parent = static_cast<int>(i);
    if (g_nodes[i].id > top) top = g_nodes[i].id;
  }
  if (parent < 0) return;
  auto str = [](const char* s) {
    Value v;
    v.t = Value::kString;
    v.s = s;
    return v;
  };
  Node n;
  n.name = n.cls = "AppleSMCKeysEndpoint";
  n.chain = {"AppleSMCKeysEndpoint", "AppleSMC", "IOService", "IORegistryEntry", "OSObject"};
  n.id = top + 1;
  n.planes = 1;
  n.props.t = Value::kDict;
  n.props.dict = {{"IOClass", str("AppleSMCKeysEndpoint")},
                  {"IOProviderClass", str("IOResources")},
                  {"IOUserClientClass", str("AppleSMCClient")}};
  n.parent = parent;
  g_nodes[parent].children.push_back(static_cast<int>(g_nodes.size()));
  g_nodes.push_back(std::move(n));
}

// What the actuator's driver publishes when the actuator's firmware runs. The audio server
// starts its haptic server (com.apple.audio.hapticd) at the first match of this class and not
// before, so without the service every haptic ends at a connection nobody accepts. The
// actuator here is the audio driver's device (guest/audio), which needs no firmware: the
// service is there from the start, on a device whose device tree has haptics.
void add_haptics() {
  int parent = -1;
  uint64_t top = 0;
  for (size_t i = 0; i < g_nodes.size(); ++i) {
    if (g_nodes[i].cls == "AHSFirmwareReadyNotifier") return;
    if (parent < 0 && g_nodes[i].name == "haptics-support-interface") parent = static_cast<int>(i);
    if (g_nodes[i].id > top) top = g_nodes[i].id;
  }
  if (parent < 0) return;
  Value cls;
  cls.t = Value::kString;
  cls.s = "AHSFirmwareReadyNotifier";
  Node n;
  n.name = n.cls = cls.s;
  n.chain = {cls.s, "IOService", "IORegistryEntry", "OSObject"};
  n.id = top + 1;
  n.planes = 1;
  n.props.t = Value::kDict;
  n.props.dict = {{"IOClass", cls}};
  n.parent = parent;
  g_nodes[parent].children.push_back(static_cast<int>(g_nodes.size()));
  g_nodes.push_back(std::move(n));
}

Value make_num(uint64_t n, uint32_t bits = 64) {
  Value v;
  v.t = Value::kNumber;
  v.num = n;
  v.bits = bits;
  return v;
}

void set_prop(Value& dict, const char* key, Value val) {
  if (dict.t != Value::kDict) dict.t = Value::kDict;
  for (auto& kv : dict.dict) {
    if (kv.first == key) {
      kv.second = std::move(val);
      return;
    }
  }
  dict.dict.emplace_back(key, std::move(val));
}

// Tuxintosh: the optional Intel GPU control service and display pipe registry.
#include "intel_display.h"
#include "intel_timing.h"

void sync_display_timing() {
  if (!g_panel_width && !g_panel_height && hostlink::g_refresh_hz <= 0) return;
  auto find_mut = [](Value& dict, const char* key) -> Value* {
    if (dict.t != Value::kDict) return nullptr;
    for (auto& kv : dict.dict)
      if (kv.first == key) return &kv.second;
    return nullptr;
  };
  const uint32_t w = kPanelWidth;
  const uint32_t h = kPanelHeight;
  if (gpu::glass() && g_panel_width && g_panel_height)
    intel_mode(w, h, hostlink::panelRefreshHz());
  const uint32_t ppi = kPanelPpi ? kPanelPpi : 227;
  const uint32_t hz = hostlink::g_refresh_hz > 0 ? static_cast<uint32_t>(hostlink::g_refresh_hz) : 0;
  for (auto& n : g_nodes) {
    if (n.cls != "IOMobileFramebufferShim") continue;
    Value* timings = find_mut(n.props, "TimingElements");
    if (!timings || timings->t != Value::kArray || timings->arr.empty()) continue;
    Value& elem = timings->arr[0];
    if (g_panel_width && g_panel_height) {
      if (Value* ha = find_mut(elem, "HorizontalAttributes")) {
        set_prop(*ha, "Active", make_num(w, 32));
        set_prop(*ha, "Total", make_num(w + 80, 32));
      }
      if (Value* va = find_mut(elem, "VerticalAttributes")) {
        set_prop(*va, "Active", make_num(h, 32));
        set_prop(*va, "Total", make_num(h + 60, 32));
      }
      set_prop(n.props, "IOFBTransform", make_num(w > h ? 0 : 3, 32));
      if (Value* da = find_mut(n.props, "DisplayAttributes")) {
        if (Value* pa = find_mut(*da, "ProductAttributes")) {
          uint32_t w_cm = std::max(1u, static_cast<uint32_t>((uint64_t)w * 254 / (ppi * 100)));
          uint32_t h_cm = std::max(1u, static_cast<uint32_t>((uint64_t)h * 254 / (ppi * 100)));
          set_prop(*pa, "MaxHorizontalImageSize", make_num(w_cm, 32));
          set_prop(*pa, "MaxVerticalImageSize", make_num(h_cm, 32));
        }
      }
    }
    if (hz) {
      uint64_t rate16 = static_cast<uint64_t>(hz) << 16;
      if (Value* ha = find_mut(elem, "HorizontalAttributes")) {
        set_prop(*ha, "SyncRate", make_num(rate16, 32));
        set_prop(*ha, "PreciseSyncRate", make_num(rate16, 32));
      }
      if (Value* va = find_mut(elem, "VerticalAttributes")) {
        set_prop(*va, "SyncRate", make_num(rate16, 32));
        set_prop(*va, "PreciseSyncRate", make_num(rate16, 32));
      }
      set_prop(n.props, "IOMFBDisplayRefresh", make_num(hz, 32));
    }
  }
}

// The disk's size is the phone's storage, where the files are: statfs answers that storage's
// free space, and Settings takes the used space as the disk's size less that. The registry
// is made ahead of time, maybe on another machine, so its size (128 GB) is replaced here.
void size_disk() {
  char hp[path::kMax];
  path::resolve("/private/var", true, hp);
  struct statfs hs{};
  statfs(hp, &hs);
  const uint64_t size = static_cast<uint64_t>(hs.f_blocks) * hs.f_bsize;
  for (auto& n : g_nodes) {
    if (n.cls != "IOMedia") continue;
    for (auto& kv : n.props.dict)
      if (kv.first == "Size") kv.second.num = size;
  }
}

void add_battery() {
  if (!g_enable_battery || g_battery >= 0) return;
  int parent = -1;
  uint64_t top = 0;
  for (size_t i = 0; i < g_nodes.size(); ++i) {
    if (conforms(g_nodes[i], "IOPMPowerSource")) {
      g_battery = static_cast<int>(i);
      return;
    }
    if (parent < 0 && g_nodes[i].cls == "IOResources") parent = static_cast<int>(i);
    if (g_nodes[i].id > top) top = g_nodes[i].id;
  }
  if (parent < 0) return;
  auto str = [](const char* s) {
    Value v;
    v.t = Value::kString;
    v.s = s;
    return v;
  };
  auto flag = [](bool b) {
    Value v;
    v.t = Value::kBool;
    v.b = b;
    return v;
  };
  auto num = [](uint64_t n) {
    Value v;
    v.t = Value::kNumber;
    v.num = n;
    v.bits = 64;
    return v;
  };
  static constexpr const char* kBatterySerial = "F8Y60110001TUX001";
  Value bdata;
  bdata.t = Value::kDict;
  bdata.dict = {
      {"DesignCapacity", num(5000)},
      {"NominalChargeCapacity", num(5000)},
      {"FullAvailableCapacity", num(5000)},
      {"AppleRawMaxCapacity", num(5000)},
      {"AppleRawCurrentCapacity", num(0)},
      {"FccComp1", num(5000)},
      {"FccComp2", num(5000)},
      {"DateOfFirstUse", num(0)},
      {"StateOfCharge", num(0)},
      {"Voltage", num(0)},
      {"CycleCount", num(0)},
  };
  Node n;
  n.name = n.cls = "AppleSmartBattery";
  n.chain = {"AppleSmartBattery", "IOPMPowerSource", "IOService", "IORegistryEntry", "OSObject"};
  n.id = top + 1;
  n.planes = 1;
  n.props.t = Value::kDict;
  n.props.dict = {
      {"IOClass", str("AppleSmartBattery")},
      {"IOProviderClass", str("IOResources")},
      {"IOUserClientClass", str("AppleSmartBatteryManagerUserClient")},
      {"BatteryInstalled", flag(false)},
      {"ExternalConnected", flag(false)},
      {"AppleRawExternalConnected", flag(false)},
      {"ExternalChargeCapable", flag(false)},
      {"IsCharging", flag(false)},
      {"FullyCharged", flag(false)},
      {"AtCriticalLevel", flag(false)},
      {"CurrentCapacity", num(5000)},
      {"MaxCapacity", num(5000)},
      {"AppleRawCurrentCapacity", num(5000)},
      {"AppleRawMaxCapacity", num(5000)},
      {"NominalChargeCapacity", num(5000)},
      {"DesignCapacity", num(5000)},
      {"Voltage", num(0)},
      {"Amperage", num(0)},
      {"InstantAmperage", num(0)},
      {"Temperature", num(0)},
      {"CycleCount", num(0)},
      {"DesignCycleCount70", num(1000)},
      {"DesignCycleCount9C", num(1000)},
      {"PermanentFailureStatus", num(0)},
      {"BatteryHealth", str("Good")},
      {"BatteryData", std::move(bdata)},
      {"Serial", str(kBatterySerial)},
      {"BatterySerialNumber", str(kBatterySerial)},
  };
  n.parent = parent;
  g_battery = static_cast<int>(g_nodes.size());
  g_nodes[parent].children.push_back(g_battery);
  g_nodes.push_back(std::move(n));
  // Seed IODeviceTree:/options with healthy ModernBHM NVRAM state so macOS powerd
  // does not fall back to missing/outdated-data service flags ("Service Recommended").
  for (auto& node : g_nodes) {
    if (node.name != "options") continue;
    static constexpr const char* kBhmKey = "735B3B05-2634-4253-9DB8-5A048B418E3D:battery-health";
    bool exists = false;
    for (const auto& kv : node.props.dict)
      if (kv.first == kBhmKey) { exists = true; break; }
    if (!exists) {
      const long long now_sec = static_cast<long long>(time(nullptr));
      const long long ts = now_sec > 0 ? now_sec : 1798740000LL;
      // Intel x86_64 powerd loads ncc/nccAvg/fccDaySampleAvg (and *Alt) into a
      // zero-initialized struct and computes (ncc + ceil(200 / DesignCapacity * 100));
      // if missing (0), that evaluates <= 79 and immediately trips Bit 20
      // (Battery Service State = 1 -> ControlCenter "Service Recommended").
      // Using 96 keeps the sum cleanly in (79, 150) across all real battery sizes.
      char json_buf[512];
      snprintf(json_buf, sizeof(json_buf),
               "{\"version\":1,"
               "\"Battery Serial\":\"%s\","
               "\"Battery Service Flags\":0,"
               "\"Battery Service State\":0,"
               "\"Maximum Capacity Percent\":100,"
               "\"CycleCount\":0,"
               "\"ncc\":96,"
               "\"nccAlt\":96,"
               "\"nccAvg\":96,"
               "\"nccAvgAlt\":96,"
               "\"fccDaySampleAvg\":96,"
               "\"fccDaySampleAvgAlt\":96,"
               "\"seed0\":96,"
               "\"seed1\":96,"
               "\"seedTs\":%lld,"
               "\"tsPrev\":%lld,"
               "\"fccAvgHistoryCount\":1,"
               "\"fccDaySampleCount\":1,"
               "\"waitFc\":0,"
               "\"ts\":%lld}",
               kBatterySerial, ts, ts, ts);
      Value v;
      v.t = Value::kData;
      v.s = json_buf;
      node.props.dict.emplace_back(kBhmKey, std::move(v));
    }
    break;
  }
}

void load() {
  if (g_loaded.load(std::memory_order_acquire)) return;
  Hold hold(g_load_lock);
  if (g_loaded.load(std::memory_order_relaxed)) return;
  // Another thread goes by g_loaded alone, so it is set when every node is there.
  struct Done { ~Done() { g_loaded.store(true, std::memory_order_release); } } done;
  char hp[path::kMax];
  path::resolve("/System/Library/Caches/idroid/registry.bin", true, hp);
  int fd = open(hp, O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    logf("ikernel: no IOKit registry at %s", hp);
    g_nodes.emplace_back();
    g_nodes[0].name = "Root";
    g_nodes[0].cls = "IORegistryEntry";
    g_nodes[0].planes = 3;
    return;
  }
  std::vector<uint8_t> buf;
  uint8_t tmp[65536];
  ssize_t r;
  while ((r = read(fd, tmp, sizeof tmp)) > 0) buf.insert(buf.end(), tmp, tmp + r);
  close(fd);
  Value root;
  if (!BinParser(buf.data(), buf.size()).parse(&root)) fatal("IOKit registry: bad file");
  add_node(root, -1);
  // MobileGestalt reads the backing scale from IODeviceTree:/chosen (fwprep/registry.go).
  if (identity::display_scale() != 3) {
    for (auto& n : g_nodes) {
      if (n.name != "chosen") continue;
      for (auto& [key, v] : n.props.dict)
        if (key == "display-scale" && v.t == Value::kData && v.s.size() == 4)
          v.s[0] = static_cast<char>(identity::display_scale());
    }
  }
  sync_display_timing();
  size_disk();
  add_virtual_services();
  for (size_t i = 0; i < g_nodes.size() && g_battery < 0; ++i)
    if (conforms(g_nodes[i], "IOPMPowerSource")) g_battery = static_cast<int>(i);
  if (g_battery < 0 && g_enable_battery && identity::mac()) add_battery();
  add_network_stack();
  add_smc();
  add_haptics();
  if (identity::mac()) add_credential_manager();
  intel_display::attach();  // Tuxintosh: after all permanent registry IDs have been assigned.
  ILOG(kLoad, "IOKit registry: %zu nodes", g_nodes.size());
}

// One of the battery's properties a reading changes: registry.go makes every one.
Value& battery_prop(Value& dict, const char* key) {
  for (auto& kv : dict.dict)
    if (kv.first == key) return kv.second;
  fatal("IOKit registry: the battery has no %s", key);
}

// Overlay one reading on the caller's private copy of the registry template.
void read_battery(Value& props) {
  battery::Report r;
  int64_t full;
  if (!battery::current(&r, &full)) return;
  Value& data = battery_prop(props, "BatteryData");
  auto flag = [&](const char* key, bool b) { battery_prop(props, key).b = b; };
  auto set = [](Value& dict, const char* key, int64_t n) {
    battery_prop(dict, key).num = static_cast<uint64_t>(n);
  };
  auto number = [&](const char* key, int64_t n) { set(props, key, n); };
  const bool mac = identity::mac();
  const bool external = r.plugged != 0;
  flag("BatteryInstalled", r.present != 0);
  flag("ExternalConnected", external);
  flag("AppleRawExternalConnected", external);
  flag("ExternalChargeCapable", external);
  flag("IsCharging", r.status == battery::kStatusCharging);
  flag("FullyCharged", r.status == battery::kStatusFull);
  flag("AtCriticalLevel", r.percent <= 1);
  // Android tells the charge left, not the battery's capacity: the full charge is what the
  // charge left and the percent make, and that is the design capacity too (the health the
  // host does not tell is whole).
  if (full) {
    number("AppleRawMaxCapacity", full);
    number("NominalChargeCapacity", full);
    number("DesignCapacity", full);
  } else {
    full = static_cast<int64_t>(battery_prop(props, "DesignCapacity").num);
  }
  const int64_t left = r.charge >= 0 ? r.charge : full * r.percent / 100;
  // On x86_64 macOS, powerd computes battery health as MaxCapacity / DesignCapacity
  // (both in mAh) and UI percentage as CurrentCapacity / MaxCapacity. Reporting
  // iOS-style MaxCapacity=100 alongside DesignCapacity in mAh yields ~2% health
  // and permanently triggers "Service Recommended" in Battery Settings.
  number("CurrentCapacity", mac ? left : r.percent);
  number("AppleRawCurrentCapacity", left);
  number("Voltage", r.voltage);
  number("Amperage", r.current);
  number("InstantAmperage", r.current);
  number("Temperature", static_cast<int64_t>(r.temperature) * 10);  // 0.01 degrees Celsius
  if (r.cycles >= 0) number("CycleCount", r.cycles);
  auto upsert_num = [](Value& dict, const char* key, uint64_t val) {
    for (auto& kv : dict.dict) {
      if (kv.first == key) {
        kv.second.t = Value::kNumber;
        kv.second.num = val;
        kv.second.bits = 64;
        return;
      }
    }
    Value v;
    v.t = Value::kNumber;
    v.num = val;
    v.bits = 64;
    dict.dict.emplace_back(key, std::move(v));
  };
  auto upsert_str = [](Value& dict, const char* key, const char* val) {
    for (auto& kv : dict.dict) {
      if (kv.first == key) {
        kv.second.t = Value::kString;
        kv.second.s = val;
        return;
      }
    }
    Value v;
    v.t = Value::kString;
    v.s = val;
    dict.dict.emplace_back(key, std::move(v));
  };
  // Ensure macOS Battery Settings never reports "Service Recommended" due to
  // missing DesignCycleCount70 / DesignCycleCount9C / PermanentFailureStatus / BatteryHealth keys.
  upsert_num(props, "MaxCapacity", mac ? static_cast<uint64_t>(full) : 100);
  upsert_num(props, "DesignCycleCount70", 1000);
  upsert_num(props, "DesignCycleCount9C", 1000);
  upsert_num(props, "PermanentFailureStatus", 0);
  upsert_str(props, "BatteryHealth", "Good");
  // The gauge's own readings, which the battery's readers (powerlog's battery table among
  // them) take from BatteryData, not from the keys above.
  for (const char* key : {"DesignCapacity", "NominalChargeCapacity", "FullAvailableCapacity", "AppleRawMaxCapacity"})
    set(data, key, full);
  upsert_num(data, "FccComp1", static_cast<uint64_t>(full));
  upsert_num(data, "FccComp2", static_cast<uint64_t>(full));
  set(data, "AppleRawCurrentCapacity", left);
  set(data, "StateOfCharge", r.percent);
  set(data, "Voltage", r.voltage);
  if (r.cycles >= 0) set(data, "CycleCount", r.cycles);
}

const Value& node_properties(int node, Value& snapshot) {
  const Value& props = g_nodes[node].props;
  // Tuxintosh: the GPU wrangler's last AGDC initialization request.
  if (node == intel_display::display.control && intel_display::active()) {
    snapshot = props;
    set_prop(snapshot, "RgfxInitFlags", make_num(intel_display::shared->init_flags.load(), 32));
    return snapshot;
  }
  if (g_nodes[node].cls == "IOBlockStorageDriver") {
    auto& io = proc::transfers();
    Value stats;
    stats.t = Value::kDict;
    auto counter = [&](const char* key, uint64_t value) {
      Value v;
      v.t = Value::kNumber;
      v.num = value;
      stats.dict.emplace_back(key, std::move(v));
    };
    counter("Operations (Read)", io.reads.load());
    counter("Operations (Write)", io.writes.load());
    counter("Bytes (Read)", io.read_bytes.load());
    counter("Bytes (Write)", io.written_bytes.load());
    snapshot = props;
    snapshot.dict.emplace_back("Statistics", std::move(stats));
    return snapshot;
  }
  if (node != g_battery) return props;
  snapshot = props;
  read_battery(snapshot);
  return snapshot;
}

bool conforms(const Node& n, const std::string& cls) {
  for (const auto& c : n.chain)
    if (c == cls) return true;
  return n.cls == cls;
}

int plane_bit(const std::string& plane) { return plane == "IODeviceTree" ? 2 : 1; }

std::vector<int> children_in(int i, int bit) {
  std::vector<int> r;
  for (int c : g_nodes[i].children)
    if (g_nodes[c].planes & bit) r.push_back(c);
  return r;
}

bool name_matches(const Node& n, const std::string& want) {
  if (n.name == want) return true;
  // name@unit
  size_t at = want.find('@');
  if (at != std::string::npos && n.name == want.substr(0, at)) return true;
  if (const Value* c = n.props.get("compatible")) {
    const std::string& s = c->s;
    for (size_t p = 0; p < s.size();) {
      size_t e = s.find('\0', p);
      if (e == std::string::npos) e = s.size();
      if (s.compare(p, e - p, want) == 0) return true;
      p = e + 1;
    }
  }
  if (const Value* nm = n.props.get("name")) {
    std::string s = nm->s;
    while (!s.empty() && s.back() == 0) s.pop_back();
    if (s == want) return true;
  }
  return false;
}

// "IODeviceTree:/chosen", "IOService:/D27AP/AppleMobileFileIntegrity", "IODeviceTree:chosen"
int from_path(const std::string& path) {
  std::string plane = "IOService", rest = path;
  size_t colon = path.find(':');
  if (colon != std::string::npos) {
    plane = path.substr(0, colon);
    rest = path.substr(colon + 1);
  }
  if (plane == "IOPower") {
    // The power plane hangs services under IOPowerConnection objects, which are not
    // published here: resolve the last component among the services.
    std::string last = rest.substr(rest.rfind('/') + 1);
    for (size_t k = 0; k < g_nodes.size(); ++k)
      if ((g_nodes[k].planes & 1) && (g_nodes[k].name == last || g_nodes[k].cls == last))
        return static_cast<int>(k);
    return -1;
  }
  int bit = plane_bit(plane);
  int cur = bit == 2 ? g_dt_root : 0;
  if (cur < 0) return -1;
  if (bit == 2 && !rest.empty() && rest[0] != '/') {
    // an alias: /aliases/<name> holds the path
    rest = "/" + rest;
  }
  size_t p = 0;
  while (p < rest.size()) {
    while (p < rest.size() && rest[p] == '/') ++p;
    if (p >= rest.size()) break;
    size_t e = rest.find('/', p);
    std::string comp = rest.substr(p, e == std::string::npos ? std::string::npos : e - p);
    p = e == std::string::npos ? rest.size() : e;
    int found = -1;
    for (int c : children_in(cur, bit))
      if (name_matches(g_nodes[c], comp) || g_nodes[c].cls == comp) { found = c; break; }
    if (found < 0) return -1;
    cur = found;
  }
  return cur;
}

std::string path_of(int i, const std::string& plane) {
  int bit = plane_bit(plane);
  std::vector<std::string> comps;
  int stop = bit == 2 ? g_dt_root : 0;
  for (int c = i; c >= 0 && c != stop; c = g_nodes[c].parent) comps.push_back(g_nodes[c].name);
  std::string r = plane + ":";
  if (comps.empty()) return r + "/";
  for (auto it = comps.rbegin(); it != comps.rend(); ++it) r += "/" + *it;
  return r;
}

bool matches(int i, const Value& m);

bool prop_match(const Value& props, const Value& want) {
  for (const auto& kv : want.dict) {
    const Value* have = props.get(kv.first.c_str());
    if (!have || !equal(*have, kv.second)) return false;
  }
  return true;
}

bool matches(int i, const Value& m) {
  const Node& n = g_nodes[i];
  // A program kept from the GPU finds no accelerator, and Metal gives it no device.
  if ((n.cls == "RgfxAccelerator" || (n.name == "IntelAccelerator" && n.parent >= 0 &&
                                      g_nodes[n.parent].cls == "RgfxAccelerator")) &&
      gpu::kept_from_here())
    return false;
  if (const Value* v = m.get("IOProviderClass"))
    if (!conforms(n, v->s)) return false;
  if (const Value* v = m.get("IOClass"))
    if (!conforms(n, v->s)) return false;
  if (const Value* v = m.get("IONameMatch")) {
    bool any = false;
    if (v->t == Value::kString) any = name_matches(n, v->s);
    for (const auto& x : v->arr) any = any || name_matches(n, x.s);
    if (!any) return false;
  }
  Value snapshot;
  const Value& props = node_properties(i, snapshot);
  if (const Value* v = m.get("IOPropertyMatch")) {
    if (v->t == Value::kDict && !prop_match(props, *v)) return false;
    if (v->t == Value::kArray) {
      bool any = false;
      for (const auto& x : v->arr) any = any || prop_match(props, x);
      if (!any) return false;
    }
  }
  if (const Value* v = m.get("IOPropertyExistsMatch")) {
    if (v->t == Value::kString && !n.props.get(v->s.c_str())) return false;
  }
  if (const Value* v = m.get("IOPathMatch"))
    if (from_path(v->s) != i) return false;
  if (const Value* v = m.get("IORegistryEntryID"))
    if (v->num != n.id) return false;
  if (const Value* v = m.get("IOParentMatch"))
    if (n.parent < 0 || !matches(n.parent, *v)) return false;
  if (const Value* v = m.get("IOResourceMatch")) {
    int res = -1;
    for (size_t k = 0; k < g_nodes.size(); ++k)
      if (g_nodes[k].cls == "IOResources") res = static_cast<int>(k);
    if (res < 0 || !g_nodes[res].props.get(v->s.c_str())) return false;
    // the resource itself is published on IOResources
  }
  // Any other key is a property the entry must have with the same value (IOBSDNameMatching
  // gives {"BSD Name": ...}, IOServiceMatching plus property keys, ...).
  static const char* const kSpecial[] = {
      "IOProviderClass", "IOClass", "IONameMatch", "IOPropertyMatch", "IOPropertyExistsMatch",
      "IOPathMatch", "IORegistryEntryID", "IOParentMatch", "IOResourceMatch", "IOMatchCategory",
      "IOProbeScore", "IOKitDebug", "IOUserClientClass", "IOMatchedPersonality", "IONameMatched",
      "IOMatchedAtBoot", "IOServiceMatchDeferred"};
  for (const auto& kv : m.dict) {
    bool special = false;
    for (const char* k : kSpecial) special = special || kv.first == k;
    if (special) continue;
    if (kv.first == "IOLocationMatch") return false;
    const char* key = kv.first == "IOBSDName" ? "BSD Name" : kv.first.c_str();
    const Value* have = props.get(key);
    if (!have || !equal(*have, kv.second)) return false;
  }
  return true;
}

std::vector<int> match_all(const Value& m) {
  std::vector<int> r;
  for (size_t i = 0; i < g_nodes.size(); ++i)
    if (matches(static_cast<int>(i), m)) r.push_back(static_cast<int>(i));
  return r;
}

// ---- per-process objects ----------------------------------------------------------------------

struct Iterator {
  std::vector<int> items;
  std::atomic<size_t> pos{0};
};
ObjectList<Iterator> g_iters;
struct Connection {
  int node;
  uint32_t type;
  bool home_button = false;
  uint64_t report_queue = 0;
  uint32_t* fast_path = nullptr;  // a FastPath client's mapping: u32 size, then the latest event
};
ObjectList<Connection> g_conns;

// The client of IOHIDLib's FastPath (locationd's device motion): reads the latest event
// through a mapping of its own instead of the queue.
constexpr uint32_t kHidFastPathClientType = 2;
constexpr uint64_t kFastPathBytes = 0x10000;

void release_fast_path(Connection& c) {
  if (!c.fast_path) return;
  vm::deallocate(reinterpret_cast<uint64_t>(c.fast_path), kFastPathBytes);
  c.fast_path = nullptr;
}

uint32_t object_port(int node) {
  if (node < 0) return 0;
  return ipc::io_object_port(static_cast<uint32_t>(node));
}

uint32_t iterator_port(std::vector<int> items) {
  return ipc::kobject_port(Kobj::kIoIterator, g_iters.add(std::move(items)));
}

// ---- request reading ----------------------------------------------------------------------

class Reader {
 public:
  explicit Reader(const Request& rq) : p_(rq.data), end_(rq.data + rq.data_size) {}
  uint32_t u32() { uint32_t v; memcpy(&v, p_, 4); p_ += 4; return v; }
  uint64_t u64() { uint64_t v; memcpy(&v, p_, 8); p_ += 8; return v; }
  std::string cstr() {  // c_string[*:N]: offset, count, bytes (count includes the NUL)
    u32();
    uint32_t n = u32();
    std::string s(reinterpret_cast<const char*>(p_), n);
    p_ += (n + 3) & ~3u;
    while (!s.empty() && s.back() == 0) s.pop_back();
    return s;
  }
  std::string inband() {
    uint32_t n = u32();
    std::string s(reinterpret_cast<const char*>(p_), n);
    p_ += (n + 3) & ~3u;
    return s;
  }
  std::vector<uint64_t> scalars() {
    uint32_t n = u32();
    std::vector<uint64_t> v(n);
    if (n) memcpy(v.data(), p_, n * 8ull);
    p_ += n * 8ull;
    return v;
  }

  bool interest(std::string& type, uint64_t (&refs)[8], bool wide) {
    if (end_ - p_ < 8) return false;
    const uint32_t offset = u32();
    const uint32_t size = u32();
    const uint64_t padded = (uint64_t{size} + 3) & ~uint64_t{3};
    if (offset || !size || padded + 4 > static_cast<uint64_t>(end_ - p_) || p_[size - 1] != 0)
      return false;
    type.assign(reinterpret_cast<const char*>(p_), size - 1);
    p_ += padded;
    const uint32_t count = u32();
    const uint32_t width = wide ? sizeof(uint64_t) : sizeof(uint32_t);
    if (count > std::size(refs) || end_ - p_ < count * width) return false;
    for (uint32_t i = 0; i < count; ++i) refs[i] = wide ? u64() : u32();
    return true;
  }

 private:
  const uint8_t* p_;
  const uint8_t* end_;
};

bool parse_matching(const std::string& s, Value* m) {
  if (!s.empty() && (static_cast<uint8_t>(s[0]) == 0xd3 || static_cast<uint8_t>(s[0]) == 0xd4))
    return BinParser(reinterpret_cast<const uint8_t*>(s.data()), s.size()).parse(m);
  return XmlParser(s).parse(m);
}

std::string describe(const Value& m) {
  std::string x;
  xml(x, m);
  return x.size() > 300 ? x.substr(0, 300) + "..." : x;
}

// Property bytes as io_registry_entry_get_property_bytes returns them.
bool prop_bytes(const Value& v, std::string* out) {
  switch (v.t) {
    case Value::kData: *out = v.s; return true;
    case Value::kString: *out = v.s; out->push_back(0); return true;
    case Value::kNumber: out->assign(reinterpret_cast<const char*>(&v.num), v.bits <= 32 ? 4 : 8); return true;
    // OSBoolean's bytes: "Yes" or "No" with the NUL, as XNU makes them.
    case Value::kBool: out->assign(v.b ? "Yes\0" : "No\0", v.b ? 4 : 3); return true;
    default: return false;
  }
}

// OOL replies keep their bytes alive until the reply is copied (synchronously).
std::vector<uint8_t> g_ool;

void ool_reply(ReplySpec& out, const std::vector<uint8_t>& bytes) {
  g_ool = bytes;
  out.has_ool = true;
  out.ool = g_ool.data();
  out.ool_len = static_cast<uint32_t>(g_ool.size());
}

// The display. A swap makes a surface the front buffer: the framebuffer holds it (it
// stays mapped) until another takes its place, and the panel link reads it when it has
// something to send, as a panel scans out the buffer it is given: not once per swap
// (backboardd swaps sixty times a second, mostly the same picture).
struct FrontBuffer {
  std::mutex lock;  // its fields
  uint32_t id = 0;
  bool pre_read = false;  // Intel display pipe already ran iosurface::cpu_reads()
  hostlink::Picture picture{};
};
FrontBuffer g_fronts[2];
#ifdef __x86_64__
// Only the primary display worker prepares new frames. Other threads may
// consume, discard or release them, and must never overwrite a leased slot.
struct PanelExports {
  std::atomic<bool> enabled{false};
  std::atomic<bool> busy[2]{};
  hostlink::GpuFrame pending{};  // primary front lock
  unsigned next = 0, misses = 0;

  void discard(hostlink::GpuFrame& f) {
    if (f.fd < 0) return;
    ::close(f.fd);
    busy[f.slot / 2].store(false);
    f = {};
  }
  bool prepare(uint32_t id, hostlink::GpuFrame& out) {
    if (!enabled.load()) return false;
    if (misses >= 4) {
      if (++misses < 72) return false;
      misses = 0;
    }
    iosurface::Props lay;
    void* base = nullptr;
    if (!iosurface::hold(id, &lay, &base)) return false;
    const bool matches = lay.width >= 320 && lay.width <= 4095 &&
        lay.height >= 320 && lay.height <= 4095 && lay.plane_count == 0 &&
        lay.bytes_per_element == 4 && lay.element_width == 1 && lay.element_height == 1 &&
        lay.bytes_per_row >= lay.width * 4 && lay.bytes_per_row <= lay.alloc_size / lay.height;
    iosurface::unhold(id);  // the pipe holds the surface for the entire transaction
    if (!matches) return false;
    for (unsigned i = 0; i < 2; ++i) {
      const unsigned index = (next + i) % 2;
      if (busy[index].exchange(true)) continue;
      out.slot = index * 2;
      out.width = lay.width;
      out.height = lay.height;
      if (!gpu::scanout_copy(id, out)) {
        busy[index].store(false);
        ++misses;
        return false;
      }
      next = 1 - index;
      misses = 0;
      return true;
    }
    return false;
  }
};
PanelExports g_exports;
thread_local hostlink::GpuFrame t_export;
#endif
// The surface a thread of the link reads: held for the read, so its pages stay.
thread_local uint32_t t_front_read = 0;

// The link's read of the front buffer. It holds the surface, not the front buffer's lock:
// making the pixels current may wait for the GPU, whose work on the surface may wait for a
// swap to be shown, and showing one takes the lock. (So a swap may come meanwhile, and what
// is read is then a later picture of that surface: one that was or will be on the screen.)
bool front_lock(hostlink::Picture* out, unsigned head) {
  auto& front = g_fronts[head];
  uint32_t id;
  bool pre_read = false;
  {
    std::lock_guard<std::mutex> hold(front.lock);
    id = front.id;
    pre_read = front.pre_read;
    iosurface::Props lay;
    void* base = nullptr;
    if (!id || !iosurface::hold(id, &lay, &base)) return false;
    *out = front.picture;
  }
  // Tuxintosh: the panel skips this frame on failure and will not unlock it.
  // An Intel display pipe can already have synchronised its scanout surface.
  if (!pre_read && !iosurface::cpu_reads(id, head)) {
    iosurface::unhold(id);
    return false;
  }
  t_front_read = id;
  return true;
}
void front_unlock() {
  if (t_front_read) iosurface::unhold(t_front_read);
  t_front_read = 0;
}

// Whether the last swap went to the screen as the GPU's own picture (the host's display link),
// so the panel link has nothing to read of it.
std::atomic<bool> g_front_on_host{false};
// Tuxintosh: a committed GPU frame wakes the panel itself. Avoid rereading
// the same 8 MiB IOSurface each tick while the desktop is stationary.
std::atomic<bool> g_intel_scanout[2]{};

// `*copied` (with by_host): the host's display holds the picture in a buffer of its own, and
// reads the surface no more. `since_ns` (with by_host): when the compositor gave the swap, which
// the host times its part of the frame from (kernel/gpu_link.h's kPresent).
void present(uint32_t swap_id, uint32_t surface_id, bool by_host = false, bool* copied = nullptr,
             uint64_t since_ns = 0, uint32_t* deferred_front = nullptr, unsigned head = 0,
             bool pre_read = false) {
  auto& front = g_fronts[head];
  if (copied) *copied = false;
  if (surface_id != front.id) {
    iosurface::Props lay;
    void* base = nullptr;
    if (!iosurface::hold(surface_id, &lay, &base)) {
      ILOG(kMissing, "framebuffer: swap %u names surface %u, which does not exist", swap_id, surface_id);
      return;
    }
    uint32_t w = static_cast<uint32_t>(lay.width), h = static_cast<uint32_t>(lay.height);
    const bool rgba16f = lay.pixel_format == 0x52476841 && lay.bytes_per_element == 8;  // RGhA
    const uint64_t bpp = rgba16f ? 8 : 4;
    const uint64_t row_bytes = uint64_t{w} * bpp;
    uint64_t tail_rows = 0;
    const bool valid_layout =
        w && h && w <= 8192 && h <= 8192 && (rgba16f || lay.bytes_per_element == 4) &&
        lay.plane_count == 0 && lay.element_width == 1 && lay.element_height == 1 &&
        lay.bytes_per_row >= row_bytes &&
        !__builtin_mul_overflow(uint64_t{h - 1}, lay.bytes_per_row, &tail_rows) &&
        tail_rows <= lay.alloc_size && row_bytes <= lay.alloc_size - tail_rows;
    if (!valid_layout) {
      ILOG(kMissing,
           "framebuffer: swap %u surface %u invalid layout (%ux%u, bpe=%u, stride=%llu, planes=%u, elem=%ux%u, alloc=%llu)",
           swap_id, surface_id, w, h, lay.bytes_per_element,
           static_cast<unsigned long long>(lay.bytes_per_row), lay.plane_count,
           lay.element_width, lay.element_height, static_cast<unsigned long long>(lay.alloc_size));
      iosurface::unhold(surface_id);
      return;
    }
    uint32_t old;
    {
      std::lock_guard<std::mutex> hold(front.lock);
      old = front.id;
      front.id = surface_id;
      front.pre_read = pre_read;
      front.picture = {static_cast<const uint8_t*>(base), w, h, lay.bytes_per_row, rgba16f};
    }
    // Tuxintosh: Intel presents under the pipe mutex. The final release can
    // wait on the GPU. Transfer the old front-buffer hold to the worker.
    if (deferred_front) *deferred_front = old;
    else if (old) iosurface::unhold(old);
  } else {
    std::lock_guard<std::mutex> hold(front.lock);
    front.pre_read = pre_read;
  }
#ifdef __x86_64__
  if (!head) {
    std::lock_guard<std::mutex> hold(front.lock);
    g_exports.discard(g_exports.pending);
    if (g_exports.enabled.load() && t_export.fd >= 0 && front.id == surface_id) {
      g_exports.pending = t_export;
      t_export = {};
    }
  }
#endif
  hostlink::set_scanout(front_lock, front_unlock, head);
  if (gpu::glass()) g_intel_scanout[head].store(true);
  // The GPU's picture, where the host shows those: the surface's pages are not read at all.
  const uint64_t period_ns = hostlink::g_refresh_hz > 0 ? 1000000000ull / hostlink::g_refresh_hz : 0;
  const bool on_host = by_host && gpu::present_surface(surface_id, copied, since_ns, period_ns);
  // Only the original mobile swap queue can present directly to a GPU host.
  if (!head) g_front_on_host.store(on_host);
  if (!on_host) {
    const bool early = deferred_front && hostlink::g_early_readback && !hostlink::g_prepare_scanout;
    hostlink::changed(false, head, early);
  }
}

// A swap names, for each layer, a shared event to wait on and one to signal: the GPU's work
// on the layer's surface gives the first its value once the picture is in it, and the
// display gives the second its value once the surface is off the glass, which is what the
// compositor's next frame into that surface waits for (QuartzCore's CA::shared_event_submit
// and IOMobileFramebuffer.framework's kern_SwapSetEventWait and kern_SwapSetEventSignal;
// measured: its third frame waits for the first surface's event to reach the value its
// first swap named). A phone's framebuffer driver does both in the kernel. Here a thread of
// the process that swaps does, in the swaps' order, so SwapEnd returns at once as the
// driver's does; the events are the GPU's (kernel/gpu.h), a port of theirs a kernel object.
struct SwapEvent {
  uint64_t name;  // the event's port's
  uint64_t value;
};
struct Swap {
  uint32_t id = 0;
  uint32_t surface = 0;
  std::vector<SwapEvent> waits, signals;
  uint64_t queued_ns = 0;  // when SwapEnd gave it, CLOCK_MONOTONIC: the host times the frame from it
  bool blank = false;      // no swap: the panel is turned off, and shows no surface
};
// How long a swap waits for its picture before it is shown as it is.
constexpr uint32_t kSwapWaitMs = 1000;

std::mutex g_swaps_lock;
std::condition_variable g_swaps_changed;
std::deque<Swap> g_swaps;
int g_swaps_pid = 0;  // the process whose thread shows them

uint64_t frames_now_ns() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}
uint64_t frames_now_ms() { return frames_now_ns() / 1000000; }

// --log frames: once a second while swaps come, how many were shown, and how long they stood
// behind the swaps before them and then waited for their pictures (mean and longest).
void frames_note(uint64_t taken_ms, uint64_t queued_ms) {
  static uint64_t since = 0, shown = 0, queued = 0, waited = 0, longest = 0, last_queued = 0, last_shown = 0;
  // Each swap of the second as "a+b": the milliseconds from the swap before's SwapEnd to its
  // own, and from its own SwapEnd until it was shown; '<' before one given before the swap
  // before it was shown (the compositor a frame ahead of the display).
  static char each[900];
  static int each_len = 0;
  const uint64_t now = frames_now_ms();
  if (!since) since = now;
  ++shown;
  queued += taken_ms - queued_ms;
  waited += now - taken_ms;
  if (now - taken_ms > longest) longest = now - taken_ms;
  if (each_len < 880)
    each_len += snprintf(each + each_len, sizeof each - each_len, " %s%llu+%llu", queued_ms < last_shown ? "<" : "",
                         (unsigned long long)(last_queued ? queued_ms - last_queued : 0),
                         (unsigned long long)(now - queued_ms));
  last_queued = queued_ms, last_shown = now;
  if (now - since < 1000) return;
  logf("frames: %llu swaps in %llu ms; behind others %llu ms, for the picture %llu ms each (longest %llu);%s",
       (unsigned long long)shown, (unsigned long long)(now - since), (unsigned long long)(queued / shown),
       (unsigned long long)(waited / shown), (unsigned long long)longest, each);
  each_len = 0, each[0] = 0;
  since = now, shown = queued = waited = longest = 0;
}

void* show_swaps(void*) {
  std::vector<SwapEvent> shown;  // the signals of the swap on the glass
  bool settle = false;
  for (;;) {
    Swap swap;
    {
      std::unique_lock<std::mutex> hold(g_swaps_lock);
      while (g_swaps.empty()) {
        if (!settle) {
          g_swaps_changed.wait(hold);
        } else if (g_swaps_changed.wait_for(hold, std::chrono::milliseconds(100)) == std::cv_status::timeout) {
          // The last swap's picture is whole by now, where its event came before its copy.
          // (And one the GPU's host shows itself is read once it stands still, by a client
          // of the panel link that takes those: a tool's screenshot.)
          settle = false;
          hold.unlock();
          hostlink::changed(g_front_on_host.load());
          hold.lock();
        }
      }
      swap = std::move(g_swaps.front());
      g_swaps.pop_front();
    }
    if (swap.blank) {
      // The GPU's host shows the surface no longer, so the compositor may let go of it.
      if (g_front_on_host.exchange(false)) gpu::present_surface(0);
      continue;
    }
    const uint64_t taken_ms = frames_now_ms();
    for (const SwapEvent& e : swap.waits)
      if (!gpu::event_wait(e.name, e.value, kSwapWaitMs))
        ILOG(kMissing, "framebuffer: swap %u is shown before its event %llu reached %llu", swap.id,
             (unsigned long long)e.name, (unsigned long long)e.value);
    bool copied = false;
    if (swap.surface) present(swap.id, swap.surface, true, &copied, swap.queued_ns);
    if (log_on(Log::kFrames)) frames_note(taken_ms, swap.queued_ns / 1000000);
    // The surfaces of the swap before are off the glass.
    for (const SwapEvent& e : shown) gpu::event_signal(e.name, e.value);
    shown = std::move(swap.signals);
    // And this swap's own, where the screen shows a copy of it the host's display made: a
    // phone's panel scans the surface out until the next swap, this one does not. The
    // compositor has two surfaces, and draws its next frame into the one the swap before
    // showed; freed only as this swap is shown, that frame could not start on the GPU until
    // this one's picture was whole, and the GPU stood idle between frames. Freed here, the
    // next frame is on the GPU's queue behind this one's.
    if (copied) {
      for (const SwapEvent& e : shown) gpu::event_signal(e.name, e.value);
      shown.clear();
    }
    settle = true;
  }
  return nullptr;
}

// The panel is turned off: after the swaps given so far, it shows no surface.
void swaps_blank() {
  std::lock_guard<std::mutex> hold(g_swaps_lock);
  if (g_swaps_pid != getpid()) return;  // no swap of this process went to the GPU's host
  Swap blank;
  blank.blank = true;
  g_swaps.push_back(std::move(blank));
  g_swaps_changed.notify_one();
}

// The event a port of the caller's names in a swap's state: 0 where it is none of the GPU's.
uint64_t swap_event_name(uint32_t port) {
  uint64_t data = 0;
  if (!port || ipc::kobject_of(port, &data) != Kobj::kIoConnect || !(data & gpu::kEventPortTag)) return 0;
  return data & ~gpu::kEventPortTag;
}

// Tuxintosh: display-pipe transactions from Intel macOS.
#include "intel_display_pipe.h"

void swap_end(Swap swap) {
  std::unique_lock<std::mutex> hold(g_swaps_lock);
  if (g_swaps_pid != getpid()) {
    // No thread of this process shows swaps (yet, or it was a fork's parent's).
    if (swap.waits.empty() && swap.signals.empty()) {
      hold.unlock();
      if (swap.surface) present(swap.id, swap.surface);
      return;
    }
    g_swaps.clear();
    pthread_t thread;
    if (create_host_thread(&thread, nullptr, show_swaps, nullptr) != 0) {
      logf("ikernel: no thread for the display's swaps (errno %d)", errno);
      hold.unlock();
      if (swap.surface) present(swap.id, swap.surface);
      return;
    }
    pthread_detach(thread);
    g_swaps_pid = getpid();
  }
  swap.queued_ns = frames_now_ns();
  g_swaps.push_back(std::move(swap));
  g_swaps_changed.notify_all();
}

}  // namespace

void reset_after_fork() {
  g_iters.reset_after_fork();
  g_conns.reset_after_fork();
  gl_drawable::after_fork();
  if (gpu::glass()) intel_pipe::after_fork();
  new (&g_load_lock) Lock();
  if (!g_loaded.load(std::memory_order_relaxed)) {  // another thread of the parent's was at it, perhaps
    new (&g_nodes) std::vector<Node>();
    g_dt_root = g_battery = -1;
  }
  // Held, perhaps, by a thread that is not here; the swaps in it are the parent's to show.
  new (&g_swaps_lock) std::mutex();
  new (&g_swaps_changed) std::condition_variable();
  g_swaps.clear();
  g_swaps_pid = 0;
}

namespace {

// ---- input: the touch sensor and the buttons -------------------------------------------------
//
// IOHIDEventServices, as IOHIDFamily's event drivers are to user space: the client
// (IOHIDEventServicePlugin in the HID event system, backboardd) opens a user client of
// type 'esuc', maps the service's event queue (an IODataQueue) and gives a port that is
// sent a message when the queue goes from empty to not. Each queue entry is one
// IOHIDEvent with its children as IOHIDEventCreateWithBytes reads it from a queue: per
// event a header (u64 timestamp, u64 sender, u32 options, u32 attribute length, u32
// event count) and its data, a child after its parent (tests/guest/hidparse.c checks the
// layout against the firmware). What happens to the sensor and the buttons comes from
// the host over the panel link.

constexpr uint32_t kHidEventServiceClientType = 0x65737563;  // 'esuc'
constexpr uint32_t kHidQueueBytes = 0x10000;                // the whole mapping
// IODataQueueMemory: u32 queueSize, u32 head, u32 tail, entries (u32 size, data). After
// the queue an IODataQueueAppendix (u32 version, mach_msg_header_t) the client ignores.
constexpr uint32_t kHidQueueSize = kHidQueueBytes - 12 - 28;
constexpr uint32_t kUsagePageGenericDesktop = 0x01, kUsagePageKeyboard = 0x07, kUsagePageConsumer = 0x0C,
                   kUsagePageDigitizer = 0x0D;
constexpr uint32_t kUsagePointer = 0x02, kUsageKeyboard = 0x06, kUsageConsumerControl = 0x01, kUsageTouchScreen = 0x04;
// The motion sensors, as the DeviceTree describes them (device-usage-page and device-usage
// of accel, gyro and compass under the AOP): Apple's vendor page. Device motion and which
// way up the phone is held, which the AOP works out itself, as locationd looks them up:
// Apple's motion page, and the sensor page's device orientation.
constexpr uint32_t kUsagePageAppleVendor = 0xFF00, kUsagePageAppleVendorMotion = 0xFF0C, kUsagePageSensor = 0x20;
constexpr uint32_t kUsageAccel = 0x03, kUsageGyro = 0x09, kUsageCompass = 0x0A;
constexpr uint32_t kUsageDeviceMotion = 0x05, kUsageDeviceOrientation = 0x8A;
// The ring/silent switch: a key of the telephony page (Ringer) on a telephony device, down
// when the switch is at ring. backboardd reads its position at start with copyEvent and
// takes a phone that gives none for one at silent.
constexpr uint32_t kUsagePageTelephony = 0x0B, kUsageTelephonyPhone = 0x01, kUsageRinger = 0x2E;

struct HidService {
  int node = -1;
  uint32_t usage_page = 0, usage = 0;  // PrimaryUsagePage, PrimaryUsage: which of the host's events it reports
  uint32_t* queue = nullptr;     // mapped in the guest (this process is its only client)
  uint32_t notify_port = 0;      // the client's receive right, by name
  uint64_t input_time = 0;       // the mach time of its latest event: its queue's times do not go back
};
std::mutex g_hid_lock;
std::vector<HidService> g_hid;   // the services with a client
bool g_ringer_on = true;         // the switch's position: at ring until the host says otherwise
struct { bool down, from_edge; int source; float x, y; } g_fingers[5];
struct {
  bool down[2];
  bool moved, two_finger, dragging;
  int source;
  float start_x, start_y, last_x[2], last_y[2];
  uint64_t last_tap_ns;
} g_trackpad{};

// The service of a node (made on first use), or of a usage page. Lock held.
HidService* hid_service(int node) {
  for (auto& h : g_hid)
    if (h.node == node) return &h;
  HidService h;
  h.node = node;
  if (const Value* v = g_nodes[node].props.get("PrimaryUsagePage")) h.usage_page = static_cast<uint32_t>(v->num);
  if (const Value* v = g_nodes[node].props.get("PrimaryUsage")) h.usage = static_cast<uint32_t>(v->num);
  g_hid.push_back(h);
  return &g_hid.back();
}

HidService* hid_service_for(uint32_t page, uint32_t usage) {
  for (auto& h : g_hid)
    if (h.usage_page == page && h.usage == usage) return &h;
  return nullptr;
}

uint64_t now_ns() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

// The mach time of a moment of the host's monotonic clock, for an input event that says
// when it happened (0, or a time that cannot be one: now). Never before floor, the one
// given last to the same queue, which it becomes: a queue's times do not go back, while
// each sensor's are its own. Lock held.
uint64_t mach_time_of(uint64_t& floor, uint64_t host_ns) {
  uint64_t at = commpage::absolute_time();
  if (host_ns) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now_ns = static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
    constexpr uint64_t rate = commpage::kFrequency;
    // An app that was held up hands on what it has late: a quarter of a second is believed.
    if (host_ns <= now_ns && now_ns - host_ns < 250000000ull) at -= (now_ns - host_ns) * rate / 1000000000ull;
  }
  if (at < floor) at = floor;
  floor = at;
  return at;
}

// --log frames: once a second while a finger moves, how its samples were spaced as they
// arrived and as the times they carry say (the link's 'IDTM'): how many came within a
// millisecond of the one before, and the longest gap. Lock held.
void touches_note(uint64_t arrived, uint64_t stamped) {
  static uint64_t since = 0, moves = 0, last[2], close[2], longest[2];
  constexpr uint64_t rate = commpage::kFrequency;
  const uint64_t at[2] = {arrived, stamped};
  if (moves && arrived - last[0] > rate / 4) moves = 0;  // another touch: its first sample has no gap
  if (!moves) since = arrived, close[0] = close[1] = longest[0] = longest[1] = 0;
  for (int k = 0; k < 2; ++k) {
    const uint64_t gap = moves ? (at[k] - last[k]) * 1000000 / rate : 0;  // microseconds
    if (moves && gap < 1000) ++close[k];
    if (gap > longest[k]) longest[k] = gap;
    last[k] = at[k];
  }
  ++moves;
  if (arrived - since < rate) return;
  logf("touches: %llu moves in %llu ms; as they arrived %llu within 1 ms of the one before, longest gap %.1f ms; "
       "by their times %llu, %.1f ms",
       (unsigned long long)moves, (unsigned long long)((arrived - since) * 1000 / rate), (unsigned long long)close[0],
       longest[0] / 1000.0, (unsigned long long)close[1], longest[1] / 1000.0);
  moves = 0;
}

struct HidEventHeader {
  uint64_t timestamp, sender;
  uint32_t options, attribute_length, event_count;
} __attribute__((packed));

struct HidDigitizerEventData {  // IOHIDDigitizerEventData, 160 bytes
  uint32_t size, type, options;
  uint8_t depth, reserved[3];
  double x, y, z;  // 0..1 across the surface
  uint32_t transducer_index, transducer_type, identity, event_mask, child_event_mask, button_mask;
  double tip_pressure, barrel_pressure, twist;
  uint32_t orientation_type, pad;
  double quality, density, irregularity, major_radius, minor_radius, accuracy;
  uint32_t generation, will_update_mask, did_update_mask, pad2;
};
static_assert(sizeof(HidDigitizerEventData) == 160);

struct HidKeyboardEventData {  // IOHIDKeyboardEventData, 32 bytes
  uint32_t size, type, options;
  uint8_t depth, reserved[3];
  uint16_t usage_page, usage;
  uint32_t down, flags, press_count;
};
static_assert(sizeof(HidKeyboardEventData) == 32);

struct HidPointerEventData {  // IOHIDPointerEventData, 48 bytes
  uint32_t size, type, options;
  uint8_t depth, reserved[3];
  double x, y, z;
  uint32_t button_mask, pad;
};
static_assert(sizeof(HidPointerEventData) == 48);

constexpr uint32_t kHidOptAbsolute = 1;

#include "hid_queue.h"

bool hid_wake(HidService& d) {
  uint32_t msg[6] = {20 /*MAKE_SEND*/, 24, d.notify_port, 0, 0, 0};
  return ipc::kernel_send(d.notify_port, 20, reinterpret_cast<const uint8_t*>(msg), sizeof msg) == 0;
}

// A pointer service can receive thousands of reports per second. Keep native
// packets on the fast path. Once the guest falls behind, combine only adjacent
// motion in a bounded private queue while retaining wheel and button ordering.
struct PointerDelivery {
  static constexpr uint32_t highWater = 8192;
  HidPending pending;
  std::condition_variable changed;
  bool armed = false;
  int node = -1;
  pid_t worker = 0;
  // All operations and changes to g_hid are serialized by g_hid_lock.
  bool post(HidService& d, const void* data, uint32_t size) {
    const HidRing ring{d.queue};
    if (ring.used() >= highWater) return false;
    auto result = ring.push(data, size);
    if (result == HidRing::Result::wake) hid_wake(d);
    return result != HidRing::Result::full;
  }
  void drain(HidService& d) {
    while (!pending.events.empty()) {
      const auto& e = pending.events.front();
      if (!post(d, e.data, e.size)) break;
      pending.events.pop_front();
    }
  }
  static void* monitor(void* arg) {
    auto& self = *static_cast<PointerDelivery*>(arg);
    std::unique_lock<std::mutex> lock(g_hid_lock);
    for (;;) {
      self.changed.wait(lock, [&] { return self.armed; });
      // Check once after activity, never poll an idle desktop. Retry quickly
      // while flushing a backlog and back off if the reader is suspended.
      unsigned delay = self.pending.events.empty() ? 25 : 2;
      unsigned stalled = 0;
      uint32_t last = UINT32_MAX;
      while (self.armed) {
        self.changed.wait_for(lock, std::chrono::milliseconds(delay));
        HidService* d = hid_service_for(kUsagePageGenericDesktop, kUsagePointer);
        if (!d || d->node != self.node || !d->notify_port || !d->queue) {
          self.pending.events.clear();
          self.armed = false;
          break;
        }
        const HidRing ring{d->queue};
        uint32_t h = ring.head();
        if (h == ring.tail() && self.pending.events.empty()) {
          self.armed = false;
          break;
        }
        if (h != last) { last = h; stalled = 0; }
        else ++stalled;
        // Retry a missed or failed wake, even when the ring is completely
        // full or the last event was an up. A queued wake is already enough.
        if (stalled && h != ring.tail() && !ipc::peek(d->notify_port, nullptr)) hid_wake(*d);
        self.drain(*d);
        delay = stalled >= 5 ? 250 : (stalled >= 2 || self.pending.events.empty()) ? 25 : 2;
      }
    }
  }
  void enqueue(HidService& d, const void* data, uint32_t size) {
    if (worker != getpid()) {
      pthread_t thread;
      if (create_host_thread(&thread, nullptr, monitor, this) != 0) {
        // Retain basic input and wake a stalled reader under thread pressure.
        if (HidRing{d.queue}.push(data, size) != HidRing::Result::posted &&
            !ipc::peek(d.notify_port, nullptr)) hid_wake(d);
        return;
      }
      pthread_detach(thread);
      worker = getpid();
    }
    if (node != d.node) { pending.events.clear(); node = d.node; }
    const bool buffered = !pending.events.empty();
    if (buffered) drain(d);
    if (!pending.events.empty() || !post(d, data, size)) pending.append(data, size);
    if (!armed || (!buffered && !pending.events.empty())) {
      armed = true;
      changed.notify_one();
    }
  }
};

// Lossless keyboard delivery: never drop a key-down or key-up when WindowServer
// lags behind or misses a wake notification.
struct KeyboardDelivery {
  struct Event {
    uint32_t size;
    uint8_t data[128];
  };
  static constexpr size_t kLimit = 512;
  std::deque<Event> pending;
  std::condition_variable changed;
  bool armed = false;
  int node = -1;
  pid_t worker = 0;
  bool post(HidService& d, const void* data, uint32_t size) {
    auto result = HidRing{d.queue}.push(data, size);
    if (result == HidRing::Result::wake) hid_wake(d);
    return result != HidRing::Result::full;
  }
  void drain(HidService& d) {
    while (!pending.empty()) {
      const auto& e = pending.front();
      if (!post(d, e.data, e.size)) break;
      pending.pop_front();
    }
  }
  static void* monitor(void* arg) {
    auto& self = *static_cast<KeyboardDelivery*>(arg);
    std::unique_lock<std::mutex> lock(g_hid_lock);
    for (;;) {
      self.changed.wait(lock, [&] { return self.armed; });
      unsigned delay = self.pending.empty() ? 15 : 2;
      unsigned stalled = 0;
      uint32_t last = UINT32_MAX;
      while (self.armed) {
        self.changed.wait_for(lock, std::chrono::milliseconds(delay));
        HidService* d = hid_service_for(kUsagePageGenericDesktop, kUsageKeyboard);
        if (!d || d->node != self.node || !d->notify_port || !d->queue) {
          self.pending.clear();
          self.armed = false;
          break;
        }
        const HidRing ring{d->queue};
        uint32_t h = ring.head();
        if (h == ring.tail() && self.pending.empty()) {
          self.armed = false;
          break;
        }
        if (h != last) { last = h; stalled = 0; }
        else ++stalled;
        if (stalled && h != ring.tail() && !ipc::peek(d->notify_port, nullptr)) hid_wake(*d);
        self.drain(*d);
        delay = stalled >= 5 ? 200 : (stalled >= 2 || self.pending.empty()) ? 15 : 2;
      }
    }
  }
  void enqueue(HidService& d, const void* data, uint32_t size) {
    if (size > sizeof(Event::data)) return;
    if (worker != getpid()) {
      pthread_t thread;
      if (create_host_thread(&thread, nullptr, monitor, this) != 0) {
        if (HidRing{d.queue}.push(data, size) != HidRing::Result::posted &&
            !ipc::peek(d.notify_port, nullptr)) hid_wake(d);
        return;
      }
      pthread_detach(thread);
      worker = getpid();
    }
    if (node != d.node) { pending.clear(); node = d.node; }
    const bool buffered = !pending.empty();
    if (buffered) drain(d);
    if (!pending.empty() || !post(d, data, size)) {
      if (pending.size() < kLimit) {
        auto& e = pending.emplace_back();
        e.size = size;
        memcpy(e.data, data, size);
      }
    }
    if (!armed || (!buffered && !pending.empty())) {
      armed = true;
      changed.notify_one();
    }
  }
};

// The HID client owns its queue and notification port for the life of this
// process. Do not start workers in clients which never receive pointer/keyboard input.
void hid_enqueue(HidService& d, const void* data, uint32_t size) {
  if (!d.queue || !d.notify_port) return;
  if (d.usage_page == kUsagePageGenericDesktop && d.usage == kUsagePointer) {
    static PointerDelivery* const pointer = new PointerDelivery();
    pointer->enqueue(d, data, size);
    return;
  }
  if (d.usage_page == kUsagePageGenericDesktop && d.usage == kUsageKeyboard) {
    static KeyboardDelivery* const keyboard = new KeyboardDelivery();
    keyboard->enqueue(d, data, size);
    return;
  }
  auto result = HidRing{d.queue}.push(data, size);
  if (result == HidRing::Result::wake ||
      (result == HidRing::Result::full && !ipc::peek(d.notify_port, nullptr))) hid_wake(d);
}

// A touch becomes what a digitizer driver reports: a hand event (the collection) with one
// finger event per contact.
void touch_from_host(HidService& d, uint32_t finger, uint32_t phase, float x, float y, uint64_t time_ns) {
  if (finger >= 5 || phase > 3) return;
  auto& f = g_fingers[finger];
  if ((phase == 0) == f.down) return;  // a second down, or a move or up with no contact
  f.x = x < 0 ? 0 : x > 1 ? 1 : x;
  f.y = y < 0 ? 0 : y > 1 ? 1 : y;
  f.down = phase < 2;
  enum : uint32_t { kRange = 1, kTouch = 2, kPosition = 4, kCancel = 1u << 7, kFromEdgeTip = 1u << 11 };  // kIOHIDDigitizerEvent*
  constexpr uint32_t kOptRange = 1u << 16, kOptTouch = 1u << 17, kOptDisplayIntegrated = 1u << 19;
  constexpr uint32_t kDigitizer = 11, kHand = 3, kFinger = 2;
  uint32_t change = phase == 1 ? kPosition : (kRange | kTouch);
  // A contact that begins at the rim of the sensor is a finger coming in over the edge
  // of the glass; the sensor says so, and edge swipes (Home, Control Center, back) are
  // only recognized for touches that began that way. 2 mm of the panel count as the rim.
  const float kRimX = 2.0f / 25.4f * kPanelPpi / kPanelWidth, kRimY = 2.0f / 25.4f * kPanelPpi / kPanelHeight;
  // The sensor keeps saying so for every report of that contact, to its lift: UIKit's edge pan
  // recognizers read the flag from each sample, and one that needs some travel before it
  // begins (the Home gesture from the bottom edge) fails on moves without it.
  if (phase == 0) f.from_edge = f.x < kRimX || f.x > 1 - kRimX || f.y < kRimY || f.y > 1 - kRimY;
  if (phase == 3) change |= kCancel;
  if (f.from_edge) change |= kFromEdgeTip;
  bool any = false;
  for (auto& g : g_fingers) any |= g.down;

  struct Element {
    HidEventHeader h;
    HidDigitizerEventData e;
  } __attribute__((packed));
  Element q[6] = {};
  HidEventHeader head{};
  const uint64_t arrived = commpage::absolute_time();
  head.timestamp = mach_time_of(d.input_time, time_ns);
  if (phase == 1 && log_on(Log::kFrames)) touches_note(arrived, head.timestamp);
  head.sender = g_nodes[d.node].id;
  head.options = kHidOptAbsolute | (any ? kOptRange | kOptTouch : 0);
  HidDigitizerEventData hand{};
  hand.size = sizeof hand;
  hand.type = kDigitizer;
  hand.options = head.options | kOptDisplayIntegrated;
  hand.x = f.x;
  hand.y = f.y;
  hand.transducer_type = kHand;
  hand.event_mask = change & ~kFromEdgeTip;
  uint32_t n = 1;
  for (uint32_t k = 0; k < 5; ++k) {
    auto& g = g_fingers[k];
    bool changed = k == finger;
    if (!g.down && !changed) continue;
    HidDigitizerEventData e{};
    e.size = sizeof e;
    e.type = kDigitizer;
    e.options = kHidOptAbsolute | (g.down ? kOptRange | kOptTouch : 0);
    e.depth = 1;
    e.x = g.x;
    e.y = g.y;
    e.transducer_index = k + 1;
    e.transducer_type = kFinger;
    e.identity = k + 2;
    e.event_mask = changed ? change : 0;
    e.orientation_type = 2;  // quality: the values the firmware gives a finger event
    e.quality = e.density = e.irregularity = 1.0;
    e.major_radius = e.minor_radius = 5.0;
    hand.child_event_mask |= e.event_mask;
    q[n].h = head;
    q[n].h.options = e.options;
    q[n++].e = e;
  }
  q[0].h = head;
  q[0].e = hand;
  for (uint32_t k = 0; k < n; ++k) q[k].h.event_count = n;
  hid_enqueue(d, q, n * static_cast<uint32_t>(sizeof(Element)));
}

// A button is a key of the consumer page (0x30 power: the side button, 0xE9 and 0xEA
// volume), down or up.
void enqueue_key(HidService& d, uint32_t usage_page, uint32_t usage, bool down, uint64_t timestamp = 0) {
  struct {
    HidEventHeader h;
    HidKeyboardEventData e;
  } __attribute__((packed)) q{};
  q.h.timestamp = timestamp ? timestamp : mach_time_of(d.input_time, 0);
  q.h.sender = g_nodes[d.node].id;
  q.h.options = kHidOptAbsolute;
  q.h.event_count = 1;
  q.e.size = sizeof q.e;
  q.e.type = 3;  // keyboard
  q.e.options = kHidOptAbsolute;
  q.e.usage_page = static_cast<uint16_t>(usage_page);
  q.e.usage = static_cast<uint16_t>(usage);
  q.e.down = down;
  q.e.press_count = 1;
  hid_enqueue(d, &q, sizeof q);
}

// A wheel's turn is a scroll event along y (a watch's Digital Crown: UIKit makes its wheel
// event of one). The event's data is an axis event's: the three axes as 16.16 fixed point,
// as IOHIDEventCreateScrollEvent of this firmware stores them.
struct HidScrollEventData {  // IOHIDScrollEventData, 28 bytes
  uint32_t size, type, options;
  uint8_t depth, reserved[3];
  int32_t x, y, z;
};
static_assert(sizeof(HidScrollEventData) == 28);

void wheel_from_host(HidService& d, float turn, float horizontal = 0, uint64_t time_ns = 0) {
  if (!(turn > -4096.f && turn < 4096.f && horizontal > -4096.f && horizontal < 4096.f)) return;
  struct {
    HidEventHeader h;
    HidScrollEventData e;
  } __attribute__((packed)) q{};
  q.h.timestamp = mach_time_of(d.input_time, time_ns);
  q.h.sender = g_nodes[d.node].id;
  q.h.event_count = 1;
  q.e.size = sizeof q.e;
  q.e.type = 6;  // scroll
  q.e.x = static_cast<int32_t>(horizontal * 65536.f);
  q.e.y = static_cast<int32_t>(turn * 65536.f);
  if (!q.e.x && !q.e.y) return;
  hid_enqueue(d, &q, sizeof q);
}

struct HidMotionEventData {  // IOHIDMotionEventData, 40 bytes (tests/guest/hidmotion.c)
  uint32_t size, type, options;
  uint8_t depth, reserved[3];
  int32_t x, y, z;  // 16.16
  uint32_t motion_type, motion_subtype, sequence;
};
static_assert(sizeof(HidMotionEventData) == 40);

// A sample of a motion sensor: type 13 accelerometer (g), 20 gyro (degrees a second: CoreMotion
// gives its clients radians), 21 compass (µT); x, y, z on the device's axes as iOS has them.
void motion_from_host(HidService& d, uint32_t type, double x, double y, double z, uint64_t time_ns) {
  static uint32_t sequence;
  struct {
    HidEventHeader h;
    HidMotionEventData e;
  } __attribute__((packed)) q{};
  q.h.timestamp = mach_time_of(d.input_time, time_ns);
  q.h.sender = g_nodes[d.node].id;
  q.h.event_count = 1;
  q.e.size = sizeof q.e;
  q.e.type = type;
  auto fixed = [](double v) { return static_cast<int32_t>(v * 65536.0); };
  q.e.x = fixed(x);
  q.e.y = fixed(y);
  q.e.z = fixed(z);
  q.e.sequence = ++sequence;
  hid_enqueue(d, &q, sizeof q);
}

struct HidOrientationEventData {  // IOHIDOrientationEventData, 36 bytes (tests/guest/hidmotion.c)
  uint32_t size, type, options;
  uint8_t depth, reserved[3];
  uint32_t usage, unused[3];  // orientation_type 1: the device orientation, as a usage
  uint32_t orientation_type;
};
static_assert(sizeof(HidOrientationEventData) == 36);

// Which way up the phone is held, as UIDeviceOrientation numbers it (1 portrait .. 6 face
// down): locationd takes usage 100 + it. The AOP's time of the sample comes in a child, a
// vendor-defined event (Apple's page 0xFF15, usage 2, a u64): locationd skips an orientation
// whose time is not after the last one's. Each event of a queue entry has its own header.
void orientation_from_host(HidService& d, uint32_t orientation, uint64_t time_ns) {
  if (orientation < 1 || orientation > 6) return;
  struct {
    HidEventHeader h;
    HidOrientationEventData e;
    HidEventHeader child_h;
    uint32_t size, type, options;
    uint8_t depth, reserved[3];
    uint16_t usage_page, usage;
    uint32_t version, length;
    uint64_t time;
  } __attribute__((packed)) q{};
  q.h.timestamp = mach_time_of(d.input_time, time_ns);
  q.h.sender = g_nodes[d.node].id;
  q.h.event_count = 2;
  q.e.size = sizeof q.e;
  q.e.type = 10;  // kIOHIDEventTypeOrientation
  q.e.usage = 100 + orientation;
  q.e.orientation_type = 1;
  q.child_h = q.h;
  q.child_h.event_count = 1;
  q.size = sizeof q - offsetof(decltype(q), size);
  q.type = 1;  // kIOHIDEventTypeVendorDefined
  q.depth = 1;
  q.usage_page = 0xFF15;
  q.usage = 2;
  q.length = sizeof q.time;
  q.time = q.h.timestamp;
  hid_enqueue(d, &q, sizeof q);
}

// Device motion as the AOP reports it: CoreMotion's report, version 3, in a vendor-defined
// event of the motion page.
struct DeviceMotionReport {
  uint8_t version, status_low, status_high, reserved[9];
  float attitude[4];  // quaternion x, y, z, w
  float rotation_rate[3], user_acceleration[3];
  uint8_t trailer[8];
};
static_assert(sizeof(DeviceMotionReport) == 60);

struct HidDeviceMotionEvent {
  HidEventHeader h;
  uint32_t size, type, options;
  uint8_t depth, reserved[3];
  uint16_t usage_page, usage;
  uint32_t version, length;
  DeviceMotionReport report;
} __attribute__((packed));
static_assert(sizeof(HidDeviceMotionEvent) == 116);

// The latest device motion, for the FastPath clients of every process (shared memory, made
// before the first fork). time_ns: when, on the host's monotonic clock.
struct LatestMotion {
  shm::Lock lock;
  uint64_t time_ns;
  HidDeviceMotionEvent event;
};
LatestMotion* g_latest_motion;

void device_motion_from_host(int node, const float* m, uint64_t time_ns) {
  static uint64_t floor;  // its queue's, and the FastPath clients': one service reports device motion
  HidDeviceMotionEvent e{};
  e.h = {mach_time_of(floor, time_ns), g_nodes[node].id, 1, 0, 1};
  e.size = sizeof e - sizeof e.h;
  e.type = 1;  // kIOHIDEventTypeVendorDefined
  e.options = 1;
  e.usage_page = kUsagePageAppleVendorMotion;
  e.usage = kUsageDeviceMotion;
  e.length = sizeof e.report;
  e.report.version = 3;
  e.report.status_high = 1;  // the attitude is known
  memcpy(e.report.attitude, m, 16);
  memcpy(e.report.rotation_rate, m + 4, 12);
  memcpy(e.report.user_acceleration, m + 7, 12);
  {
    shm::Hold hold(g_latest_motion->lock);
    g_latest_motion->time_ns = time_ns ? time_ns : now_ns();
    g_latest_motion->event = e;
  }
  for (auto& h : g_hid)
    if (h.node == node) hid_enqueue(h, &e, sizeof e);
}

// The host's motion sensors: their services' usages and the events they report.
struct MotionSensor {
  hostlink::Sensor sensor;
  uint32_t page, usage, event_type;
};
constexpr MotionSensor kMotionSensors[] = {
    {hostlink::kAccelerometer, kUsagePageAppleVendor, kUsageAccel, 13},
    {hostlink::kGyro, kUsagePageAppleVendor, kUsageGyro, 20},
    {hostlink::kMagnetometer, kUsagePageAppleVendor, kUsageCompass, 21},
    {hostlink::kDeviceMotion, kUsagePageAppleVendorMotion, kUsageDeviceMotion, 1},
    {hostlink::kOrientation, kUsagePageSensor, kUsageDeviceOrientation, 10}};

const MotionSensor* motion_sensor_of(uint32_t page, uint32_t usage) {
  for (const auto& m : kMotionSensors)
    if (m.page == page && m.usage == usage) return &m;
  return nullptr;
}

// The registry's HID service of a usage pair, or -1.
int hid_node_of(uint32_t page, uint32_t usage) {
  for (size_t n = 0; n < g_nodes.size(); ++n) {
    const Value* p = g_nodes[n].props.get("PrimaryUsagePage");
    const Value* u = g_nodes[n].props.get("PrimaryUsage");
    if (p && u && p->num == page && u->num == usage && conforms(g_nodes[n], "IOHIDEventService"))
      return static_cast<int>(n);
  }
  return -1;
}

const MotionSensor* motion_sensor_of(int node) {
  const Value* page = g_nodes[node].props.get("PrimaryUsagePage");
  const Value* usage = g_nodes[node].props.get("PrimaryUsage");
  if (!page || !usage) return nullptr;
  return motion_sensor_of(static_cast<uint32_t>(page->num), static_cast<uint32_t>(usage->num));
}

// Properties the HID event system sets on a service (io_registry_entry_set_properties or
// io_connect_set_properties: one OOL descriptor, serialized properties). On a motion sensor
// its ReportInterval, in microseconds, is how often its clients want samples, together (the
// most often any of them does), and 0 when none wants any: the host's sensor is turned on
// and off by it.
void motion_properties(int node, const Request& rq) {
  uint32_t count = 0;
  if (rq.bits & 0x80000000u /*MACH_MSGH_BITS_COMPLEX*/) memcpy(&count, rq.body, 4);
  if (!count || rq.size < 24 + 4 + 16 || rq.body[4 + 11] != 1 /*MACH_MSG_OOL_DESCRIPTOR*/) return;
  uint64_t addr;
  uint32_t size;
  memcpy(&addr, rq.body + 4, 8);
  memcpy(&size, rq.body + 4 + 12, 4);
  Value v;
  if (!vm::range_in_guest(addr, size) || !parse_matching(std::string(reinterpret_cast<const char*>(addr), size), &v))
    return;
  const Value* interval = v.get("ReportInterval");
  if (!interval || interval->t != Value::kNumber) return;
  const MotionSensor* m = motion_sensor_of(node);
  if (!m) return;
  ILOG(kMissing, "motion sensor %d: every %llu us", m->sensor, (unsigned long long)interval->integer());
  hostlink::sensor_interval(m->sensor, static_cast<uint32_t>(interval->integer()));
}

void pointer_from_host(HidService& d, double dx, double dy, uint32_t button_mask, uint64_t time_ns) {
  struct {
    HidEventHeader h;
    HidPointerEventData e;
  } __attribute__((packed)) q{};
  q.h.timestamp = mach_time_of(d.input_time, time_ns);
  q.h.sender = g_nodes[d.node].id;
  q.h.options = 0;  // relative
  q.h.event_count = 1;
  q.e.size = sizeof q.e;
  q.e.type = 17;  // kIOHIDEventTypePointer
  q.e.options = 0;
  q.e.x = dx;
  q.e.y = dy;
  q.e.z = 0.0;
  q.e.button_mask = button_mask;
  hid_enqueue(d, &q, sizeof q);
}

// Tuxintosh: absolute positions for normal input, relative counts when the host has
// captured the mouse. Both paths share button history and real HID button children.
void mouse_from_host(HidService& d, float x, float y, uint32_t button_mask, uint64_t time_ns,
                     bool relative, bool host_scaled = false) {
  struct {
    HidEventHeader h;
    HidPointerEventData e;
  } __attribute__((packed)) q{};
  q.h.timestamp = mach_time_of(d.input_time, time_ns);
  q.h.sender = g_nodes[d.node].id;
  // The x86 Tahoe SDK defines kIOHIDPointerEventOptionsNoAcceleration as bit 8.
  q.h.options = relative ? (host_scaled ? 1u << 8 : 0) : kHidOptAbsolute;
  q.h.event_count = 1;
  q.e.size = sizeof q.e;
  q.e.type = 17;  // kIOHIDEventTypePointer
  q.e.options = q.h.options;
  q.e.x = relative ? x : (x < 0 ? 0 : x > 1 ? 1 : x);
  q.e.y = relative ? y : (y < 0 ? 0 : y > 1 ? 1 : y);
  q.e.button_mask = button_mask;
  // A mouse driver of macOS gives the pointer event one button event as a child for each
  // button that went down or up. The HID layer counts the clicks from these children (1
  // for a click, 2 for a double click). With the mask alone, each mouse event has the
  // count 0: the Finder then selects no icon in a window and opens nothing on a double
  // click. The child's layout is IOHIDButtonEventData, as IOHIDEventCreateButtonEvent of
  // the firmware's IOKit fills it.
  struct Button {
    HidEventHeader h;
    uint32_t size, type, options;
    uint8_t depth, reserved[3];
    uint32_t mask, pressure;  // the pressure is a 16.16 number
    uint8_t number, click_count;
    uint16_t pad;
    uint32_t down;
  } __attribute__((packed));
  static_assert(sizeof(Button) - sizeof(HidEventHeader) == 32);
  struct {
    decltype(q) pointer;
    Button buttons[3];
  } __attribute__((packed)) all{};
  static uint32_t held = 0;
  uint32_t n = 0;
  for (uint32_t i = 0; i < 3; ++i) {
    const uint32_t bit = 1u << i;
    if (!((button_mask ^ held) & bit)) continue;
    Button& b = all.buttons[n++];
    b.h = q.h;
    b.h.event_count = 1;
    b.size = 32;
    b.type = 2;  // kIOHIDEventTypeButton
    b.options = kHidOptAbsolute;
    b.depth = 1;
    b.mask = bit;
    b.down = (button_mask & bit) != 0;
    b.pressure = b.down ? 0x10000 : 0;
    b.number = static_cast<uint8_t>(i + 1);
  }
  held = button_mask;
  q.h.event_count = 1 + n;
  all.pointer = q;
  hid_enqueue(d, &all, static_cast<uint32_t>(sizeof q + n * sizeof(Button)));
}

void input_from_host(const hostlink::Input& in) {
  std::lock_guard<std::mutex> hold(g_hid_lock);
  // A panel can disappear before sending its button-up. Another panel may have
  // taken over, so release only the current owner's buttons, without warping.
  static int mouse_owner = -1;
  if (in.kind == hostlink::Input::kDisconnected && in.source == mouse_owner && mouse_owner >= 0) {
    if (HidService* p = hid_service_for(kUsagePageGenericDesktop, kUsagePointer))
      mouse_from_host(*p, 0, 0, 0, 0, true);
    mouse_owner = -1;
  }
  if (in.kind == hostlink::Input::kPointer) {
    if (HidService* p = hid_service_for(kUsagePageGenericDesktop, kUsagePointer)) {
      mouse_from_host(*p, in.x, in.y, in.a, in.time_ns, in.b != 0, in.b == 2);
      mouse_owner = in.a ? in.source : -1;
    }
    return;
  }
  if (in.kind == hostlink::Input::kTouch || in.kind == hostlink::Input::kDisconnected) {
    if (HidService* d = hid_service_for(kUsagePageDigitizer, kUsageTouchScreen)) {
      if (in.kind == hostlink::Input::kDisconnected) {
        for (uint32_t i = 0; i < 5; ++i) {
          auto& f = g_fingers[i];
          if (f.down && f.source == in.source) touch_from_host(*d, i, 3, f.x, f.y, 0);
        }
        return;
      }
      if (in.a >= 5) return;
      auto& f = g_fingers[in.a];
      if (in.b == 0) {
        // A new panel may already be taking input while the old connection is closing.
        if (f.down) touch_from_host(*d, in.a, 3, f.x, f.y, in.time_ns);
        f.source = in.source;
      } else if (f.source != in.source) return;
      touch_from_host(*d, in.a, in.b, in.x, in.y, in.time_ns);
    } else if (HidService* p = hid_service_for(kUsagePageGenericDesktop, kUsagePointer)) {
      // Desktop pointer mode (no touchscreen digitizer): relative trackpad with tap-to-click,
      // tap-and-drag, two-finger right-click, and two-finger scroll.
      if (in.kind == hostlink::Input::kDisconnected) {
        if ((g_trackpad.down[0] || g_trackpad.down[1]) && g_trackpad.source == in.source) {
          if (g_trackpad.dragging) pointer_from_host(*p, 0.0, 0.0, 0, in.time_ns);
          g_trackpad.down[0] = g_trackpad.down[1] = g_trackpad.dragging = false;
        }
        return;
      }
      if (in.a > 1) return;
      const uint32_t fi = in.a;
      const float cx = in.x < 0 ? 0 : in.x > 1 ? 1 : in.x;
      const float cy = in.y < 0 ? 0 : in.y > 1 ? 1 : in.y;
      auto rotate_delta = [](double raw_dx, double raw_dy, double* out_dx, double* out_dy) {
        if (g_touch_rotate == 90) { *out_dx = -raw_dy; *out_dy = raw_dx; }
        else if (g_touch_rotate == 180) { *out_dx = -raw_dx; *out_dy = -raw_dy; }
        else if (g_touch_rotate == 270) { *out_dx = raw_dy; *out_dy = -raw_dx; }
        else { *out_dx = raw_dx; *out_dy = raw_dy; }
      };
      if (in.b == 0) {  // finger down
        if (!g_trackpad.down[0] && !g_trackpad.down[1]) {
          uint64_t now_ns = in.time_ns ? in.time_ns : mach_time_of(p->input_time, 0);
          bool drag = (fi == 0 && g_trackpad.last_tap_ns && now_ns > g_trackpad.last_tap_ns &&
                       now_ns - g_trackpad.last_tap_ns < 300'000'000ULL);
          g_trackpad.source = in.source;
          g_trackpad.moved = false;
          g_trackpad.two_finger = false;
          g_trackpad.dragging = drag;
          g_trackpad.start_x = cx;
          g_trackpad.start_y = cy;
          if (drag) pointer_from_host(*p, 0.0, 0.0, 1, in.time_ns);
        } else if (g_trackpad.source != in.source) {
          return;
        } else {
          if (g_trackpad.dragging) {
            pointer_from_host(*p, 0.0, 0.0, 0, in.time_ns);
            g_trackpad.dragging = false;
          }
          g_trackpad.two_finger = true;
        }
        g_trackpad.down[fi] = true;
        g_trackpad.last_x[fi] = cx;
        g_trackpad.last_y[fi] = cy;
      } else if (!g_trackpad.down[fi] || g_trackpad.source != in.source) {
        return;
      } else if (in.b == 1) {  // finger move
        const double raw_dx = static_cast<double>(cx - g_trackpad.last_x[fi]) * kPanelWidth;
        const double raw_dy = static_cast<double>(cy - g_trackpad.last_y[fi]) * kPanelHeight;
        g_trackpad.last_x[fi] = cx;
        g_trackpad.last_y[fi] = cy;
        double dx = 0.0, dy = 0.0;
        rotate_delta(raw_dx, raw_dy, &dx, &dy);
        if (fi == 0) {
          const double tx = static_cast<double>(cx - g_trackpad.start_x) * kPanelWidth;
          const double ty = static_cast<double>(cy - g_trackpad.start_y) * kPanelHeight;
          if (tx * tx + ty * ty > 64.0) g_trackpad.moved = true;
        }
        if (g_trackpad.two_finger) {
          if (fi == 0 && std::abs(dy) > 0.5) {
            g_trackpad.moved = true;
            wheel_from_host(*p, static_cast<float>(dy * 0.12));
          }
        } else if (fi == 0 && (dx != 0.0 || dy != 0.0)) {
          pointer_from_host(*p, dx * 0.85, dy * 0.85, g_trackpad.dragging ? 1 : 0, in.time_ns);
        }
      } else {  // finger up / cancel
        g_trackpad.down[fi] = false;
        if (!g_trackpad.down[0] && !g_trackpad.down[1]) {
          const bool tap = (in.b == 2 && !g_trackpad.moved);
          if (g_trackpad.dragging) {
            pointer_from_host(*p, 0.0, 0.0, 0, in.time_ns);
            g_trackpad.dragging = false;
            g_trackpad.last_tap_ns = 0;
          } else if (tap) {
            const uint32_t btn = g_trackpad.two_finger ? 2 : 1;
            pointer_from_host(*p, 0.0, 0.0, btn, in.time_ns);
            pointer_from_host(*p, 0.0, 0.0, 0, in.time_ns);
            g_trackpad.last_tap_ns = g_trackpad.two_finger ? 0 : (in.time_ns ? in.time_ns : mach_time_of(p->input_time, 0));
          } else {
            g_trackpad.last_tap_ns = 0;
          }
          g_trackpad.two_finger = false;
        }
      }
    }
  } else if (in.kind == hostlink::Input::kKey && in.a == (kUsagePageTelephony << 16 | kUsageRinger)) {
    g_ringer_on = in.b != 0;
    if (HidService* d = hid_service_for(kUsagePageTelephony, kUsageTelephonyPhone)) enqueue_key(*d, kUsagePageTelephony, kUsageRinger, g_ringer_on);
  } else if (in.kind == hostlink::Input::kKey) {
    const uint32_t page = in.a >> 16, usage = in.a & 0xffff;
    HidService* d = (page == kUsagePageKeyboard)
                        ? hid_service_for(kUsagePageGenericDesktop, kUsageKeyboard)
                        : nullptr;
    if (!d) d = hid_service_for(kUsagePageConsumer, kUsageConsumerControl);
    if (d) enqueue_key(*d, page, usage, in.b != 0);
  } else if (in.kind == hostlink::Input::kWheel) {
#ifdef __x86_64__
    // Tuxintosh: the wheel of a mouse. On a Mac its scroll events come from the pointer
    // service. From the consumer control service (iDroid: a watch's crown) they have no
    // effect on a window.
    HidService* d = hid_service_for(kUsagePageGenericDesktop, kUsagePointer);
    if (!d) d = hid_service_for(kUsagePageConsumer, kUsageConsumerControl);
#else
    HidService* d = hid_service_for(kUsagePageConsumer, kUsageConsumerControl);
    if (!d) d = hid_service_for(kUsagePageGenericDesktop, kUsagePointer);
#endif
    if (d) wheel_from_host(*d, in.y, in.x, in.time_ns);
  } else if (in.kind == hostlink::Input::kSensor) {
    for (const auto& m : kMotionSensors) {
      if (m.sensor != static_cast<int>(in.a)) continue;
      HidService* d = hid_service_for(m.page, m.usage);
      if (!d) return;
      if (m.sensor == hostlink::kOrientation) {
        orientation_from_host(*d, static_cast<uint32_t>(in.x), in.time_ns);
        return;
      }
      const double k = m.sensor == hostlink::kGyro ? 180 / M_PI : 1;
      motion_from_host(*d, m.event_type, in.x * k, in.y * k, in.z * k, in.time_ns);
    }
  } else if (in.kind == hostlink::Input::kDeviceMotion) {
    static const int node = hid_node_of(kUsagePageAppleVendorMotion, kUsageDeviceMotion);
    if (node >= 0) device_motion_from_host(node, in.motion, in.time_ns);
  }
}

// User devices and the event system live in different guest processes. Deliver reports
// in order to the process that owns the consumer service's IODataQueue and Mach port.
struct ButtonReport { uint64_t timestamp; bool down; };
struct ButtonReports {
  shm::Lock lock;
  std::atomic<uint32_t> changed;
  uint32_t head, count;
  ButtonReport pending[32];
};
ButtonReports* g_buttons;
pid_t g_button_reader;

int32_t submit_button(ButtonReport report) {
  shm::Hold hold(g_buttons->lock);
  const size_t capacity = std::size(g_buttons->pending);
  if (g_buttons->count == capacity) return kIOReturnNoSpace;
  g_buttons->pending[(g_buttons->head + g_buttons->count) % capacity] = report;
  ++g_buttons->count;
  shm::wake_all(&g_buttons->changed);
  return 0;
}

void* deliver_buttons(void*) {
  for (;;) {
    ButtonReport report;
    const uint32_t seen = g_buttons->changed.load();
    bool have;
    {
      shm::Hold hold(g_buttons->lock);
      have = g_buttons->count != 0;
      if (have) {
        report = g_buttons->pending[g_buttons->head];
        g_buttons->head = (g_buttons->head + 1) % std::size(g_buttons->pending);
        --g_buttons->count;
      }
    }
    if (!have) {
      shm::wait(&g_buttons->changed, seen, -1);
      continue;
    }
    std::lock_guard<std::mutex> hold(g_hid_lock);
    if (auto* d = hid_service_for(kUsagePageConsumer, kUsageConsumerControl))
      enqueue_key(*d, kUsagePageConsumer, 0x40, report.down, report.timestamp);
  }
}

int32_t button_method(Connection& cn, uint32_t selector, const std::vector<uint64_t>& scalars,
                      const std::string& input) {
  switch (selector) {
    case 0: {  // Create: consumer control, one Menu bit followed by seven padding bits.
      constexpr uint8_t descriptor[] = {
        0x05, 0x0c, 0x09, 0x01, 0xa1, 0x01, 0x09, 0x40, 0x15, 0x00, 0x25, 0x01, 0x75,
        0x01, 0x95, 0x01, 0x81, 0x02, 0x75, 0x07, 0x95, 0x01, 0x81, 0x01, 0xc0,
      };
      Value props;
      if (!parse_matching(input, &props)) return kIOReturnBadArgument;
      const Value* d = props.get("ReportDescriptor");
      if (!d || d->t != Value::kData || d->s.size() != sizeof descriptor ||
          memcmp(d->s.data(), descriptor, sizeof descriptor)) return kIOReturnUnsupported;
      cn.home_button = true;
      return 0;
    }
    case 1: cn.home_button = false; return 0;  // Terminate
    case 2:  // HandleReport
      if (!cn.home_button) return kIOReturnNoDevice;
      if (input.size() != 1 || scalars.size() != 1) return kIOReturnBadArgument;
      return submit_button({scalars[0], (input[0] & 1) != 0});
    case 4: return cn.home_button ? 0 : kIOReturnNoDevice;  // RegisterService
    default: return kIOReturnUnsupported;
  }
}

uint64_t num_of(const Value& d, const char* key) {
  const Value* v = d.get(key);
  return v && v->t == Value::kNumber ? v->integer() : 0;
}

// Tuxintosh: the frame buffer of an Intel Mac's graphics card (IOFramebuffer, which Apple
// publishes in IOGraphics: the selectors, the memory types and the layouts below are those of
// IOFramebufferUserClient.cpp, IOGraphicsTypes.h and IOFramebufferShared.h). The card has no
// driver for its processor, so the window server draws the screen with the CPU into the
// card's memory, which it maps. That memory is the picture the panel link reads: nothing says
// when it changed, so a thread tells the link to look, as often as the link sends.
struct Framebuffer {
  uint64_t vram = 0, vram_bytes = 0;
  uint64_t cursor = 0, cursor_bytes = 0;
  uint32_t width = 0, height = 0;
  std::atomic<bool> watched{false};
};
Framebuffer g_framebuffers[2];
constexpr uint32_t kFbCursorMemory = 100, kFbVramMemory = 110;
constexpr int32_t kFbMode = 1;  // the one display mode's ID

bool fb_lock(hostlink::Picture* out, unsigned head) {
  const auto& fb = g_framebuffers[head];
  if (!fb.vram) return false;
  *out = {reinterpret_cast<const uint8_t*>(fb.vram), fb.width, fb.height, uint64_t{fb.width} * 4, false};
  return true;
}
void fb_unlock() {}

// Tuxintosh: the vertical blank fields shared with WindowServer, at the
// StdFBShmem_t offsets published in IOGraphics/IOFramebufferShared.h.
// Keep these on the same mach_absolute_time grid as the Intel display pipe.
// Publish the timestamp last, after period and count are coherent.
std::atomic<uint64_t> g_vbl_page[2]{};
void intel_vbl(uint64_t page) {
  if (!page) return;
  auto* data = reinterpret_cast<uint64_t*>(page);
  constexpr uint64_t second = 1000000000;
  const uint64_t now = commpage::absolute_time();
  const uint64_t hz = hostlink::panelRefreshHz();
  const uint64_t tick = (now % second) * hz / second;
  const uint64_t at = now - now % second + (tick * second + hz - 1) / hz;
  const uint64_t interval = (second + hz / 2) / hz;
  __atomic_store_n(&data[9], interval, __ATOMIC_RELAXED);
  __atomic_store_n(&data[10], now / second * hz + tick, __ATOMIC_RELAXED);
  __atomic_store_n(&data[12], interval, __ATOMIC_RELAXED);
  __atomic_store_n(&data[13], interval, __ATOMIC_RELAXED);
  __atomic_store_n(&data[8], at, __ATOMIC_RELEASE);
}

void* fb_watch(void* opaque) {
  const unsigned head = static_cast<Framebuffer*>(opaque) == &g_framebuffers[1] ? 1u : 0u;
  // Align wakeups directly to intel_vbl()'s commpage::absolute_time() grid
  // (+50 us guard) so WindowServer's StdFBShmem_t vblCount advances strictly
  // monotonically (+1) at exact panelRefreshHz() spacing with zero phase beat.
  constexpr uint64_t second = 1000000000ull;
  uint64_t next_abs_tick = 0;
  int last_hz = 0;
  for (;;) {
    const int hz = hostlink::panelRefreshHz();
    const uint64_t now_abs = commpage::absolute_time();
    const uint64_t cur_abs_tick = (now_abs / second) * static_cast<uint64_t>(hz) +
                                  ((now_abs % second) * static_cast<uint64_t>(hz)) / second;
    if (hz != last_hz || next_abs_tick <= cur_abs_tick || next_abs_tick > cur_abs_tick + 2) {
      last_hz = hz;
      next_abs_tick = cur_abs_tick + 1;
    }
    const uint64_t sec = next_abs_tick / static_cast<uint64_t>(hz);
    const uint64_t sub = next_abs_tick % static_cast<uint64_t>(hz);
    const uint64_t due_abs = sec * second + (sub * second + static_cast<uint64_t>(hz) - 1) / static_cast<uint64_t>(hz) + 50000ull;
    if (due_abs > now_abs) {
      timespec mono{};
      clock_gettime(CLOCK_MONOTONIC, &mono);
      const uint64_t target_mono = static_cast<uint64_t>(mono.tv_sec) * second +
                                   static_cast<uint64_t>(mono.tv_nsec) + (due_abs - now_abs);
      timespec due_ts{static_cast<time_t>(target_mono / second), static_cast<long>(target_mono % second)};
      while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &due_ts, nullptr) == EINTR) {}
    }
    ++next_abs_tick;
    intel_vbl(g_vbl_page[head].load(std::memory_order_relaxed));
    if (!g_intel_scanout[head].load(std::memory_order_relaxed)) hostlink::changed(false, head);
  }
  return nullptr;
}

// The card's memory, made at the first call that needs it. False: there is no memory for it.
bool fb_ready(const Node& n) {
  auto& fb = g_framebuffers[intel_display::index_of(n)];
  if (fb.vram) return true;
  fb.width = static_cast<uint32_t>(num_of(n.props, "IOFBWidth"));
  fb.height = static_cast<uint32_t>(num_of(n.props, "IOFBHeight"));
  if (!fb.width || !fb.height || fb.width > 8192 || fb.height > 8192) return false;
  fb.vram_bytes = (uint64_t{fb.width} * fb.height * 4 + 0xfff) & ~uint64_t{0xfff};
  if (vm::map_anon(&fb.vram, fb.vram_bytes, 0, 1 /*ANYWHERE*/, PROT_READ | PROT_WRITE) != 0) {
    fb.vram = 0;
    return false;
  }
  return true;
}

// Tuxintosh: only the server (type 0) maps a display for scanout. A shared
// client (type 1) can query modes or map memory first, even in this process.
// A rejected map or a property query must not claim the panel or a VBL thread.
int32_t fb_map(const Node& n, uint32_t client_type, uint32_t mtype) {
  const unsigned head = intel_display::index_of(n);
  auto& fb = g_framebuffers[head];
  auto& front = g_fronts[head];
  if (mtype != kFbCursorMemory && mtype != kFbVramMemory && mtype != 0) return kIOReturnUnsupported;
  if ((mtype == kFbCursorMemory && !fb.cursor) || !fb_ready(n)) return kIOReturnNoMemory;
  if (client_type != 0 || fb.watched.exchange(true)) return 0;

  // Tuxintosh: a pipe may already have installed the first IOSurface. Keep the
  // same unlock callback across transitions so an outstanding read is released.
  if (intel_display::active()) {
    std::lock_guard<std::mutex> hold(front.lock);
    if (!front.id) hostlink::set_scanout(fb_lock, front_unlock, head);
  } else {
    hostlink::set_scanout(fb_lock, fb_unlock, head);
  }
  hostlink::start();
  pthread_t watcher;
  if (create_host_thread(&watcher, nullptr, fb_watch, &fb) == 0) {
    pthread_detach(watcher);
  } else {
    fb.watched.store(false);  // retry on the next server mapping
  }
  return 0;
}

// One call of the frame buffer's user client. `obytes` has the size the caller asked for.
int32_t fb_method(const Node& n, uint32_t selector, const std::vector<uint64_t>& in, std::vector<uint64_t>& oscal,
                  std::vector<uint8_t>& obytes) {
  const unsigned head = intel_display::index_of(n);
  auto& fb = g_framebuffers[head];
  if (!fb_ready(n)) return kIOReturnNoMemory;
  auto put = [&](size_t at, uint64_t v, size_t size) {
    if (at + size <= obytes.size()) memcpy(obytes.data() + at, &v, size);
  };
  switch (selector) {
    case 0: {  // create the shared cursor (version, the largest cursor's width, height)
      if (in.size() < 3 || in[1] > 256 || in[2] > 256) return kIOReturnBadArgument;
      // StdFBShmem_t, then the cursors' pictures: 32 bits a pixel, up to 32 frames, and a mask.
      constexpr uint64_t kHeader = 236, kScreenBounds = 48, kVersion = 56, kStructSize = 60;
      const uint64_t bytes = (kHeader + in[1] * in[2] * 4 * 33 + 0xfff) & ~uint64_t{0xfff};
      if (fb.cursor && fb.cursor_bytes < bytes) return kIOReturnNoMemory;
      if (!fb.cursor) {
        if (vm::map_anon(&fb.cursor, bytes, 0, 1 /*ANYWHERE*/, PROT_READ | PROT_WRITE) != 0) {
          fb.cursor = 0;
          return kIOReturnNoMemory;
        }
        fb.cursor_bytes = bytes;
      }
      auto* m = reinterpret_cast<uint8_t*>(fb.cursor);
      const int16_t left = head ? static_cast<int16_t>(intel_display::display.width) : 0;
      const int16_t bounds[4] = {left, static_cast<int16_t>(left + fb.width),
                                 0, static_cast<int16_t>(fb.height)};
      memcpy(m + kScreenBounds, bounds, sizeof bounds);  // IOGBounds: minx, maxx, miny, maxy
      const uint32_t version = static_cast<uint32_t>(in[0]), size = static_cast<uint32_t>(bytes);
      memcpy(m + kVersion, &version, 4);
      memcpy(m + kStructSize, &size, 4);
      if (gpu::compositor()) {
        intel_vbl(fb.cursor);
        g_vbl_page[head].store(fb.cursor);
        ILOG(kFrames, "intel display: VBL timing at %d Hz, cursor version %#x", hostlink::panelRefreshHz(), version);
      }
      return 0;
    }
    case 1: {  // the pixels of (mode, depth, aperture) -> IOPixelInformation
      if (obytes.size() < 172) return kIOReturnBadArgument;
      put(0, fb.width * 4, 4);  // bytes a row
      put(8, 32, 4);              // bits a pixel
      put(12, 2, 4);              // kIORGBDirectPixels
      put(16, 3, 4);              // components
      put(20, 8, 4);              // bits a component
      put(24, 0x00ff0000, 4);
      put(28, 0x0000ff00, 4);
      put(32, 0x000000ff, 4);
      memcpy(obytes.data() + 88, "--------RRRRRRRRGGGGGGGGBBBBBBBB", 32);  // IO32BitDirectPixels
      put(156, fb.width, 4);
      put(160, fb.height, 4);
      return 0;
    }
    case 2:  // the current mode and depth
      if (oscal.size() < 2) return kIOReturnBadArgument;
      oscal[0] = kFbMode;
      oscal[1] = 0;
      return 0;
    case 5:  // a mode -> IODisplayModeInformation, and what follows it in the caller's size
      if (in.empty() || static_cast<int32_t>(in[0]) != kFbMode) return kIOReturnBadArgument;
      put(0, fb.width, 4);
      put(4, fb.height, 4);
      put(8, static_cast<uint32_t>(hostlink::panelRefreshHz()) << 16, 4);  // Hz, 16.16
      put(16, 0x7, 4);      // valid, safe, default
#ifdef __x86_64__
      // Tuxintosh: IOGraphicsTypes.h, IODisplayModeInformation.imageWidth
      // and imageHeight are UInt16 millimeters, independent of resolution.
      if (gpu::glass() && n.cls == "IONDRVFramebuffer" && obytes.size() >= 24 &&
          tuxintosh::pc::width_mm && tuxintosh::pc::height_mm) {
        put(20, tuxintosh::pc::width_mm, 2);
        put(22, tuxintosh::pc::height_mm, 2);
      }
#endif
      return 0;
    case 6:  // how many modes
      if (oscal.empty()) return kIOReturnBadArgument;
      oscal[0] = 1;
      return 0;
    case 7:  // the modes' IDs
      if (obytes.size() < 4) return kIOReturnBadArgument;
      obytes.resize(4);
      put(0, static_cast<uint32_t>(kFbMode), 4);
      return 0;
    case 8:  // where an aperture's pixels start in the card's memory
      if (oscal.empty()) return kIOReturnBadArgument;
      oscal[0] = 0;
      return 0;
    case 18:  // Tuxintosh: IOFramebuffer::extGetAttribute, the last state set by WindowServer.
      if (!intel_display::active() || in.empty() || in[0] != intel_display::kWindowServerActive)
        return kIOReturnUnsupported;
      if (oscal.empty()) return kIOReturnBadArgument;
      oscal[0] = intel_display::shared->wsaa[head].load();
      return 0;
    case 19: {  // Tuxintosh: IOFramebuffer::extSetAttribute, including CPU/GPU transitions.
      if (!intel_display::active() || in.empty() || in[0] != intel_display::kWindowServerActive)
        return 0;
      if (in.size() < 2) return kIOReturnBadArgument;
      const uint32_t value = static_cast<uint32_t>(in[1]);
      const uint32_t before = intel_display::shared->wsaa[head].exchange(value);
      ILOG(kFrames, "intel display: wsrv %#x -> %#x (state %u, transactional %u)", before, value,
           value & intel_display::kStateMask, (value & intel_display::kTransactional) != 0 ? 1u : 0u);
      // The first transaction switches to its IOSurface in present(). When
      // WindowServer returns to the old aperture, stop showing that surface.
      if (!(value & intel_display::kStateMask) && (before & intel_display::kStateMask)) {
        g_intel_scanout[head].store(false);
        hostlink::set_scanout(fb_lock, front_unlock, head);
        hostlink::changed(false, head);
      }
      return 0;
    }
    case 17:  // validate a detailed timing: the card has one timing
      return kIOReturnUnsupported;
    default:  // the rest sets something of a real card's (a mode, the gamma, the cursor)
      // (21, with four numbers, is not in the published table: this release's own.)
      return selector <= 21 ? 0 : kIOReturnBadArgument;
  }
}

// User clients: services that accept io_connect_method without doing anything need a
// class name here; the rest answer kIOReturnUnsupported.
// Accepting clients answer success with zeroed outputs of the sizes asked for.
bool accepting(const std::string& cls) {
  return cls == "AppleMobileFileIntegrity" || cls == "IOKitDiagnostics" || cls == "AppleSEPManager" ||
         cls == "AppleKeyStore" || cls == "IOPMrootDomain" || cls == "IOMobileFramebufferShim" ||
         cls == "IOHIDSystem";
}

// The layout properties of an IOSurface creation dictionary.

bool surface_props(const std::string& ser, iosurface::Props* p) {
  Value d;
  if (!parse_matching(ser, &d) || d.t != Value::kDict) return false;
  *p = {};
  p->width = num_of(d, "IOSurfaceWidth");
  p->height = num_of(d, "IOSurfaceHeight");
  p->bytes_per_row = num_of(d, "IOSurfaceBytesPerRow");
  p->alloc_size = num_of(d, "IOSurfaceAllocSize");
  p->pixel_format = static_cast<uint32_t>(num_of(d, "IOSurfacePixelFormat"));
  p->cache_mode = static_cast<uint32_t>(num_of(d, "IOSurfaceCacheMode"));
  p->bytes_per_element = static_cast<uint16_t>(num_of(d, "IOSurfaceBytesPerElement"));
  p->element_width = static_cast<uint8_t>(num_of(d, "IOSurfaceElementWidth"));
  p->element_height = static_cast<uint8_t>(num_of(d, "IOSurfaceElementHeight"));
  if (const Value* planes = d.get("IOSurfacePlaneInfo"); planes && planes->t == Value::kArray) {
    for (const Value& pl : planes->arr) {
      if (p->plane_count >= 4 || pl.t != Value::kDict) break;
      iosurface::Plane& o = p->planes[p->plane_count++];
      o.width = num_of(pl, "IOSurfacePlaneWidth");
      o.height = num_of(pl, "IOSurfacePlaneHeight");
      o.offset = num_of(pl, "IOSurfacePlaneOffset");
      o.bytes_per_row = num_of(pl, "IOSurfacePlaneBytesPerRow");
      o.size = num_of(pl, "IOSurfacePlaneSize");
      o.bytes_per_element = static_cast<uint16_t>(num_of(pl, "IOSurfacePlaneBytesPerElement"));
      o.element_width = static_cast<uint8_t>(num_of(pl, "IOSurfacePlaneElementWidth"));
      o.element_height = static_cast<uint8_t>(num_of(pl, "IOSurfacePlaneElementHeight"));
    }
  }
  return true;
}

}  // namespace

void init_input() {
  g_buttons = shm::make<ButtonReports>();
}

bool disk_node(const char* name, bool* raw, uint32_t* rdev) {
  *raw = name[0] == 'r';
  if (*raw) ++name;
  if (strncmp(name, "disk", 4) != 0) return false;
  load();
  for (const Node& n : g_nodes) {
    // The media object: the node with the device number (drivers above it repeat the name).
    const Value* bsd = n.props.get("BSD Name");
    const Value* major = n.props.get("BSD Major");
    const Value* minor = n.props.get("BSD Minor");
    if (!bsd || bsd->s != name || !major || !minor) continue;
    *rdev = static_cast<uint32_t>(major->num << 24 | minor->num);
    return true;
  }
  return false;
}

uint64_t user_client_trap(const uint64_t* a) {
  load();
  uint64_t data = 0;
  const Connection* conn = ipc::kobject_of(static_cast<uint32_t>(a[0]), &data) == Kobj::kIoConnect ? g_conns.at(data) : nullptr;
  if (!conn) return static_cast<uint32_t>(kIOReturnBadArgument);
  const std::string& cls = g_nodes[conn->node].cls;
  if (cls == "IOSurfaceRoot") return iosurface::trap(static_cast<uint32_t>(a[1]), a + 2);
  ILOG(kMissing, "IOConnectTrap %s index %llu", cls.c_str(), (unsigned long long)a[1]);
  return static_cast<uint32_t>(kIOReturnUnsupported);
}

bool serve(Kobj kind, const Request& rq, ReplySpec& out) {
  load();
  Reader rd(rq);
  int node = kind == Kobj::kIoObject ? static_cast<int>(rq.kobj_data) : -1;
  if (node >= static_cast<int>(g_nodes.size())) node = -1;
  Connection* const conn = kind == Kobj::kIoConnect ? g_conns.at(rq.kobj_data) : nullptr;
  Iterator* const iter = kind == Kobj::kIoIterator ? g_iters.at(rq.kobj_data) : nullptr;
  auto need_node = [&]() {
    if (node < 0) { out.ret = kIOReturnBadArgument; return false; }
    return true;
  };
  switch (rq.id) {
    case 2877: {  // io_server_version
      out.u64(0x0000000013480000ull);
      return true;
    }
    case 2800: {  // io_object_get_class
      if (kind == Kobj::kIoIterator) { out.cstr("IOUserIterator", 15); return true; }
      if (kind == Kobj::kIoConnect) { out.cstr("IOUserClient", 13); return true; }
      if (!need_node()) return true;
      // Tuxintosh: CoreDisplay reads the Reims framebuffer class via this call.
      const Value* override_name = intel_display::is_framebuffer(node) && intel_display::active()
          ? g_nodes[node].props.get("IOClassNameOverride") : nullptr;
      const std::string& c = override_name ? override_name->s : g_nodes[node].cls;
      out.cstr(c.c_str(), c.size() + 1);
      return true;
    }
    case 2801: {  // io_object_conforms_to
      std::string cls = rd.cstr();
      out.u32(node >= 0 && conforms(g_nodes[node], cls) ? 1 : 0);
      return true;
    }
    case 2860: {  // io_object_get_superclass(main, obj_name)
      std::string cls = rd.cstr();
      std::string sup;
      for (const auto& nd : g_nodes)
        for (size_t k = 0; k + 1 < nd.chain.size(); ++k)
          if (nd.chain[k] == cls) { sup = nd.chain[k + 1]; break; }
      if (sup.empty()) { out.ret = kIOReturnNotFound; return true; }
      out.cstr(sup.c_str(), sup.size() + 1);
      return true;
    }
    case 2802: {  // io_iterator_next
      int item = -1;
      if (iter) {
        const size_t i = iter->pos.fetch_add(1, std::memory_order_relaxed);
        if (i < iter->items.size()) item = iter->items[i];
      }
      out.ports.push_back(object_port(item));
      return true;
    }
    case 2803:  // io_iterator_reset
      if (iter) iter->pos.store(0, std::memory_order_relaxed);
      return true;
    case 2834:  // io_iterator_is_valid
      out.u32(1);
      return true;
    case 2844: case 2882: {  // io_service_match_property_table(_bin): does this entry match?
      if (!need_node()) return true;
      std::string ms = rq.id == 2844 ? rd.cstr() : rd.inband();
      Value m;
      if (!parse_matching(ms, &m)) { out.ret = kIOReturnBadArgument; return true; }
      out.u32(matches(node, m) ? 1 : 0);
      return true;
    }
    case 2873: case 2804: case 2880: case 2881: {
      // get_matching_service(s): XML c_string (2873/2804) or binary inband (2880/2881)
      std::string ms = (rq.id == 2873 || rq.id == 2804) ? rd.cstr() : rd.inband();
      Value m;
      if (!parse_matching(ms, &m)) { out.ret = kIOReturnBadArgument; return true; }
      std::vector<int> found = match_all(m);
      ILOG(kMissing, "IOKit match %s -> %zu", describe(m).c_str(), found.size());
      if (rq.id == 2873 || rq.id == 2880) out.ports.push_back(object_port(found.empty() ? -1 : found[0]));
      else out.ports.push_back(iterator_port(found));
      return true;
    }
    case 2883: case 2884: case 2849: case 2868: {  // io_service_add_notification(_bin, _64): current matches
      std::string type = rd.cstr();
      std::string ms = (rq.id == 2849 || rq.id == 2868) ? rd.cstr() : rd.inband();
      Value m;
      std::vector<int> found;
      if (parse_matching(ms, &m) && (type == "IOServiceFirstPublish" || type == "IOServicePublish" ||
                                     type == "IOServiceFirstMatch" || type == "IOServiceMatched"))
        found = match_all(m);
      ILOG(kMissing, "IOKit notification %s %s -> %zu", type.c_str(), describe(m).c_str(), found.size());
      out.ports.push_back(iterator_port(found));
      return true;
    }
    case 2850: case 2869: {  // io_service_add_interest_notification(_64)(type, wake_port, reference)
      // The notification object. Of the services here only the battery changes: its
      // clients hear of every new reading. A null object reads as a failure
      // (IORegisterForSystemPower's callers give up).
      std::string type;
      uint64_t refs[8] = {};
      if (rq.nports != 1 || !rd.interest(type, refs, rq.id == 2869)) {
        out.ret = kIOReturnBadArgument;
        return true;
      }
      if (node >= 0 && node == g_battery && type == "IOGeneralInterest") {
        battery::Report rep{};
        int64_t fc = 0;
        if (battery::current(&rep, &fc)) {
          uint64_t notifier = battery::add_interest(rq.ports[0], refs, static_cast<uint64_t>(node));
          if (!notifier) {
            out.ret = kIOReturnBadArgument;
            return true;
          }
          out.ports.push_back(0);  // IPC transfers the kernel-owned right into this descriptor.
          out.reply_notifier = notifier;
          return true;
        }
      }
      out.ports.push_back(iterator_port({}));
      return true;
    }
    case 2809: {  // io_registry_entry_from_path
      std::string p = rd.cstr();
      int i = from_path(p);
      ILOG(kMissing, "IOKit path %s -> %d", p.c_str(), i);
      out.ports.push_back(object_port(i));
      return true;
    }
    case 2827:  // io_registry_get_root_entry
      out.ports.push_back(object_port(0));
      return true;
    case 2887: {  // io_device_tree_entry_exists_with_name
      std::string nm = rd.cstr();
      bool any = false;
      for (const auto& nd : g_nodes)
        if ((nd.planes & 2) && nd.name == nm) any = true;
      out.u32(any);
      return true;
    }
    case 2810: case 2843: {  // get_name(_in_plane)
      if (!need_node()) return true;
      const std::string& nm = g_nodes[node].name;
      out.cstr(nm.c_str(), nm.size() + 1);
      return true;
    }
    case 2854: {  // io_registry_entry_get_location_in_plane(plane): position among siblings
      if (!need_node()) return true;
      std::string plane = rd.cstr();
      int parent = g_nodes[node].parent;
      if (parent < 0) { out.ret = kIOReturnNotFound; return true; }
      std::vector<int> sib = children_in(parent, plane_bit(plane));
      size_t k = 0;
      while (k < sib.size() && sib[k] != node) ++k;
      char loc[16];
      snprintf(loc, sizeof loc, "%zu", k + 1);
      out.cstr(loc, strlen(loc) + 1);
      return true;
    }
    case 2826: {  // io_registry_entry_get_path(plane)
      if (!need_node()) return true;
      std::string p = path_of(node, rd.cstr());
      out.cstr(p.c_str(), p.size() + 1);
      return true;
    }
    case 2885: {  // Tuxintosh: io_registry_entry_get_path_ool(plane) -> path, path_ool, path_oolCnt
      // The path comes in the message. The out-of-line copy is for a path of 4096 bytes or more.
      if (!need_node()) return true;
      std::string p = path_of(node, rd.cstr());
      ool_reply(out, {});
      out.cstr(p.c_str(), p.size() + 1);
      out.u32(0);
      return true;
    }
    case 2829: {  // io_registry_entry_in_plane
      std::string plane = rd.cstr();
      out.u32(node >= 0 && (g_nodes[node].planes & plane_bit(plane)) ? 1 : 0);
      return true;
    }
    case 2871:  // io_registry_entry_get_registry_entry_id
      out.u64(node >= 0 ? g_nodes[node].id : 0);
      return true;
    case 2813: case 2814: case 2833: case 2806: {
      // child / parent iterator (plane), create_iterator(plane, options), registry_create_iterator
      std::string plane = rd.cstr();
      int bit = plane_bit(plane);
      std::vector<int> items;
      if (rq.id == 2813 && node >= 0) items = children_in(node, bit);
      if (rq.id == 2814 && node >= 0 && g_nodes[node].parent >= 0) items.push_back(g_nodes[node].parent);
      if (rq.id == 2833 || rq.id == 2806) {
        uint32_t options = rd.u32();
        int start = rq.id == 2806 ? (bit == 2 ? g_dt_root : 0) : node;
        // Tuxintosh: option 2 (kIORegistryIterateParents, IOKitKeys.h) walks up. iDroid walks
        // the children for it, and diskarbitrationd then finds no drive above a medium.
        if (start >= 0 && rq.id == 2833 && (options & 2)) {
          for (int up = g_nodes[start].parent; up >= 0; up = g_nodes[up].parent) {
            items.push_back(up);
            if (!(options & 1)) break;
          }
        } else if (start >= 0) {
          std::vector<int> stack = children_in(start, bit);
          while (!stack.empty()) {
            int c = stack.front();
            stack.erase(stack.begin());
            items.push_back(c);
            if (options & 1)
              for (int k : children_in(c, bit)) stack.push_back(k);
          }
        }
      }
      out.ports.push_back(iterator_port(items));
      return true;
    }
    case 2812: {  // io_registry_entry_get_property_bytes(name, dataCnt)
      if (!need_node()) return true;
      std::string nm = rd.cstr();
      uint32_t cap = rd.u32();
      Value snapshot;
      const Value* v = node_properties(node, snapshot).get(nm.c_str());
      if (!v) { out.ret = kIOReturnNoResources; return true; }
      std::string bytes;
      if (!prop_bytes(*v, &bytes)) { out.ret = kIOReturnBadArgument; return true; }
      // Too small a buffer gets nothing, as XNU copies nothing into it and says so.
      if (bytes.size() > cap) { out.ret = kIOReturnIPCError; return true; }
      out.inband(bytes.data(), static_cast<uint32_t>(bytes.size()));
      return true;
    }
    case 2805: case 2879: case 2889: case 2855: {
      // get_property (XML, by name), get_property_bin(plane, name, options),
      // get_property_bin_buf(plane, name, options, buf, bufsize), get_property_recursively
      if (!need_node()) return true;
      std::string plane, nm;
      uint32_t options = 0;
      if (rq.id == 2805) {
        nm = rd.cstr();
      } else {
        plane = rd.cstr();
        nm = rd.cstr();
        options = rd.u32();
      }
      const Value* v = nullptr;
      Value snapshot;
      tuxintosh::registry::search(g_nodes, node, g_dt_root, plane, options, [&](int c) {
        if (g_nodes[c].cls == "RgfxAccelerator" && gpu::kept_from_here()) return false;
        v = node_properties(c, snapshot).get(nm.c_str());
        return v != nullptr;
      });
      // Once a process for each: the compositor asks its display for two of them (underrun,
      // IdleState) every few frames.
      if (log_on(Log::kMissing) &&
          (log_on(Log::kTrap) || !said_before(std::hash<std::string>()(nm) * 31 + static_cast<uint64_t>(node))))
        logf("IOKit property %s of %s: %s", nm.c_str(), g_nodes[node].name.c_str(), v ? "found" : "not found");
      if (!v) { out.ret = kIOReturnNotFound; return true; }
      std::vector<uint8_t> bytes;
      if (rq.id == 2805 || rq.id == 2855) {
        std::string x;
        xml(x, *v);
        bytes.assign(x.begin(), x.end());
        bytes.push_back(0);
      } else {
        bytes = serialize(*v);
      }
      if (rq.id == 2889) {
        uint64_t buf = rd.u64(), bufsize = rd.u64();
        if (buf && bufsize >= bytes.size()) {
          memcpy(reinterpret_cast<void*>(buf), bytes.data(), bytes.size());
          ool_reply(out, {});
          out.u64(bytes.size());
          out.u32(0);
          return true;
        }
        ool_reply(out, bytes);
        out.u64(0);
        out.u32(static_cast<uint32_t>(bytes.size()));
        return true;
      }
      ool_reply(out, bytes);
      out.u32(static_cast<uint32_t>(bytes.size()));
      return true;
    }
    case 2811: case 2878: case 2888: {  // get_properties (XML), _bin, _bin_buf(buf, bufsize)
      if (!need_node()) return true;
      Value snapshot;
      Value all = node_properties(node, snapshot);
      if (all.t != Value::kDict) all.t = Value::kDict;
      std::vector<uint8_t> bytes;
      if (rq.id == 2811) {
        std::string x;
        xml(x, all);
        bytes.assign(x.begin(), x.end());
        bytes.push_back(0);
      } else {
        bytes = serialize(all);
      }
      if (rq.id == 2888) {
        uint64_t buf = rd.u64(), bufsize = rd.u64();
        if (buf && bufsize >= bytes.size()) {
          memcpy(reinterpret_cast<void*>(buf), bytes.data(), bytes.size());
          ool_reply(out, {});
          out.u64(bytes.size());
          out.u32(0);
          return true;
        }
        ool_reply(out, bytes);
        out.u64(0);
        out.u32(static_cast<uint32_t>(bytes.size()));
        return true;
      }
      ool_reply(out, bytes);
      out.u32(static_cast<uint32_t>(bytes.size()));
      return true;
    }
    case 2863: {  // io_connect_map_memory_into_task(memory_type, task, address, size, flags)
      if (!conn) {
        out.ret = kIOReturnUnsupported;
        return true;
      }
      Connection& c = *conn;
      const Node& n = g_nodes[c.node];
      uint32_t mtype = rd.u32();
      if (c.type == kHidFastPathClientType && conforms(n, "IOHIDEventService")) {
        if (mtype != 0) { out.ret = kIOReturnUnsupported; return true; }
        if (!c.fast_path) {
          uint64_t addr = 0;
          if (vm::map_anon(&addr, kFastPathBytes, 0, 1 /*ANYWHERE*/, PROT_READ | PROT_WRITE) != 0) {
            out.ret = kIOReturnNoMemory;
            return true;
          }
          c.fast_path = reinterpret_cast<uint32_t*>(addr);
        }
        out.u64(reinterpret_cast<uint64_t>(c.fast_path));
        out.u64(kFastPathBytes);
        return true;
      }
      if (conforms(n, "IOHIDSystem")) {
        // Shared EvGlobals memory page for WindowServer's IOHIDCreateSharedMemory.
        static uint64_t g_hid_sys_mem = 0;
        constexpr uint64_t kHidSysBytes = 64 * 1024;
        if (!g_hid_sys_mem) {
          if (vm::map_anon(&g_hid_sys_mem, kHidSysBytes, 0, 1 /*ANYWHERE*/, PROT_READ | PROT_WRITE) != 0) {
            out.ret = kIOReturnNoMemory;
            return true;
          }
        }
        out.u64(g_hid_sys_mem);
        out.u64(kHidSysBytes);
        return true;
      }
      if (conforms(n, "IOFramebuffer")) {
        // Tuxintosh: the cursor's shared memory, the card's memory, or an aperture of it.
        if (int32_t r = fb_map(n, c.type, mtype)) { out.ret = r; return true; }
        ILOG(kMissing, "IOConnectMapMemory %s type %u", n.cls.c_str(), mtype);
        const auto& fb = g_framebuffers[intel_display::index_of(n)];
        out.u64(mtype == kFbCursorMemory ? fb.cursor : fb.vram);
        out.u64(mtype == kFbCursorMemory ? fb.cursor_bytes : fb.vram_bytes);
        return true;
      }
      if (mtype != 0) {
        out.ret = kIOReturnUnsupported;
        return true;
      }
      if (c.home_button) {
        // An input-only user device never receives get/set-report requests.
        if (!c.report_queue) {
          if (vm::map_anon(&c.report_queue, kHidQueueBytes, 0, 1, PROT_READ | PROT_WRITE) != 0) {
            out.ret = kIOReturnNoMemory;
            return true;
          }
          *reinterpret_cast<uint32_t*>(c.report_queue) = kHidQueueSize;
        }
        out.u64(c.report_queue);
        out.u64(kHidQueueBytes);
        return true;
      }
      if (!conforms(n, "IOHIDEventService")) {
        out.ret = kIOReturnUnsupported;
        return true;
      }
      // The event queue.
      std::lock_guard<std::mutex> hold(g_hid_lock);
      HidService* h = hid_service(c.node);
      if (!h->queue) {
        uint64_t addr = 0;
        if (vm::map_anon(&addr, kHidQueueBytes, 0, 1 /*ANYWHERE*/, PROT_READ | PROT_WRITE) != 0) {
          out.ret = kIOReturnNoMemory;
          return true;
        }
        h->queue = reinterpret_cast<uint32_t*>(addr);
        h->queue[0] = kHidQueueSize;
      }
      out.u64(reinterpret_cast<uint64_t>(h->queue));
      out.u64(kHidQueueBytes);
      return true;
    }
    case 2864:  // io_connect_unmap_memory_from_task: the queue stays (one client, one mapping)
      if (conn) release_fast_path(*conn);
      return true;
    case 2818: case 2867:  // io_connect_set_notification_port(_64)(type, port, reference)
      if (conn && conforms(g_nodes[conn->node], "IOHIDEventService")) {
        std::lock_guard<std::mutex> hold(g_hid_lock);
        hid_service(conn->node)->notify_port = rq.nports ? rq.ports[0] : 0;
      }
      return true;
    case 2828: case 2821: case 2816: case 2832: case 2890: case 2851:
      // set_properties, connect_set_properties,
      // service_close, wait_quiet(_with_options), acknowledge_notification
      if (rq.id == 2816 && conn && g_nodes[conn->node].cls == "IOHIDResource") {
        if (conn->report_queue) vm::deallocate(conn->report_queue, kHidQueueBytes);
        conn->report_queue = 0;
        conn->home_button = false;
      }
      if (rq.id == 2816 && conn) {
        if (conforms(g_nodes[conn->node], gpu::kServiceClass)) {
          if (gpu::glass() && conn->type == 4) intel_pipe::close(rq.kobj_data);
          else if (gl_drawable::client(conn->type)) gl_drawable::close(rq.kobj_data);
          else gpu::close(conn->type);
        }
        release_fast_path(*conn);
      }
      if (rq.id == 2828 || rq.id == 2821) {
        const int n = rq.id == 2828 ? node : conn ? conn->node : -1;
        if (n >= 0 && conforms(g_nodes[n], "IOHIDEventService")) motion_properties(n, rq);
        out.u32(0);  // result
      }
      return true;
    case 2831:  // io_service_get_busy_state
      out.u32(0);
      return true;
    case 2856:  // io_service_get_state: state, busy_state, accumulated_busy_time
      out.u64(0);
      out.u32(0);
      out.u64(0);
      return true;
    case 2862: {  // io_service_open_extended(owningTask, connect_type, ndr, properties)
      if (!need_node()) return true;
      uint32_t type = rd.u32();
      ILOG(kMissing, "IOServiceOpen %s type %u", g_nodes[node].cls.c_str(), type);
      if (conforms(g_nodes[node], gpu::kServiceClass) && type == gpu::kEventClient) {
        // A shared event's port: no connection of this process's, an object every process
        // that is handed it reads the same.
        const uint64_t name = gpu::event_port_open();
        if (!name) { out.ret = kIOReturnUnsupported; return true; }
        out.ports.push_back(ipc::kobject_port(Kobj::kIoConnect, gpu::kEventPortTag | name));
        out.u32(0);  // result
        return true;
      }
      const bool gl = conforms(g_nodes[node], gpu::kServiceClass) && gl_drawable::client(type);
      if (gl && !gpu::native_opengl()) { out.ret = kIOReturnUnsupported; return true; }
      if (!gl && conforms(g_nodes[node], gpu::kServiceClass) && !(gpu::compositor() && type == 4)) {
        if (int32_t r = gpu::open(type)) { out.ret = r; return true; }
      }
      const uint64_t opened = g_conns.add(node, type);
      if (gl && !gl_drawable::open(opened, type)) { out.ret = kIOReturnNoMemory; return true; }
      if (conforms(g_nodes[node], "IOHIDEventService") && type == kHidFastPathClientType) {
        const MotionSensor* m = motion_sensor_of(node);
        if (!m || m->sensor != hostlink::kDeviceMotion) { out.ret = kIOReturnUnsupported; return true; }
      } else if (conforms(g_nodes[node], "IOHIDEventService")) {
        if (type != kHidEventServiceClientType) { out.ret = kIOReturnUnsupported; return true; }
        std::lock_guard<std::mutex> hold(g_hid_lock);
        HidService* h = hid_service(node);
        if (h->usage_page == kUsagePageConsumer && g_button_reader != getpid()) {
          pthread_t reader;
          if (create_host_thread(&reader, nullptr, deliver_buttons, nullptr) == 0) {
            pthread_detach(reader);
            g_button_reader = getpid();
          }
        }
        hostlink::set_input_sink(input_from_host);
        hostlink::start();
      }
      out.ports.push_back(ipc::kobject_port(Kobj::kIoConnect, opened));
      out.u32(0);  // result
      return true;
    }
    case 2820: {  // io_connect_add_client(connect_to)
      // The GPU bundle asks its own connection whether a port it was handed is a shared
      // event's port of the accelerator's, before it calls on it.
      uint64_t data = 0;
      const bool ours = conn && conn->type == gpu::kBundleClient &&
                        conforms(g_nodes[conn->node], gpu::kServiceClass);
      // Tuxintosh: the window server gives the HID system each frame buffer's connection (in
      // XNU, IOHIDSystem then knows the screen: its bounds, where the cursor is drawn).
      // The screen's bounds come here with the frame buffer's own calls.
      uint64_t peer = 0;
      const Connection* peer_conn = nullptr;
      const bool screen = conn && conforms(g_nodes[conn->node], "IOHIDSystem") && rq.nports &&
                          ipc::kobject_of(rq.ports[0], &peer) == Kobj::kIoConnect &&
                          (peer_conn = g_conns.at(peer)) && conforms(g_nodes[peer_conn->node], "IOFramebuffer");
      if (screen) return true;
      if (!ours || !rq.nports || ipc::kobject_of(rq.ports[0], &data) != Kobj::kIoConnect ||
          !(data & gpu::kEventPortTag))
        out.ret = kIOReturnBadArgument;
      return true;
    }
    case 2817: {  // io_connect_get_service
      if (conn) out.ports.push_back(object_port(conn->node));
      else out.ret = kIOReturnBadArgument;
      return true;
    }
    case 2865: case 2866: {  // io_connect_method, io_connect_async_method
      // The GPU bundle's calls are every frame's: in the log only with the traps.
      const bool event_port = kind == Kobj::kIoConnect && (rq.kobj_data & gpu::kEventPortTag);
      const bool gpu_call = (event_port || (conn && conn->type == gpu::kBundleClient &&
                                            conforms(g_nodes[conn->node], gpu::kServiceClass))) &&
                            !log_on(Log::kTrap);
      if (!event_port && !conn) {
        out.ret = kIOReturnBadArgument;
        return true;
      }
      bool async = rq.id == 2866;
      // Tuxintosh: preserve the reference words of the WindowServer callback.
      std::vector<uint64_t> async_refs;
      if (async) {
        const uint32_t nref = rd.u32();
        if (nref > 8) { out.ret = kIOReturnBadArgument; return true; }
        for (uint32_t k = 0; k < nref; ++k) async_refs.push_back(rd.u64());
      }
      uint32_t selector = rd.u32();
      std::vector<uint64_t> scalars = rd.scalars();
      std::string inband = rd.inband();
      uint64_t ool_in = rd.u64(), ool_in_size = rd.u64();
      if (ool_in && ool_in_size && ool_in_size <= (64u << 20))
        inband.assign(reinterpret_cast<const char*>(ool_in), ool_in_size);
      uint32_t inband_out = rd.u32(), scalar_out = rd.u32();
      // A struct output of more than 4096 bytes is written at ool_output, in the caller.
      uint64_t ool_addr = rd.u64();
      uint64_t ool_out = rd.u64();
      uint64_t ool_written = 0;
      if (event_port) {
        if (scalar_out > 16) scalar_out = 16;
        std::vector<uint64_t> oscal(scalar_out);
        int32_t r = gpu::event_method(rq.kobj_data & ~gpu::kEventPortTag, selector, scalars, oscal);
        if (r) {
          ILOG(kMissing, "GPU event port %llu method %u -> %#x",
               (unsigned long long)(rq.kobj_data & ~gpu::kEventPortTag), selector, r);
          out.ret = r;
          return true;
        }
        out.inband(nullptr, 0);
        out.u32(scalar_out);
        for (uint32_t k = 0; k < scalar_out; ++k) out.u64(oscal[k]);
        out.u64(0);  // ool_output_size
        return true;
      }
      const Connection cn = *conn;
      const std::string& cls = g_nodes[cn.node].cls;
      // So are the display's calls of a swap and a method of IOSurface's that is not here,
      // which the compositor calls four times a frame: seven calls a frame, a hundred and
      // fifty megabytes of log an hour at 120 frames a second.
      const bool frame_call = !log_on(Log::kTrap) &&
                              ((cls == "IOMobileFramebufferShim" && selector >= 4 && selector <= 6) ||
                               (cls == "IOSurfaceRoot" && selector == 58));
      if (cls != "AppleCredentialManager" && log_on(Log::kMissing) && !gpu_call && !frame_call) {
        char hex[400] = {};
        uint32_t n = rq.size > 24 + 120 ? 120 : rq.size - 24;
        for (uint32_t k = 0; k < n; ++k) snprintf(hex + 3 * k, 4, "%02x ", rq.body[k]);
        logf("  io_connect_method body(%u): %s", rq.size, hex);
        logf("IOConnectCall %s type %u selector %u (in %zu/%zu, out %u/%u/%llu)", cls.c_str(), cn.type,
             selector, scalars.size(), inband.size(), scalar_out, inband_out, (unsigned long long)ool_out);
      }
      if (inband_out > 4096) inband_out = 4096;
      if (scalar_out > 16) scalar_out = 16;
      std::vector<uint8_t> obytes(inband_out);
      std::vector<uint64_t> oscal(scalar_out);
      if (cls == "AppleCredentialManager") {
#ifdef TUXINTOSH_CONTEXT_LAB
        // Test guest only. Identify the length prefix, never log context data.
        if (selector == 0 && inband.size() >= 33 && uint8_t(inband[4]) == 0x28) {
          uint32_t n=0,count=0;
          memcpy(&n,inband.data()+28,4);
          if (n+36ull<=inband.size()) {
            memcpy(&count,inband.data()+32+n,4);
            logf("lab metadata count=%u size=%u",count,n);
          }
        }
        logf("ctx-call pid=%d conn=%u sel=%u scalar=%zu in=%zu out=%u ool=%llu/%llu cmd=%x ver=%u", proc::self_pid(), cn.type, selector, scalars.size(), inband.size(), inband_out, (unsigned long long)ool_in_size, (unsigned long long)ool_out, inband.size()>=8?uint8_t(inband[4]):0, inband.size()>=8?uint8_t(inband[7]):0);
        if (selector == 0 && inband.size() >= 24 && uint8_t(inband[4]) == 3) {
          std::string p;
          for (size_t k=24;k<inband.size();++k) {
            unsigned char ch=uint8_t(inband[k]);
            p += (ch >= 0x20 && ch < 0x7f) ? char(ch) : '.';
          }
          logf("ctx-policy %s", p.c_str());
        }
#endif
        if (!contexts || async || cn.type || !scalars.empty() || ool_out || ool_in_size) {
          out.ret = kIOReturnUnsupported;
          return true;
        }
        out.ret = mac_context::method(*contexts, proc::cred().euid, proc::self_pid(), now_ns(),
                                      selector, inband, obytes, oscal);
#ifdef TUXINTOSH_CONTEXT_LAB
        logf("ctx-lab pid=%d sel=%u cmd=%x ver=%d length=%zu room=%u sc=%u result=%x",
             proc::self_pid(), selector, inband.size() >= 8 ? uint8_t(inband[4]) : 0,
             inband.size() >= 8 ? uint8_t(inband[7]) : 0, inband.size(), inband_out, scalar_out, out.ret);
#endif
        if (out.ret) return true;
        inband_out = static_cast<uint32_t>(obytes.size());
      } else if (cls == "IOHIDResource") {
        out.ret = async ? kIOReturnUnsupported : button_method(*conn, selector, scalars, inband);
        if (out.ret) return true;
      } else if (cls == "AppleAPFSContainer" && selector == 9 && inband.size() >= 4 && inband_out >= 2) {
        // volume role (APFS_VOL_ROLE_*, u16) by 0-based volume index, in the volumes' order.
        // Tuxintosh: the RoleValue of the container's volumes in the registry, so that a
        // container with other volumes (the Intel root's) answers its own.
        uint32_t idx;
        memcpy(&idx, inband.data(), 4);
        std::vector<int> vols;
        for (int c : g_nodes[cn.node].children)
          if (g_nodes[c].cls == "AppleAPFSVolume") vols.push_back(c);
        const Value* role = idx < vols.size() ? g_nodes[vols[idx]].props.get("RoleValue") : nullptr;
        if (!role) { out.ret = kIOReturnNotFound; return true; }
        const uint16_t r = static_cast<uint16_t>(role->num);
        memcpy(obytes.data(), &r, 2);
      } else if (cls == "com_apple_filesystems_lifs") {
        // Tuxintosh: the driver of the file system modules (LiveFS). fskitd makes call 1 at
        // its start and ends when the call fails. No module mounts a volume here, so each
        // call succeeds with zeroes.
      } else if (cn.type == kHidFastPathClientType && conforms(g_nodes[cn.node], "IOHIDEventService")) {
        // 0 opens, 1 closes, 2 copies the latest event into the mapping (u32 size, the
        // event), none when the host's device motion is not on (a quarter of a second old).
        if (selector > 2) { out.ret = kIOReturnUnsupported; return true; }
        if (selector == 2 && cn.fast_path) {
          shm::Hold hold(g_latest_motion->lock);
          const uint64_t now = now_ns();
          if (g_latest_motion->time_ns && now - g_latest_motion->time_ns < 250000000ull) {
            memcpy(cn.fast_path + 1, &g_latest_motion->event, sizeof g_latest_motion->event);
            __atomic_store_n(cn.fast_path, static_cast<uint32_t>(sizeof g_latest_motion->event), __ATOMIC_RELEASE);
          } else {
            __atomic_store_n(cn.fast_path, 0u, __ATOMIC_RELEASE);
          }
        }
      } else if (gpu::glass() && cn.type == 4 && conforms(g_nodes[cn.node], gpu::kServiceClass)) {
        out.ret = intel_pipe::method(rq.kobj_data, selector, scalars, inband, oscal, obytes,
                                     ool_addr, ool_out, ool_written, async && rq.nports ? rq.ports[0] : 0, async_refs);
        if (out.ret) return true;
        inband_out = static_cast<uint32_t>(obytes.size());
      } else if (gl_drawable::client(cn.type) && conforms(g_nodes[cn.node], gpu::kServiceClass)) {
        if (async || ool_out) { out.ret = kIOReturnUnsupported; return true; }
        out.ret = gl_drawable::method(rq.kobj_data, selector, scalars, inband, oscal, obytes);
        if (out.ret) {
          ILOG(kMissing, "GL drawable type %u method %u -> %#x", cn.type, selector, out.ret);
          return true;
        }
      } else if (conforms(g_nodes[cn.node], gpu::kServiceClass)) {
        std::vector<uint8_t> so;
        int32_t r = gpu::method(cn.type, selector, scalars, inband, ool_addr && ool_out ? ool_out : inband_out,
                                oscal, so);
        if (r) {
          ILOG(kMissing, "GPU client %#x method %u -> %#x", cn.type, selector, r);
          out.ret = r;
          return true;
        }
        if (ool_addr && ool_out) {
          if (so.size() > ool_out || !vm::range_in_guest(ool_addr, so.size())) {
            out.ret = kIOReturnBadArgument;
            return true;
          }
          memcpy(reinterpret_cast<void*>(ool_addr), so.data(), so.size());
          ool_written = so.size();
          inband_out = 0;
        } else {
          obytes = so;
          inband_out = static_cast<uint32_t>(so.size());
        }
      } else if (cls == "IOSurfaceRoot" && async) {
        // Notification registrations (surface events for this client): accepted, never
        // fired.
        ILOG(kMissing, "IOSurface async method %u: accepted", selector);
      } else if (cls == "IOSurfaceRoot") {
        iosurface::Props props;
        bool have = selector == 0 && surface_props(inband, &props);
        if (selector == 0 && !have) { out.ret = kIOReturnBadArgument; return true; }
        std::vector<uint8_t> so;
        const bool values = selector >= 9 && selector <= 11;
        int32_t r = values ? surface_values(selector, inband, so)
                           : iosurface::method(selector, scalars, inband, have ? &props : nullptr, oscal, so);
        if (r) {
          if (!frame_call) ILOG(kMissing, "IOSurface method %u -> %#x", selector, r);
          out.ret = r;
          return true;
        }
        // IOSurfaceCopyValue requests the dictionary in a 16 KiB (or
        // larger) OOL buffer. Never send a truncated serialized object.
        if (values) {
          const bool indirect = ool_addr && ool_out;
          if (so.size() > (indirect ? ool_out : inband_out)) {
            out.ret = kIOReturnNoSpace;
            return true;
          }
          if (indirect) {
            if (!vm::range_in_guest(ool_addr, so.size())) { out.ret = kIOReturnBadArgument; return true; }
            if (!so.empty()) memcpy(reinterpret_cast<void*>(ool_addr), so.data(), so.size());
            ool_written = so.size();
            inband_out = 0;
            so.clear();
          } else {
            inband_out = static_cast<uint32_t>(so.size());
          }
        }
        if (so.size() > inband_out) so.resize(inband_out);
        if (!so.empty() || selector == 0 || selector == 4 || selector == 13 || selector == 34) {
          obytes = so;
          inband_out = static_cast<uint32_t>(so.size());
        }
      } else if (cls == "IOMobileFramebufferShim") {
        // The panel geometry (CLI --panel override or identity::get()). Everything else answers
        // success with zeros.
        if (selector == 8 && scalar_out >= 2) {  // GetDisplaySize
          oscal[0] = kPanelWidth;
          oscal[1] = kPanelHeight;
        } else if (selector == 28 && scalar_out >= 1) {  // GetDotPitch
          oscal[0] = kPanelPpi;
        } else if (selector == 29 && inband_out >= 8) {  // GetDisplayArea: mm, two floats
          float mm[2] = {kPanelWidth * 25.4f / kPanelPpi, kPanelHeight * 25.4f / kPanelPpi};
          memcpy(obytes.data(), mm, 8);
        } else if (selector == 12 && !scalars.empty()) {  // RequestPowerChange(on)
          const bool on = scalars[0] != 0;
          g_panel_on->store(on, std::memory_order_release);
          hostlink::power(on);
          if (!on) swaps_blank();
        } else if (selector == 18 && scalar_out >= 1) {  // IsMainDisplay
          // The virtual framebuffer drives the sole built-in panel.
          oscal[0] = 1;
        } else if (selector == 25 && scalar_out >= 1) {  // GetPowerState
          oscal[0] = g_panel_on->load(std::memory_order_acquire);
        } else if (selector == 4 && scalar_out >= 1) {  // SwapBegin -> swap id
          static uint32_t swap_id = 0;
          oscal[0] = ++swap_id;
        } else if (selector == 5 && inband.size() >= 0xac) {  // SwapEnd(swap state)
          if (log_on(Log::kMissing)) {
            // The whole state, as non-zero 32-bit words (to learn its layout).
            char line[1024];
            int n = 0;
            for (size_t o = 0; o + 4 <= inband.size() && n < 980; o += 4) {
              uint32_t v;
              memcpy(&v, inband.data() + o, 4);
              if (v) n += snprintf(line + n, sizeof line - n, "%zx:%x ", o, v);
            }
            logf("  SwapEnd state: %s", line);
          }
          // The state IOMobileFramebuffer.framework builds between SwapBegin and SwapEnd:
          // the swap id at 0x98, then the IOSurface id of each of the 4 layers.
          // Where it names events (its 5 slots of them: the value to wait for at 0x50 and
          // the value to signal at 0x78, 8 bytes each; the two events' ports at 0x2a8 and
          // 0x2bc, 4 bytes each), the swap is shown once those it waits on are there.
          uint32_t ids[5];
          memcpy(ids, inband.data() + 0x98, sizeof ids);
          Swap swap;
          swap.id = ids[0];
          for (int l = 1; l <= 4 && !swap.surface; ++l) {
            if (!ids[l]) continue;
            if (l > 1) {
              // Skip small overlay/cursor layers (e.g. 128x128 HW cursor on layer 2) on
              // cursor-only swaps so they do not replace the primary scanout surface.
              iosurface::Props lay;
              void* base = nullptr;
              if (!iosurface::hold(ids[l], &lay, &base)) continue;
              const bool full = lay.width >= g_panel_width / 2 && lay.height >= g_panel_height / 2;
              if (!full && !said_before(0xC0500000ull | (static_cast<uint64_t>(l) << 16) | lay.width)) {
                logf("iokit: SwapEnd skipped overlay layer %d surf=%u (%lux%lu bpr=%lu)",
                     l, ids[l], (unsigned long)lay.width, (unsigned long)lay.height,
                     (unsigned long)lay.bytes_per_row);
              }
              iosurface::unhold(ids[l]);
              if (!full) continue;
            }
            swap.surface = ids[l];
          }
          if (inband.size() >= 0x2d0) {
            for (int slot = 0; slot < 5; ++slot) {
              uint32_t ports[2];
              uint64_t values[2];
              memcpy(&ports[0], inband.data() + 0x2a8 + 4 * slot, 4);
              memcpy(&ports[1], inband.data() + 0x2bc + 4 * slot, 4);
              memcpy(&values[0], inband.data() + 0x50 + 8 * slot, 8);
              memcpy(&values[1], inband.data() + 0x78 + 8 * slot, 8);
              if (uint64_t name = swap_event_name(ports[0])) swap.waits.push_back({name, values[0]});
              if (uint64_t name = swap_event_name(ports[1])) swap.signals.push_back({name, values[1]});
            }
          }
          swap_end(std::move(swap));
        }
      } else if (conforms(g_nodes[cn.node], "AppleSMC")) {
        // AppleSMCClient: 0 open, 1 close, 2 a command in libSMC's parameter block (0xa8
        // bytes: the command at 0x2a, its index at 0x2c, the SMC's result at 0x28). An SMC
        // without keys: listing them by index ends at once (kSMCKeyIndexRangeError), and
        // every other command names a key it does not have (kSMCKeyNotFound).
        constexpr size_t kBlock = 0xa8, kResult = 0x28, kCommand = 0x2a;
        constexpr uint8_t kGetKeyFromIndex = 8, kKeyNotFound = 0x84, kKeyIndexRangeError = 0xb8;
        if (selector > 2) { out.ret = kIOReturnUnsupported; return true; }
        if (selector == 2) {
          if (inband.size() < kBlock || inband_out < kBlock) { out.ret = kIOReturnBadArgument; return true; }
          inband_out = kBlock;  // the reply is the block, whatever room the caller gave
          memcpy(obytes.data(), inband.data(), kBlock);
          const uint8_t command = static_cast<uint8_t>(inband[kCommand]);
          obytes[kResult] = command == kGetKeyFromIndex ? kKeyIndexRangeError : kKeyNotFound;
        }
      } else if (cls == "AppleKeyStore" && selector == 7 && scalar_out >= 1) {
        // aks_get_lock_state(handle) -> keybag state bits: locked 1, no passcode set 2,
        // has been unlocked since boot 4. A phone without a passcode: its keybag is open
        // from boot on (what waits for "first unlock" goes ahead).
        // The emulated device was already open. Only the password-present
        // bit changes. LocalAuthentication must still validate the password.
        oscal[0] = 4 | (configured_mac_password() ? 0 : 2);
      } else if (cls == "AppleKeyStore" && selector == 10 && !inband.empty() && inband.size() <= 64) {
        // aks_wrap_key(key, class, handle) -> wrapped key, class. On the phone the keybag's
        // class keys live in the SEP and wrap with AES; there is no SEP here, and nothing
        // that keeps a secret from whoever holds the files: a wrapped key is the key in an
        // envelope (magic, class, then the key: 8 bytes longer, as AES key wrap makes it)
        // that only unwraps as the class it was wrapped for.
        uint32_t env[2] = {kWrappedKeyMagic, scalars.size() > 1 ? static_cast<uint32_t>(scalars[1]) : 0};
        if (inband_out < 8 + inband.size()) { out.ret = kIOReturnNoSpace; return true; }
        inband_out = static_cast<uint32_t>(8 + inband.size());
        obytes.resize(inband_out);
        memcpy(obytes.data(), env, 8);
        memcpy(obytes.data() + 8, inband.data(), inband.size());
        if (scalar_out >= 1) oscal[0] = env[1];
      } else if (cls == "AppleKeyStore" && selector == 11) {
        // aks_unwrap_key(wrapped, class, handle) -> key
        uint32_t env[2] = {};
        if (inband.size() >= 8) memcpy(env, inband.data(), 8);
        uint32_t cls_wanted = scalars.size() > 1 ? static_cast<uint32_t>(scalars[1]) : 0;
        if (inband.size() <= 8 || env[0] != kWrappedKeyMagic || env[1] != cls_wanted ||
            inband_out < inband.size() - 8) {
          out.ret = kIOReturnBadArgument;  // not a key wrapped here, or for another class
          return true;
        }
        inband_out = static_cast<uint32_t>(inband.size() - 8);
        obytes.assign(inband.begin() + 8, inband.end());
      } else if (cls == "AppleKeyStore" && selector == 17) {
        // aks_get_device_state(handle) returns a DER SET of key/value SEQUENCEs.
        // MobileKeyBag reads the integer "sls" as the device lock state. On a device
        // without a passcode that state is 3 (disabled), distinct from selector 7's flags.
        constexpr uint8_t state[] = {0x31, 10, 0x30, 8, 0x0c, 3, 's', 'l', 's', 0x02, 1, 3};
        if (scalars.size() != 1 || !inband.empty() || scalar_out != 0) {
          out.ret = kIOReturnBadArgument;
          return true;
        }
        if (inband_out < sizeof state) { out.ret = kIOReturnNoSpace; return true; }
        inband_out = sizeof state;
        memcpy(obytes.data(), state, sizeof state);
        if (configured_mac_password()) obytes[sizeof state - 1] = 0;
      } else if (cls == "IOPMrootDomain" && selector == 17 && scalar_out >= 1) {
        // kPMRequestIdleSleepRevert -> bool (1 = awake / revert succeeded).
        // powerd calls this in IOPMAssertionDeclareSystemActivityWithProperties;
        // returning 0 makes powerd report systemState=1 (sleeping), causing
        // SWSystemActivityAssertion (BKBootUIPresenter, BacklightServices) to
        // hang waiting for the next wake instead of activating immediately.
        oscal[0] = 1;
      } else if (conforms(g_nodes[cn.node], "IOHIDEventService")) {
        // IOHIDEventServiceUserClient: 0 open(options), 1 close, 2 copyEvent(type, options;
        // the matching event) -> the event. Only the telephony device answers copyEvent,
        // with the ring/silent switch's position; nothing takes element values.
        if (selector == 2) {
          struct {
            HidEventHeader h;
            HidKeyboardEventData e;
          } __attribute__((packed)) q{};
          const auto& n = g_nodes[cn.node].props;
          const Value* page = n.get("PrimaryUsagePage");
          const Value* usage = n.get("PrimaryUsage");
          HidKeyboardEventData match{};
          if (inband.size() >= sizeof q) memcpy(&match, inband.data() + sizeof q.h, sizeof match);
          if (!page || page->num != kUsagePageTelephony || !usage || usage->num != kUsageTelephonyPhone ||
              scalars.empty() || scalars[0] != 3 || match.usage_page != kUsagePageTelephony ||
              match.usage != kUsageRinger) {
            out.ret = kIOReturnUnsupported;
            return true;
          }
          q.h.timestamp = commpage::absolute_time();
          q.h.sender = g_nodes[cn.node].id;
          q.h.options = kHidOptAbsolute;
          q.h.event_count = 1;
          q.e.size = sizeof q.e;
          q.e.type = 3;  // keyboard
          q.e.options = kHidOptAbsolute;
          q.e.usage_page = kUsagePageTelephony;
          q.e.usage = kUsageRinger;
          {
            std::lock_guard<std::mutex> hold(g_hid_lock);
            q.e.down = g_ringer_on;
          }
          if (ool_addr && ool_out) {
            if (ool_out < sizeof q || !vm::range_in_guest(ool_addr, sizeof q)) { out.ret = kIOReturnBadArgument; return true; }
            memcpy(reinterpret_cast<void*>(ool_addr), &q, sizeof q);
            ool_written = sizeof q;
            inband_out = 0;
          } else {
            if (inband_out < sizeof q) { out.ret = kIOReturnBadArgument; return true; }
            inband_out = sizeof q;
            memcpy(obytes.data(), &q, sizeof q);
          }
        } else if (selector > 1) {
          out.ret = kIOReturnUnsupported;
          return true;
        }
      } else if (conforms(g_nodes[cn.node], "IOFramebuffer")) {
        int32_t r = fb_method(g_nodes[cn.node], selector, scalars, oscal, obytes);
        if (r) { out.ret = r; return true; }
        inband_out = static_cast<uint32_t>(obytes.size());
      } else if (cn.node == intel_display::display.control && intel_display::active()) {
        // Tuxintosh: AGDC's 0x711 capability table travels out of line.
        const bool indirect = ool_addr && ool_out;
        std::vector<uint8_t> answer;
        int32_t r = intel_display::attribute(selector, inband, indirect ? ool_out : inband_out, answer);
        ILOG(kFrames, "intel display: AGDC %#x in %zu out %llu -> %#x (%zu bytes)", selector,
             inband.size(), (unsigned long long)(indirect ? ool_out : inband_out),
             static_cast<uint32_t>(r), answer.size());
        if (r) { out.ret = r; return true; }
        if (indirect) {
          if (!answer.empty() && !vm::range_in_guest(ool_addr, answer.size())) {
            out.ret = kIOReturnBadArgument;
            return true;
          }
          if (!answer.empty()) memcpy(reinterpret_cast<void*>(ool_addr), answer.data(), answer.size());
          ool_written = answer.size();
          inband_out = 0;
        } else {
          obytes = std::move(answer);
          inband_out = static_cast<uint32_t>(obytes.size());
        }
      } else if (cls == "AppleGPUWrangler") {
        // Tuxintosh: the service of an Intel Mac that tells the window server which graphics
        // cards there are. The interface is what GPUWrangler.framework asks for: the
        // selectors and the sizes are those of its calls, the fields those its accessors read.
        //   0xa0000001 (u32 version) -> u32: the client says which version it speaks.
        //   0xa0000002 -> the cards: u32 count, 56 bytes, then up to 16 records of 568
        //     bytes: u16 id, u16, u32 flags (0x10: integrated), u64 the registry ID of the
        //     card's control service (AGDC: none here), u64 the card's (its PCI device),
        //     u64 how many frame buffers, 32 of (u64 the frame buffer's registry ID, u64
        //     its accelerator's index), 3 u64 (the accelerator's and two more services').
        //   0xa0000004 (u64 deadline): waits until the cards are published. They are.
        // The rest (events of cards that come and go, a card's attributes) is not here.
        constexpr uint32_t kSetVersion = 0xa0000001, kCards = 0xa0000002, kWaitForPublish = 0xa0000004;
        constexpr size_t kCardsSize = 0x23bc, kCardAt = 60;
        if (selector == kSetVersion && inband.size() >= 4 && inband_out >= 4) {
          memcpy(obytes.data(), inband.data(), 4);
        } else if (selector == kCards) {
          std::vector<uint8_t> cards(kCardsSize);
          auto put = [&](size_t at, uint64_t v, size_t n) { memcpy(cards.data() + at, &v, n); };
          int card = -1, fb = -1;
          for (size_t k = 0; k < g_nodes.size(); ++k) {
            if (fb < 0 && conforms(g_nodes[k], "IOFramebuffer")) fb = static_cast<int>(k);
          }
          if (fb >= 0) card = g_nodes[fb].parent;
          if (card >= 0) {
            put(0, 1, 4);
            put(kCardAt, 0x100, 2);
            put(kCardAt + 4, 0x10, 4);
            put(kCardAt + 16, g_nodes[card].id, 8);
            put(kCardAt + 24, 1, 8);
            put(kCardAt + 32, g_nodes[fb].id, 8);
            // The accelerator ID follows 32 framebuffer/index pairs. Each
            // port must agree with the AGDC table and IOAccelIndex.
            if (intel_display::active() && fb == intel_display::display.framebuffer) {
              put(kCardAt + 8, g_nodes[intel_display::display.control].id, 8);
              put(kCardAt + 24, intel_display::count(), 8);
              for (unsigned i = 0; i < intel_display::count(); ++i) {
                put(kCardAt + 32 + 16 * i, g_nodes[intel_display::port(i).framebuffer].id, 8);
                put(kCardAt + 40 + 16 * i, i, 8);
              }
              put(kCardAt + 32 + 32 * 16, g_nodes[intel_display::display.accelerator].id, 8);
              ILOG(kFrames, "intel display: GPUWrangler linked AGDC, accelerator and framebuffer");
            }
          }
          if (ool_addr && ool_out) {
            if (ool_out < kCardsSize || !vm::range_in_guest(ool_addr, kCardsSize)) { out.ret = kIOReturnBadArgument; return true; }
            memcpy(reinterpret_cast<void*>(ool_addr), cards.data(), kCardsSize);
            ool_written = kCardsSize;
          } else {
            if (inband_out < kCardsSize) { out.ret = kIOReturnBadArgument; return true; }
            memcpy(obytes.data(), cards.data(), kCardsSize);
          }
        } else if (selector != kWaitForPublish) {
          out.ret = kIOReturnUnsupported;
          return true;
        }
      } else if (!accepting(cls)) {
        out.ret = kIOReturnUnsupported;
        return true;
      }
      out.inband(obytes.data(), inband_out);
      out.u32(scalar_out);
      for (uint32_t k = 0; k < scalar_out; ++k) out.u64(oscal[k]);
      out.u64(ool_written);  // ool_output_size
      return true;
    }
    default:
      ILOG(kMissing, "IOKit routine %u on kobject %d", rq.id, static_cast<int>(kind));
      return false;
  }
  (void)kIOReturnUnsupported;
  (void)kIOReturnNoDevice;
}

void init() {
  g_latest_motion = shm::make<LatestMotion>();
  contexts = new (shm::alloc(sizeof(mac_context::Table))) mac_context::Table{};
  // Tuxintosh: allocate once before forking, before the optional GPU attaches.
  intel_display::shared = new (shm::alloc(sizeof(intel_display::Shared))) intel_display::Shared{};
}

}  // namespace idroid::iokit

#ifdef __x86_64__
namespace idroid::hostlink {
void set_gpu_panel(bool enabled) {
  std::lock_guard<std::mutex> hold(iokit::g_fronts[0].lock);
  iokit::g_exports.enabled.store(enabled);
  if (!enabled) iokit::g_exports.discard(iokit::g_exports.pending);
}
bool take_gpu_frame(GpuFrame* out) {
  std::lock_guard<std::mutex> hold(iokit::g_fronts[0].lock);
  auto& ready = iokit::g_exports.pending;
  if (ready.fd < 0) return false;
  *out = ready;
  ready = {};
  return true;
}
void release_gpu_slot(uint32_t slot) {
  if (slot == 0 || slot == 2) iokit::g_exports.busy[slot / 2].store(false);
}
}  // namespace idroid::hostlink
#endif
