// SPDX-License-Identifier: GPL-3.0-or-later
// A local synthetic registry. No guest root, graphics device or host display.
#include <cassert>
#include <semaphore>
#include "../kernel/iokit.cpp"

// Block a real display transaction at the readback boundary. No elapsed-time
// threshold decides success. The same head's VBL and the other head's swap
// must complete before the test allows this read to finish.
static std::atomic<uint32_t> blocked_surface{};
static std::binary_semaphore reading{0}, resume_read{0};
static std::binary_semaphore vblank[2] = {std::binary_semaphore{0},std::binary_semaphore{0}};

namespace idroid {
uint32_t g_log_mask;
void logf(const char*, ...) {}
namespace hostlink {
bool g_prepare_scanout = false;
bool g_early_readback = false;
}
namespace gpu {
bool present() { return true; }
bool native_opengl() { return false; }
bool native_h264() { return false; }
bool native_video_driver() { return false; }
bool compositor() { return true; }
bool present_surface(uint32_t, bool*, uint64_t, uint64_t) { abort(); }
bool glass() { return true; }
bool scanout_copy(uint32_t, hostlink::GpuFrame&) { return false; }
bool kept_from_here() { return false; }
std::string display_model(uint32_t&) { return {}; }
}
namespace vm {
int map_anon(uint64_t* a, uint64_t bytes, uint64_t, uint32_t, int prot) {
  void* p = mmap(nullptr, bytes, prot, MAP_ANONYMOUS|MAP_PRIVATE, -1, 0);
  if (p == MAP_FAILED) return -1;
  *a = reinterpret_cast<uint64_t>(p);
  return 0;
}
}
namespace commpage {
uint64_t absolute_time() {
  timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec*1000000000ull + t.tv_nsec;
}
}
namespace ipc {
bool port_is_receive(uint32_t) { return false; }
uint64_t kernel_send(uint32_t port, uint32_t, const uint8_t* bytes, uint32_t size, uint64_t, const exceptions::Reply*) {
  assert(port >= 301 && port <= 302 && size == 104 + 6*8);
  uint64_t args[6];
  memcpy(args, bytes + 100, sizeof args);
  assert(args[0] == port && args[1] == 42);
  assert(((args[5] << 32) | args[4]) > ((args[3] << 32) | args[2]));
  vblank[port - 301].release();
  return 0;
}
}
namespace iosurface {
uint32_t pixel[4] = {0, 111, 222, 333};
std::atomic<int> refs[4]{};
bool hold(uint32_t id, Props* p, void** base) {
  if (!id || id > 3) return false;
  *base = pixel + id;
  *p = {};
  p->width = p->height = p->element_width = p->element_height = 1;
  p->bytes_per_element = p->bytes_per_row = p->alloc_size = 4;
  ++refs[id];
  return true;
}
void unhold(uint32_t id) { assert(refs[id]-- > 0); }
bool cpu_reads(uint32_t id, unsigned head) {
  assert(head < 2 && refs[id] > 0);
  uint32_t target = id;
  if (blocked_surface.compare_exchange_strong(target, 0)) {
    reading.release();
    resume_read.acquire();
  }
  return refs[id] > 0;
}
}
int create_host_thread(pthread_t* t, const pthread_attr_t* a, void* (*fn)(void*), void* arg) {
  return pthread_create(t, a, fn, arg);
}
namespace hostlink {
bool (*locks[2])(Picture*, unsigned);
void (*unlocks[2])();
void set_scanout(bool (*lock)(Picture*, unsigned), void (*unlock)(), unsigned head) {
  locks[head] = lock;
  unlocks[head] = unlock;
}
void changed(bool by_host, unsigned head, bool early) {
  assert(!by_host && head <= 1);
  if (early) assert(g_early_readback);
}
bool g_unpaced = false;
bool g_dual_panel;
int g_refresh_hz = 72;
}
}
using namespace idroid;
using namespace idroid::iokit;
int main(int argc, char** argv) {
  alarm(5);
  intel_display::Shared shared{};
  intel_display::shared = &shared;
  const bool dual = argc > 1;
  const bool high = argc > 2 && !strcmp(argv[2], "high");
  hostlink::g_early_readback = argc > 2 && !strcmp(argv[2], "early");
  hostlink::g_prepare_scanout = argc > 2 && !strcmp(argv[2], "prepare");
  hostlink::g_dual_panel = dual;
  auto add = [](int parent, const char* name, const char* cls) {
    int idx = static_cast<int>(g_nodes.size());
    Node n;
    n.name = name;
    n.cls = cls;
    n.chain.push_back(cls);
    n.parent = parent;
    n.planes = 1;
    n.id = 0x100000000ull + idx;
    if (parent >= 0) g_nodes[parent].children.push_back(idx);
    g_nodes.push_back(n);
    return idx;
  };
  add(-1, "Root","IORegistryEntry");
  const int card = add(0, "display@2","IOPCIDevice");
  const int fb = add(card, "IONDRVFramebuffer", "IONDRVFramebuffer");
  g_nodes[fb].chain.push_back("IOFramebuffer");
  const int connector = add(fb, "display0", "IODisplayConnect");
  const int screen = add(connector, "AppleDisplay", "AppleDisplay");
  g_nodes[screen].chain.push_back("IODisplay");
  const int accel = add(card, "RgfxAccelerator", "RgfxAccelerator");
  set_prop(g_nodes[accel].props, "DisplayPortCount", make_num(1));
  Value edid;
  edid.t = Value::kData;
  edid.s.assign(128, 0);
  set_prop(g_nodes[screen].props, "IODisplayEDID", edid);
  set_prop(g_nodes[screen].props, "IODisplayEDIDOriginal", edid);
  set_prop(g_nodes[screen].props, "IODisplayPrefsKey",
      intel_display::string("IOService:/display@2/IONDRVFramebuffer/display0/AppleDisplay-756e6b6e-717"));
  if (high) {
    hostlink::g_refresh_hz = 180;
    intel_mode(2560,1440,180);
  } else intel_mode(1920,1080,72);
  intel_display::attach();
  assert(intel_display::active() && intel_display::count() == 1u + dual);
  assert(num_of(g_nodes[accel].props, "DisplayPortCount") == 1u + dual);
  std::vector<uint8_t> out;
  auto get = [&](size_t offset, size_t bytes = 4) {
    assert(out.size() >= offset + bytes);
    uint64_t word = 0;
    memcpy(&word, out.data() + offset, bytes);
    return word;
  };
  auto attr = [&](unsigned selector, unsigned size, unsigned port, unsigned query = 0) {
    std::string request(size, 0);
    memcpy(request.data(), &port, 4);
    memcpy(request.data() + 4, &query, 4);
    return intel_display::attribute(selector, request, size, out);
  };
  if (high) {
    for (unsigned i = 0; i < 2; ++i) {
      const auto& panel = intel_display::port(i);
      const auto& props = g_nodes[panel.framebuffer].props;
      assert(panel.width == 2560 && panel.height == 1440);
      assert(num_of(props, "IOFBCurrentPixelClock") == 688536000);
      assert(num_of(props, "IOFBCurrentPixelCount") == 2620*1460);
      assert(panel.edid.size() == 256 && panel.edid[126] == 1);
      const auto* bytes = reinterpret_cast<const uint8_t*>(panel.edid.data());
      assert(bytes[12] == 0x31+i);
      for (int block = 0; block < 2; ++block) {
        std::string request(0x90, 0);
        request[0] = i+1;
        request[8] = block;
        assert(!intel_display::attribute(0x986, request, request.size(), out));
        assert(!memcmp(out.data()+12, bytes+128*block, 128));
        uint8_t sum = 0;
        for (unsigned j=12; j<140; ++j) sum += out[j];
        assert(sum == 0);
      }
      assert(get(12) == 0x03171370 && get(17,1) == 3 && get(19,1) == 20);
      assert(get(20,3)+1 == 68854 && (get(23,1) & 0x80));
      assert(get(24,2)+1 == 2560 && get(32,2)+1 == 1440);
    }
    puts("OK dual 1440p180, full clock and both EDID blocks");
    return 0;
  }
  auto pipe = [&](unsigned key, unsigned selector, const std::vector<uint64_t>& in, std::string data) {
    std::vector<uint64_t> scalars(1);
    uint64_t written = 0;
    return intel_pipe::method(key, selector, in, data, scalars, out, 0,0,written,0,{});
  };
  auto submit = [&](unsigned head, uint32_t sequence, uint32_t surface) {
    unsigned key = 101 + head;
    assert(!pipe(key,4,{},{}));
    std::string data(0x118,0);
    memcpy(data.data()+0x10,&sequence,4);
    data[0x18] = 1;
    memcpy(data.data()+0x20,&surface,4);
    assert(!pipe(key,8,{},data));
  };
  auto finish = [&](unsigned head, uint32_t sequence) {
    std::string data(12,0);
    memcpy(data.data(),&sequence,4);
    uint32_t timeout = 500;
    memcpy(data.data()+8,&timeout,4);
    assert(!pipe(101 + head,9,{},data));
  };
  auto commit = [&](unsigned head, uint32_t sequence, uint32_t surface) {
    submit(head, sequence, surface);
    finish(head, sequence);
  };
  auto pixel = [](unsigned head) {
    hostlink::Picture frame;
    assert(hostlink::locks[head] && hostlink::locks[head](&frame,head));
    uint32_t p;
    memcpy(&p,frame.pixels,4);
    hostlink::unlocks[head]();
    return p;
  };
  for (unsigned i = 0; i < 1u + dual; ++i) {
    const auto& panel = intel_display::port(i);
    auto& n = g_nodes[panel.framebuffer];
    assert(n.parent == card && panel.width == 1920 && panel.height == 1080);
    assert(intel_display::index_of(n) == i && from_path(path_of(panel.framebuffer,"IOService")) == panel.framebuffer);
    assert(num_of(n.props, "IOFBCurrentPixelClock") == num_of(n.props,"IOFBCurrentPixelCount") * 72);
    assert(num_of(n.props, "IOFBDependentID") == g_nodes[fb].id);
    assert(num_of(n.props, "IOFBDependentIndex") == i && num_of(n.props,"IOAccelIndex") == i);
    const auto& monitor = g_nodes[g_nodes[n.children.at(0)].children.at(0)].props;
    assert(monitor.get("IODisplayEDID")->s == panel.edid && monitor.get("IODisplayEDIDOriginal")->s == panel.edid);
    assert(monitor.get("IODisplayPrefsKey")->s.find("/"+n.name+"/") != std::string::npos);
    assert(!attr(0x980, 0xdc, 0));
    assert(get(0, 8) == (dual ? 6u : 2u) && get(0x30) == 1u + dual);
    assert(get(0x3c + 8*i,8) == n.id);
    assert(!attr(0x986, 0x90, i+1));
    assert(get(24) == (dual ? 0x54555831u + i : 0));
    assert(num_of(monitor,"DisplaySerialNumber") == get(24));
    uint8_t sum = 0;
    for (size_t j=12; j<140; ++j) sum += out[j];
    assert(sum == 0 && get(12+54,2) == 16848);
    assert(!attr(0x711,0x196c,i,0x10) && get(12+0x1c+8) == 1080 && get(12+0x1c+12) == 1920);
    assert(!attr(0x925,12,i+1) && get(8) == 1);
    std::vector<uint64_t> scalar(1);
    out.resize(24);
    assert(!fb_method(n,5,{1},scalar,out));
    assert(get(0) == 1920 && get(4) == 1080 && get(8) == (72u << 16));
    assert(!fb_method(n,0,{1,32,32},scalar,out));
    auto& mem = g_framebuffers[i];
    assert(mem.vram_bytes >= 1920*1080*4 && mem.cursor == g_vbl_page[i].load());
    auto* bounds = reinterpret_cast<const int16_t*>(mem.cursor+48);
    assert(bounds[0] == 1920*i && bounds[1] == 1920*(i+1) && bounds[2] == 0 && bounds[3] == 1080);
    assert(*reinterpret_cast<uint64_t*>(mem.cursor+72) == 13888889);
    assert(!fb_method(n,19,{intel_display::kWindowServerActive,0x11+i},scalar,out));
    assert(!pipe(101+i,0,{i},{}));
    commit(i,1,i+1);
    assert(pixel(i) == 111*(i+1));
  }
  assert(pipe(103,0,{dual ? 2u : 1u},{}) == kIOReturnBadArgument);
  assert(shared.wsaa[0] == 0x11 && shared.wsaa[1] == (dual ? 0x12 : 0));
  for (unsigned head = 0; head < 1u + dual; ++head) {
    const auto seq = 2 + head;
    blocked_surface = head ? 3 : 1;
    submit(head, seq, blocked_surface.load());
    reading.acquire();
    uint64_t written = 0;
    const uint32_t port = 301 + head;
    std::vector<uint64_t> scalars;
    const uint64_t registration[] = {port, 42, 0};
    std::string bytes(reinterpret_cast<const char*>(registration), sizeof registration);
    assert(!intel_pipe::method(101 + head, 3, {}, bytes, scalars, out,
                               0, 0, written, port, {0,port,42}));
    if (dual) submit(1 - head, seq, head ? 1 : 3);
    vblank[head].acquire();
    if (dual) finish(1 - head, seq);
    resume_read.release();
    finish(head, seq);
  }
  puts("OK VBL callbacks and peer transactions during gated GPU reads");
  if (dual) {
    assert(g_framebuffers[0].cursor != g_framebuffers[1].cursor);
    assert(g_framebuffers[0].vram != g_framebuffers[1].vram);
    assert(pixel(0) == 111 && pixel(1) == 333);
    assert(iosurface::refs[1] == 1 && iosurface::refs[2] == 0 && iosurface::refs[3] == 1);
    std::vector<uint64_t> scalar(1);
    assert(!fb_method(g_nodes[intel_display::right.framebuffer],19,{intel_display::kWindowServerActive,0},scalar,out));
    assert(pixel(0) == 111 && pixel(1) == 0);
    assert(g_intel_scanout[0] && !g_intel_scanout[1]);
  }

  // Reopen the same key while the old generation holds its own surface.
  // Its late completion must neither retire the new transaction nor leak.
  blocked_surface = 2;
  submit(0, dual ? 4 : 3, 2);
  reading.acquire();
  intel_pipe::close(101);
  assert(!pipe(101,0,{0},{}));
  submit(0,1,1);
  resume_read.release();
  finish(0,1);
  assert(pixel(0) == 111 && iosurface::refs[2] == 0 && iosurface::refs[1] == 1);
  puts("OK in-flight pipe close, key reuse and balanced IOSurface ownership");

  assert(attr(0x986,0x90,2u+dual) == kIOReturnBadArgument);
  assert(attr(0x711,0x196c,1u+dual,0x10) == kIOReturnBadArgument);
  puts("OK independent framebuffers, cursor origins, WSAA transitions, VBL pages and display pipe transactions");
  puts(dual ? "OK independent EDIDs, AGDC, registry paths and 72 Hz modes" : "OK single-panel registry and AGDC");
  fflush(stdout);
  _exit(0);
}
