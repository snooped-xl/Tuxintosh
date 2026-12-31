// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Tuxintosh: the Intel display services. Included by iokit.cpp inside its private
// namespace, next to the registry helpers. Layouts from the Reims GPU driver
// (guest/kext/src/RgfxDeviceControl.cpp, RgfxAgdcDisplays.hpp, ReimsGraphics.cpp
// and RgfxAccelerator.cpp, revision 35ae0d81) and IOGraphicsTypes.h (WSAA).
// The login session may opt in to a second independent port on the same
// accelerator. The on-disk registry and the ordinary single-panel boot stay intact.

std::string path_of(int i, const std::string& plane);
uint64_t num_of(const Value& d, const char* key);

namespace intel_display {

struct Display {
  int card = -1, accelerator = -1, framebuffer = -1, control = -1;
  uint32_t width = 0, height = 0;
  std::string edid;
};
Display display, right;

uint32_t count() { return right.framebuffer >= 0 ? 2u : 1u; }
const Display& port(unsigned i) { return i ? right : display; }
bool is_framebuffer(int node) {
  return node >= 0 && (node == display.framebuffer || node == right.framebuffer);
}
unsigned index_of(const Node& fb) {
  return right.framebuffer >= 0 && &fb == &g_nodes[right.framebuffer] ? 1u : 0u;
}

// A set by the window server is visible to other clients after fork.
struct Shared {
  std::atomic<uint32_t> wsaa[2]{};
  std::atomic<uint32_t> init_flags{0};
};
Shared* shared = nullptr;
constexpr uint32_t kWindowServerActive = 0x77737276;  // 'wsrv'
constexpr uint32_t kStateMask = 0xf, kTransactional = 0x10;
constexpr uint32_t kDevice = 0x5247;  // RGFX_PCI_DEVICE_ID

bool active() {
  return display.control >= 0 && !gpu::kept_from_here();
}

Value string(const char* s) {
  Value v;
  v.t = Value::kString;
  v.s = s;
  return v;
}

Value boolean(bool b) {
  Value v;
  v.t = Value::kBool;
  v.b = b;
  return v;
}

// Build a second IOService branch from the prepared, mode-adjusted Intel
// framebuffer. Reims uses one dependent group on the PCI device and one
// IOAccelIndex per display. Keep display0 under each independent framebuffer.
void attach_right(uint64_t last_id) {
  const int fb = display.framebuffer;
  if (last_id > UINT64_MAX - 3 || (display.edid.size() != 128 && display.edid.size() != 256)) return;
  int connection = -1, screen = -1;
  for (int c : g_nodes[fb].children) {
    if (!conforms(g_nodes[c], "IODisplayConnect")) continue;
    for (int d : g_nodes[c].children) {
      if (!conforms(g_nodes[d], "IODisplay")) continue;
      const Value* edid = g_nodes[d].props.get("IODisplayEDID");
      if (!edid || edid->t != Value::kData || edid->s.size() != display.edid.size()) continue;
      connection = c;
      screen = d;
      break;
    }
    if (screen >= 0) break;
  }
  if (screen < 0) return;

  const int next = static_cast<int>(g_nodes.size());
  Node second = g_nodes[fb], connector = g_nodes[connection], monitor = g_nodes[screen];
  second.id = last_id + 1;
  // Qualify both registry names. An unqualified name is also an alias
  // for a unit in from_path(), which would otherwise hide the right port.
  const std::string original_name = second.name;
  g_nodes[fb].name += "@0";
  second.name += "@1";
  second.children = {next + 1};
  set_prop(second.props, "IOAccelIndex", make_num(1, 32));
  set_prop(second.props, "IOFBDependentIndex", make_num(1, 32));
  set_prop(second.props, "IOFramebufferOpenGLIndex", make_num(1));
  connector.id = last_id + 2;
  connector.parent = next;
  connector.children = {next + 2};
  monitor.id = last_id + 3;
  monitor.parent = next + 1;
  monitor.children.clear();
  // Synthetic TUX1 and TUX2 serials also let the session layout helper
  // identify the primary without relying on enumeration order or real IDs.
  auto identify = [&](Node& target, const std::string& name, uint32_t serial) {
    set_prop(target.props, "DisplaySerialNumber", make_num(serial, 32));
    Value flags;
    flags.t = Value::kData;
    flags.s.assign(4, 0);
    set_prop(target.props, "IODisplayConnectFlags", std::move(flags));
    for (auto& [key, value] : target.props.dict) {
      if (key == "IODisplayPrefsKey") {
        const std::string needle = "/" + original_name + "/";
        const auto start = value.s.find(needle);
        if (start != std::string::npos)
          value.s.replace(start, needle.size(), "/" + name + "/");
      }
      if ((key != "IODisplayEDID" && key != "IODisplayEDIDOriginal") ||
          value.t != Value::kData || value.s.size() != display.edid.size()) continue;
      auto* data = reinterpret_cast<uint8_t*>(value.s.data());
      for (unsigned b = 0; b < 4; ++b) data[12 + b] = static_cast<uint8_t>(serial >> (8 * b));
      uint8_t sum = 0;
      for (unsigned i = 0; i < 127; ++i) sum += data[i];
      data[127] = static_cast<uint8_t>(-sum);
    }
  };
  identify(g_nodes[screen], g_nodes[fb].name, 0x54555831);
  identify(monitor, second.name, 0x54555832);
  display.edid = g_nodes[screen].props.get("IODisplayEDID")->s;
  right = display;
  right.framebuffer = next;
  right.edid = monitor.props.get("IODisplayEDID")->s;
  set_prop(g_nodes[display.accelerator].props, "DisplayPortCount", make_num(2, 32));
  g_nodes[display.card].children.push_back(next);
  g_nodes.push_back(std::move(second));
  g_nodes.push_back(std::move(connector));
  g_nodes.push_back(std::move(monitor));
  ILOG(kFrames, "intel display: second framebuffer %#llx at +%u+0, %ux%u",
       (unsigned long long)g_nodes[next].id, display.width, right.width, right.height);
}

void attach() {
  if (!gpu::glass() || !gpu::present()) return;
  int accelerator = -1;
  uint64_t last_id = 0;
  for (size_t i = 0; i < g_nodes.size(); ++i) {
    const Node& n = g_nodes[i];
    if (n.id > last_id) last_id = n.id;
    if (n.cls == "RgfxAccelerator") accelerator = static_cast<int>(i);
  }
  if (accelerator < 0 || last_id == UINT64_MAX) return;
  const int card = g_nodes[accelerator].parent;
  if (card < 0 || g_nodes[card].cls != "IOPCIDevice") return;
  int fb = -1;
  for (int child : g_nodes[card].children) {
    if (conforms(g_nodes[child], "IOFramebuffer")) { fb = child; break; }
  }
  if (fb < 0) return;
  const uint64_t w = num_of(g_nodes[fb].props, "IOFBWidth");
  const uint64_t h = num_of(g_nodes[fb].props, "IOFBHeight");
  if (!w || !h || w > 8192 || h > 8192) return;
  display.card = card;
  display.framebuffer = fb;
  display.accelerator = accelerator;
  display.width = static_cast<uint32_t>(w);
  display.height = static_cast<uint32_t>(h);
  for (int connector : g_nodes[fb].children) {
    for (int screen : g_nodes[connector].children) {
      const Value* edid = g_nodes[screen].props.get("IODisplayEDID");
      if (edid && edid->t == Value::kData) display.edid = edid->s;
    }
  }

  // All three services are siblings on the same PCI function. Preserve its
  // registry ID, location, existing framebuffer and the prepared display's EDID.
  Value device_id;
  device_id.t = Value::kData;
  device_id.s.assign(reinterpret_cast<const char*>(&kDevice), sizeof(kDevice));
  set_prop(g_nodes[card].props, "device-id", std::move(device_id));
  // Tuxintosh: System Information uses the PCI model (NUL-terminated data)
  // and VRAM,totalMB (OSNumber), as in Reims RgfxAccelerator::start. Its
  // display lookup also keys the PCI providers by AAPL,address. Use this
  // virtual card's unique registry ID, never a host pointer or a real BAR.
  uint32_t vram_mib = 0;
  const std::string model = gpu::display_model(vram_mib);
  if (tuxintosh::pc::discrete_mib && model == tuxintosh::pc::discrete_name)
    vram_mib = tuxintosh::pc::discrete_mib;
  Value& pci = g_nodes[card].props;
  // Tuxintosh: the Intel display reporter enumerates both a PCI display
  // class and a device-tree display type independently. This PCI function
  // already has class 0x03. Avoid advertising it a second time as a DT GPU.
  const Value* code = pci.get("class-code");
  if (code && code->t == Value::kData && code->s.size() == 4 &&
      code->s[2] == 3 && code->s[3] == 0) {
    for (auto it = pci.dict.begin(); it != pci.dict.end(); ++it) {
      if (it->first == "device_type" && it->second.t == Value::kData &&
          it->second.s == std::string("display\0", 8)) {
        pci.dict.erase(it);
        break;
      }
    }
  }
  if (!model.empty()) {
    Value data;
    data.t = Value::kData;
    data.s.assign(model.c_str(), model.size() + 1);
    set_prop(pci, "model", std::move(data));
  }
  if (vram_mib) {
    set_prop(pci, "VRAM,totalMB", make_num(vram_mib, 32));
    set_prop(g_nodes[accelerator].props, "VRAM,totalMB", make_num(vram_mib, 32));
  }
  if (!pci.get("AAPL,address") && (!model.empty() || vram_mib)) {
    Value address;
    address.t = Value::kData;
    const uint64_t id = g_nodes[card].id;
    address.s.assign(reinterpret_cast<const char*>(&id), sizeof id);
    set_prop(pci, "AAPL,address", std::move(address));
  }
  Value& f = g_nodes[fb].props;
  set_prop(f, "IOAccelTypes", string(path_of(accelerator, "IOService").c_str()));
  set_prop(f, "IOAccelIndex", make_num(0, 32));
  set_prop(f, "IOFBDependentID", make_num(g_nodes[fb].id));
  set_prop(f, "IOFBDependentIndex", make_num(0, 32));
  // IOFramebuffer::initFB (IOGraphics) requests a redraw when no boot logo
  // was retained. This aperture is newly mapped and initially empty.
  set_prop(f, "IOFBNeedsRefresh", boolean(true));
  // This is the x86 Reims framebuffer's IOObjectGetClass name. CoreDisplay
  // uses the class family to choose the transactional display interface.
  set_prop(f, "IOClassNameOverride", string("ReimsGraphicsAMD"));

  Value capabilities;
  set_prop(capabilities, "DisplayPipeSupported", boolean(true));
  set_prop(capabilities, "TransactionsSupported", boolean(true));
  Value properties;
  set_prop(properties, "IOAccelDisplayPipeCapabilities", std::move(capabilities));
  set_prop(properties, "IOMatchCategory", string("IOAccelerator"));
  Value& a = g_nodes[accelerator].props;
  set_prop(a, "IOAccelIndex", make_num(0, 32));
  set_prop(a, "AcceleratorProperties", std::move(properties));

  Node n;
  n.name = n.cls = "RgfxDeviceControl";
  n.chain = {n.cls, "AppleGraphicsDeviceControl", "IOService", "IORegistryEntry", "OSObject"};
  n.parent = card;
  n.planes = 1;
  n.id = last_id + 1;
  set_prop(n.props, "IOClass", string(n.cls.c_str()));
  set_prop(n.props, "IOProviderClass", string("IOPCIDevice"));
  set_prop(n.props, "IOMatchCategory", string(n.cls.c_str()));
  set_prop(n.props, "CFBundleIdentifier", string("ai.aneesiqbal.ReimsGraphics"));
  display.control = static_cast<int>(g_nodes.size());
  g_nodes[card].children.push_back(display.control);
  g_nodes.push_back(std::move(n));
  if (hostlink::g_dual_panel) attach_right(last_id + 1);
  ILOG(kFrames, "intel display: PCI %#llx AGDC %#llx accelerator %#llx framebuffer %#llx, %ux%u",
       (unsigned long long)g_nodes[card].id, (unsigned long long)g_nodes[display.control].id,
       (unsigned long long)g_nodes[accelerator].id, (unsigned long long)g_nodes[fb].id,
       display.width, display.height);
}

// AGDC exchanges packed structures with IOPresentment. The caller supplies
// capacity, not an allocation size. No guest value can grow the output past
// the largest table of the interface. Unimplemented attributes stay unsupported.
int32_t attribute(uint32_t selector, const std::string& in, uint64_t capacity,
                  std::vector<uint8_t>& out) {
  constexpr size_t kQuerySize = 0x196c;
  size_t size = 0;
  switch (selector) {
    case 1: size = 0x2c; break;   // device description
    case 3: size = 4; break;      // framebuffer and accelerator
    case 0x921: size = 0xb0; break;
    case 0x925: size = 12; break; // connection status
    case 0x980: size = 0xdc; break; // provider and framebuffers
    case 0x986: size = 0x90; break; // EDID
    case 0x711: size = kQuerySize; break;
    default: return kIOReturnUnsupported;
  }
  auto read32 = [&](size_t offset) {
    uint32_t value = 0;
    if (offset + sizeof(value) <= in.size()) memcpy(&value, in.data() + offset, sizeof(value));
    return value;
  };
  if (selector == 3 && !capacity && in.size() == 4) {
    shared->init_flags.store(read32(0));
    out.clear();
    return 0;
  }
  if (capacity < size) return kIOReturnNoSpace;
  out.assign(size, 0);
  auto put = [&](size_t offset, uint64_t value, size_t bytes = 4) {
    if (offset + bytes <= size) memcpy(out.data() + offset, &value, bytes);
  };
  switch (selector) {
    case 1: {
      constexpr char name[] = "ReimsGraphics";
      put(0, 0x10000);
      memcpy(out.data() + 4, name, sizeof(name));
      put(0x24, 0x106b, 2);  // AGDC's platform ID, distinct from the PCI vendor
      put(0x26, kDevice, 2);
      put(0x28, 2);          // graphics device with display
      break;
    }
    case 3:
      put(0, 3);  // both services are registered on this PCI function
      break;
    case 0x980:
      // Mask bit 1 is the first port. The user client returns registry IDs,
      // not kernel pointers. The last of the five counts is read by IOPresentment.
      for (size_t i = 0; i < 4; ++i) put(i * 8, ((1ull << count()) - 1) << 1, 8);
      for (size_t i = 0; i < 5; ++i) put(0x20 + i * 4, count());
      put(0x34, g_nodes[display.card].id, 8);
      for (unsigned i = 0; i < count(); ++i) put(0x3c + i * 8, g_nodes[port(i).framebuffer].id, 8);
      break;
    case 0x921:
      // Reims' per-pipe ABI record. The mode size itself is a 0x711 query.
      put(8, 1, 8);
      put(0x1c, 0x500);
      put(0x20, 0x400);
      put(0x44, 0x500);
      put(0x54, 0x400);
      put(0x84, 1);
      break;
    case 0x925:
      // The type-2 IOPresentment client on macOS 26.7.3 sends the zero-based
      // framebuffer index. Reims' vendor callback below Apple's AGDC layer
      // receives the one-based port number. Both conventions report a connected port.
      if (in.size() != size || read32(0) > count()) return kIOReturnBadArgument;
      memcpy(out.data(), in.data(), 8);
      put(8, 1); // the prepared framebuffer has a single connected display
      break;
    case 0x986: {
      if (in.size() != size || !read32(0) || read32(0) > count()) return kIOReturnBadArgument;
      const auto& edid = port(read32(0) - 1).edid;
      const uint32_t block = read32(8);
      if (block >= edid.size() / 128) return kIOReturnNotFound;
      memcpy(out.data(), in.data(), 12);
      memcpy(out.data() + 12, edid.data() + 128 * block, 128);
      break;
    }
    case 0x711: {
      // The capability request uses a zero-based pipe, unlike 0x925/0x986.
      if (in.size() != size || read32(0) >= count()) return kIOReturnBadArgument;
      const Display& panel = port(read32(0));
      const uint32_t query = read32(4);
      if (!query || (query & (query - 1)) || !(query & 0xffbf)) return kIOReturnUnsupported;
      memcpy(out.data(), in.data(), 8);
      put(8, 1);  // entry count
      constexpr size_t entry = 12;
      if (query == 1) {
        // Single plane's Reims display configuration record.
        put(entry, 5);
        put(entry + 0x10, 8);
        put(entry + 0x20, 0x30300);
        put(entry + 0x24, 0xbf800000);  // -1.0f
        put(entry + 0x28, 0x3f800000);  //  1.0f
      } else if (query == 0x10) {
        for (size_t i = 0; i < 2; ++i) {
          const size_t at = entry + 0x1c + i * 0x188;
          put(at, 1, 8);
          put(at + 8, panel.height);
          put(at + 12, panel.width);
          put(at + 16, panel.height);
          put(at + 20, panel.width);
          put(at + 24, 0x10000);
        }
      }
      // All other entries, including hardware gamma, name no plane. The
      // compositor applies colour to its own frames on this readback path.
      break;
    }
  }
  return 0;
}

}  // namespace intel_display
