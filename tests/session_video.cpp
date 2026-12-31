// SPDX-License-Identifier: GPL-3.0-or-later
// Resolve the driver for both kernels without opening any Mac files.
#include "../kernel/realtime_video.h"
#include <cassert>
#include <cstdio>
#include <string>

int main() {
  using idroid::video::packageVideoPath;
  char one[128] = "/test/metal/kernel/ikernel";
  char two[128] = "/test/metal/kernel/ikernel-dual";
  char unknown[128] = "/test/metal/kernel/ikernel-other";
  char small[] = "/test/kernel/ikernel";
  assert(packageVideoPath(one, sizeof one));
  assert(packageVideoPath(two, sizeof two));
  assert(!strcmp(one, "/test/metal/driver/TuxRealtimeVideo.dylib"));
  assert(!strcmp(two, one));
  assert(!packageVideoPath(unknown, sizeof unknown));
  assert(!packageVideoPath(small, sizeof small));
  using idroid::video::Driver;
  using idroid::video::driverFor;
  assert(driverFor("/Applications/Minecraft.app/Contents/MacOS/launcher") == Driver::launcherGL);
  assert(driverFor("/Applications/Other.app/Contents/MacOS/launcher") == Driver::none);
  assert(driverFor("/Applications/Minecraft.app/Contents/MacOS/launcher-Helper") == Driver::none);
  using idroid::video::MediaLink;
  using idroid::video::mediaLink;
  const char* client = "/Applications/Unrelated.app/Contents/MacOS/Encoder";
  const char* renderer[] = {client, "--type=renderer"};
  const char* other[] = {client, "--type=renderer-other"};
  const char* dynamic[] = {"TUX_REALTIME_VIDEO=1", nullptr};
  const char* disabled[] = {"TUX_REALTIME_VIDEO=0", nullptr};
  assert(driverFor(client) == Driver::none);
  assert(driverFor(client, MediaLink::none, 2, renderer) == Driver::none);
  assert(driverFor(client, MediaLink::browser, 2, other) == Driver::none);
  assert(driverFor(client, MediaLink::browser, 2, renderer) == Driver::realtime);
  assert(driverFor(client, MediaLink::direct) == Driver::realtime);
  assert(driverFor(client, MediaLink::direct, 0, nullptr, disabled) == Driver::none);
  assert(driverFor(client, MediaLink::none, 0, nullptr, dynamic) == Driver::realtime);
  assert(driverFor("/tmp/Discord Helper (Renderer)") == Driver::none);
  const char* nested = "/Applications/Host.app/Contents/Frameworks/A.app/Contents/MacOS/Renderer";
  const char* lazy[] = {nested, "--renderer-client-id=15", "--type=renderer"};
  assert(driverFor(nested, MediaLink::none, 3, lazy) == Driver::realtime);
  assert(driverFor(client, MediaLink::none, 3, lazy) == Driver::none);
  lazy[1] = "--renderer-client-id=";
  assert(driverFor(nested, MediaLink::none, 3, lazy) == Driver::none);
  lazy[1] = "--renderer-client-id=1x";
  assert(driverFor(nested, MediaLink::none, 3, lazy) == Driver::none);
  uint8_t bytes[192] = {};
  bytes[8] = 24;
  for (const char* name : {"/System/Library/Frameworks/VideoToolbox.framework/Versions/A/VideoToolbox",
                           "/System/Library/Frameworks/ScreenCaptureKit.framework/Versions/A/ScreenCaptureKit",
                           "@rpath/LiveKitWebRTC.framework/LiveKitWebRTC", "@rpath/WebRTC.framework/WebRTC"}) {
    strcpy(reinterpret_cast<char*>(bytes+24), name);
    assert(mediaLink(0xc, bytes, sizeof bytes) == MediaLink::direct);
    assert(mediaLink(0x80000018, bytes, sizeof bytes) == MediaLink::direct);
    assert(mediaLink(0xc, bytes, 24+strlen(name)) == MediaLink::none);
    assert(mediaLink(0xd, bytes, sizeof bytes) == MediaLink::none);
  }
  strcpy(reinterpret_cast<char*>(bytes+24), "@rpath/Electron Framework.framework/Electron Framework");
  assert(mediaLink(0xc, bytes, sizeof bytes) == MediaLink::browser);
  strcpy(reinterpret_cast<char*>(bytes+24), "@rpath/VideoToolboxHelper");
  assert(mediaLink(0xc, bytes, sizeof bytes) == MediaLink::none);
  bytes[8] = 255;
  assert(mediaLink(0xc, bytes, sizeof bytes) == MediaLink::none);
  assert(mediaLink(0xc, bytes, 20) == MediaLink::none);
  char gl[128] = "/test/metal/kernel/ikernel-dual";
  assert(packageVideoPath(gl, sizeof gl, Driver::launcherGL));
  assert(!strcmp(gl, "/test/metal/driver/TuxLauncherGL.dylib"));
  assert(!packageVideoPath(unknown, sizeof unknown, Driver::none));
  puts("PASS single and dual video driver lookup, media dependency selection, unknown names and short buffers");
}
