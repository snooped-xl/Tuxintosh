// SPDX-License-Identifier: GPL-3.0-or-later
// The guest sockets use the Linux network. configd needs a service on en0 for
// mDNSResponder to resolve names. The kernel writes the boot snapshot in
// kernel/arch/x86_64/hostnet.cpp. If the launcher also provides host-links
// (scripts/host-connectivity.py), refresh that service as the host moves between
// networks. Linux owns the radios; never claim en0 is a CoreWLAN device.
//
// configd permits only root or an entitled client to set values. The optional
// monitor is separate from the user's AppKit process. All calls below use public
// CoreFoundation and SystemConfiguration interfaces, without Apple headers.
#include "network.h"
typedef unsigned long usize;
typedef long isize;

extern void* dlopen(const char*, int);
extern void* dlsym(void*, const char*);
extern int open(const char*, int, ...);
extern isize read(int, void*, usize);
extern int close(int);
extern int dprintf(int, const char*, ...);
extern int getppid(void);
extern void* memcpy(void*, const void*, usize);
extern long time(long*);
extern int inet_pton(int, const char*, void*);
extern int strcmp(const char*, const char*);
extern int memcmp(const void*, const void*, usize);
extern void CFRelease(const void*);

#define DIRECTORY "/Library/Application Support/Apfelkern/"
enum { kUTF8 = 0x08000100, kMostServers = 4 };

struct network {
  char address[16], mask[16], router[16], servers[kMostServers][16];
  int count;
  int online;  // -1 means transiently unknown, 0 means no IPv4 route.
};
struct snapshot {
  struct network net;
  struct host_radios radios;
};

static int value_of(const char* line, const char* key, char* out, usize cap) {
  while (*key && *line == *key) ++line, ++key;
  if (*key || *line != ' ') return 0;
  ++line;
  usize n = 0;
  while (line[n] && line[n] != '\n' && n + 1 < cap) out[n] = line[n], ++n;
  out[n] = 0;
  return n > 0 && (!line[n] || line[n] == '\n');
}

static long number(const char* text, long limit) {
  long value = 0;
  if (!*text) return -1;
  for (; *text; ++text) {
    if (*text < '0' || *text > '9') return -1;
    value = value * 10 + (*text - '0');
    if (value > limit) return -1;
  }
  return value;
}

static int known(const char* text, const char* const* choices) {
  while (*choices) if (!strcmp(text, *choices++)) return 1;
  return 0;
}

static int valid_ip(const char* text) {
  unsigned address;
  return inet_pton(2, text, &address) == 1;  // Darwin AF_INET
}

static int read_snapshot(struct snapshot* out, int live) {
  char text[1024];
  // Darwin O_NONBLOCK | O_NOFOLLOW. Do not block on an unexpected named pipe.
  int fd = open(live ? DIRECTORY "host-links" : DIRECTORY "host-network", 0x104);
  if (fd < 0) return 0;
  isize size = read(fd, text, sizeof text - 1);
  close(fd);
  if (size <= 0 || size >= (isize)sizeof text - 1 || text[size - 1] != '\n') return 0;
  text[size] = 0;
  *out = (struct snapshot){0};
  struct network* net = &out->net;
  struct host_radios* r = &out->radios;
  r->connected = r->strength = -1;
  long updated = -1;
  for (const char* line = text; *line;) {
    char digits[16];
    if (value_of(line, "updated", digits, sizeof digits)) updated = number(digits, 9999999999L);
    if (value_of(line, "strength", digits, sizeof digits)) r->strength = (int)number(digits, 100);
    if (value_of(line, "connected", digits, sizeof digits)) r->connected = (int)number(digits, 65535);
    value_of(line, "wifi", r->wifi, sizeof r->wifi);
    value_of(line, "bluetooth", r->bluetooth, sizeof r->bluetooth);
    value_of(line, "route", r->route, sizeof r->route);
    value_of(line, "address", net->address, sizeof net->address);
    value_of(line, "mask", net->mask, sizeof net->mask);
    value_of(line, "router", net->router, sizeof net->router);
    if (net->count < kMostServers && value_of(line, "nameserver", net->servers[net->count], 16)) ++net->count;
    while (*line && *line != '\n') ++line;
    if (*line) ++line;
  }
  if (live) {
    const char* const wifi[] = {"connected", "connecting", "disconnected", "hotspot", "off", "unavailable", "unknown", 0};
    const char* const bt[] = {"on", "off", "unavailable", "unknown", 0};
    const char* const route[] = {"wifi", "ethernet", "tunnel", "other", "none", "unknown", 0};
    long now = time(0);
    if (updated < now - 22 || updated > now + 5 || !known(r->wifi, wifi) ||
        !known(r->bluetooth, bt) || !known(r->route, route)) return 0;
    if (!strcmp(r->route, "none") || !strcmp(r->route, "unknown")) {
      net->online = !strcmp(r->route, "none") ? 0 : -1;
      return 1;
    }
  }
  if (!valid_ip(net->address) || !valid_ip(net->mask) || (net->router[0] && !valid_ip(net->router))) return 0;
  for (int i = 0; i < net->count; ++i) if (!valid_ip(net->servers[i])) return 0;
  net->online = 1;
  return 1;
}

int network_status(struct host_radios* out) {
  struct snapshot state;
  if (!read_snapshot(&state, 1)) return 0;
  *out = state.radios;
  return 1;
}

int network_print(void) {
  struct host_radios r;
  if (!network_status(&r)) {
    dprintf(1, "Linux connection status unavailable\n");
    return 1;
  }
  dprintf(1, "Linux IPv4 route: %s\nWi-Fi: %s\n", r.route, r.wifi);
  if (r.strength >= 0) dprintf(1, "Wi-Fi strength: %d%%\n", r.strength);
  dprintf(1, "Bluetooth: %s\n", r.bluetooth);
  if (r.connected >= 0) dprintf(1, "Bluetooth devices connected: %d\n", r.connected);
  return 0;
}

static void* (*string_create)(void*, const char*, unsigned);
static void* (*number_create)(void*, long, const void*);
static void* (*array_create)(void*, const void**, long, const void*);
static void* (*dictionary_create)(void*, const void**, const void**, long, const void*, const void*);
static void* (*store_create)(void*, void*, void*, void*);
static unsigned char (*store_set)(void*, void*, void*, void*);
static int (*sc_error)(void);
static const void *array_callbacks, *key_callbacks, *value_callbacks, *true_value, *false_value;

static int load_frameworks(void) {
  static int ready;
  if (ready) return 1;
  void* cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation", 1);
  void* sc = dlopen("/System/Library/Frameworks/SystemConfiguration.framework/Versions/A/SystemConfiguration", 1);
  if (!cf || !sc) return 0;
  string_create = dlsym(cf, "CFStringCreateWithCString");
  number_create = dlsym(cf, "CFNumberCreate");
  array_create = dlsym(cf, "CFArrayCreate");
  dictionary_create = dlsym(cf, "CFDictionaryCreate");
  array_callbacks = dlsym(cf, "kCFTypeArrayCallBacks");
  key_callbacks = dlsym(cf, "kCFTypeDictionaryKeyCallBacks");
  value_callbacks = dlsym(cf, "kCFTypeDictionaryValueCallBacks");
  const void** t = dlsym(cf, "kCFBooleanTrue");
  const void** f = dlsym(cf, "kCFBooleanFalse");
  if (t && f) true_value = *t, false_value = *f;
  store_create = dlsym(sc, "SCDynamicStoreCreate");
  store_set = dlsym(sc, "SCDynamicStoreSetMultiple");
  sc_error = dlsym(sc, "SCError");
  ready = string_create && number_create && array_create && dictionary_create && array_callbacks &&
          key_callbacks && value_callbacks && store_create && store_set && true_value && false_value;
  return ready;
}

// A single publication creates at most 48 temporary CF objects. Collections
// retain their members; release each Create result once in reverse order.
static void* temporary[64];
static int used;
static void* keep(void* object) {
  if (object) temporary[used++] = object;
  return object;
}
static void* string(const char* text) { return keep(string_create(0, text, kUTF8)); }
static void* integer(int n) { return keep(number_create(0, 3, &n)); }  // kCFNumberSInt32Type
static void* array(const void** values, long count) {
  return keep(array_create(0, values, count, array_callbacks));
}
static void* dictionary(const void** keys, const void** values, long count) {
  return keep(dictionary_create(0, keys, values, count, key_callbacks, value_callbacks));
}

static int publish(const struct network* net, const struct host_radios* radios, int live, int expired) {
  if (!load_frameworks()) return 0;
  const void* keys[4], *values[4], *remove[3];
  int count = 0, removed = 0;
  if (net && net->online >= 0) {
    const void* ipv4_key = string("State:/Network/Service/dev.apfelkern.en0/IPv4");
    const void* dns_key = string("State:/Network/Service/dev.apfelkern.en0/DNS");
    if (net->online) {
      const void* addr = string(net->address);
      const void* mask = string(net->mask);
      // Both snapshot producers require a successful Linux route lookup.
      // A direct route has no gateway. IPMonitor's point-to-point form
      // (configd, Plugins/IPMonitor/ip_plugin.c, utun0) uses the interface
      // address as both Router and DestAddresses and omits SubnetMasks.
      // A /32 mask here would turn that address into a gateway. The actual
      // BSD interface mask and Linux routing table remain unchanged.
      int direct = !net->router[0] || !strcmp(net->router, net->address);
      int point = direct && !strcmp(net->mask, "255.255.255.255");
      const void* k[] = {string("Addresses"), string(point ? "DestAddresses" : "SubnetMasks"),
                         string("InterfaceName"), string("Router")};
      const void* v[] = {array(&addr, 1), array(point ? &addr : &mask, 1), string("en0"),
                         direct ? addr : string(net->router)};
      keys[count] = ipv4_key;
      values[count++] = dictionary(k, v, 4);
    } else {
      remove[removed++] = ipv4_key;
    }
    if (net->online && net->count) {
      const void* servers[kMostServers];
      for (int i = 0; i < net->count; ++i) servers[i] = string(net->servers[i]);
      const void* k = string("ServerAddresses");
      const void* v = array(servers, net->count);
      keys[count] = dns_key;
      values[count++] = dictionary(&k, &v, 1);
    } else if (live) {
      remove[removed++] = dns_key;
    }
    if (live) {
      const void* k = string("Active");
      const void* v = net->online ? true_value : false_value;
      keys[count] = string("State:/Network/Interface/en0/Link");
      values[count++] = dictionary(&k, &v, 1);
    }
  }
  if (radios) {
    const void* k[5] = {string("WiFi"), string("Bluetooth"), string("IPv4Route")};
    const void* v[5] = {string(radios->wifi), string(radios->bluetooth), string(radios->route)};
    int n = 3;
    if (radios->strength >= 0) k[n] = string("WiFiStrength"), v[n++] = integer(radios->strength);
    if (radios->connected >= 0) k[n] = string("BluetoothConnected"), v[n++] = integer(radios->connected);
    keys[count] = string("State:/Apfelkern/HostRadios");
    values[count++] = dictionary(k, v, n);
  } else if (expired) {
    remove[removed++] = string("State:/Apfelkern/HostRadios");
  }
  void* set = count ? dictionary(keys, values, count) : 0;
  void* drop = removed ? array(remove, removed) : 0;
  void* store = keep(store_create(0, string("dev.apfelkern.session"), 0, 0));
  int ok = store && store_set(store, set, drop, 0);
  if (!ok) dprintf(2, "apfelkern-session: network: configd update failed (error %d)\n", sc_error ? sc_error() : -1);
  while (used) CFRelease(temporary[--used]);
  return ok;
}

static int use_stub(const struct network* net) {
  return net->online > 0 && net->count == 1 && !strcmp(net->servers[0], "127.0.0.53");
}

int network_publish(void) {
  struct snapshot state;
  int live = read_snapshot(&state, 1);
  if ((!live || state.net.online < 0) && !read_snapshot(&state, 0)) return live;
  if (publish(&state.net, 0, 0, 0) && state.net.online > 0)
    dprintf(2, "apfelkern-session: network: en0 has the address of the host and %d DNS servers\n", state.net.count);
  return live ? kLiveHost : (use_stub(&state.net) ? kBootStub : 0);
}

int network_monitor(int boot_only) {
  struct snapshot last = {0}, current;
  struct network upstream = {0};
  int fresh = 0, have_net = 0, relaying = 0;
  int parent = getppid();
  dprintf(2, "apfelkern-session: network: monitoring Linux connections\n");
  while (getppid() == parent && parent > 1) {
    int live = read_snapshot(&current, 1);
    if (live) boot_only = 0;
    if (live || (boot_only && read_snapshot(&current, 0))) {
      // Keep the real upstream snapshot so that a stopped helper cannot
      // leave configd pointing at a private socket that is no longer open.
      int proxy = relaying;
      if (current.net.online >= 0) {
        upstream = current.net;
        proxy = dns_proxy_enable(use_stub(&upstream));
        if (proxy) memcpy(current.net.servers[0], "127.0.0.1", sizeof "127.0.0.1");
      }
      int changed = current.net.online >= 0 && (!have_net || memcmp(&current.net, &last.net, sizeof last.net));
      int radios = live && (!fresh || memcmp(&current.radios, &last.radios, sizeof last.radios));
      if ((changed || radios) && publish(changed ? &current.net : 0, radios ? &current.radios : 0, 1, 0)) {
        if (changed) {
          last.net = current.net;
          have_net = 1;
          relaying = proxy;
          dprintf(2, "apfelkern-session: network: Linux IPv4 route %s, %d DNS servers%s\n",
                  live ? current.radios.route : "boot", current.net.count, proxy ? " (private relay)" : "");
        }
        last.radios = current.radios;
        fresh = live;
      }
    } else if (fresh || have_net) {
      if (publish(relaying ? &upstream : 0, 0, 1, fresh)) {
        dns_proxy_enable(0);
        fresh = have_net = relaying = 0;
      }
    }
    dns_proxy_wait();
  }
  dns_proxy_enable(0);
  return 0;
}
