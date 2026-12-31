// SPDX-License-Identifier: GPL-3.0-or-later

// The panel link: the messages between ikernel and the program that shows the screen.
// The protocol is iDroid's and is documented in iDroid's kernel/hostlink.h. Tuxintosh adds
// 'IDPR' for the mouse and 'IDBX' for optional updates in the Intel framebuffer's pixel format.
//
// The optional Linux shared-snapshot extension, including negotiation and
// acknowledgement, is documented in panel_shared.h.
//
// A TCP socket on the loopback interface (default port 27042). All values little-endian.
// Server (ikernel) to client, 16-byte headers:
//   'IDFB' width height sequence, then width * height * 4 bytes of RGBA
//   'IDPW' on refresh-rate capability (0 or 'IDBX'). The rate is the guest display's
//     timing in Hz. Unchanged frames are not sent. A rate of zero means unspecified.
//   'IDBX' screen-width screen-height sequence, then four u32 values x, y, width, height
//     and width * height * 4 tightly packed BGRX bytes, top row first. Ignore X. The first
//     update and each new screen size cover the whole screen. 'IDFB' may still be in flight.
//   'BGR2' and 'FRM2' are the same packets as 'IDBX' and 'IDFB', respectively,
//     for a second independent display on the right. Power and timing are shared.
//   'IDSR' sensor interval 0
//   'IDRM' 1 features 0 (relative mouse version 1, feature bit 0 accepts host-tracked pixels)
// Client to server, 20 bytes each:
//   'IDTC' finger phase(0 down, 1 move, 2 up, 3 cancel) f32 x, f32 y (0..1, origin top left)
//   'IDKY' HID usage page, usage, down, 0
//   'IDCR' f32 vertical turn, f32 horizontal turn (zero for older clients), then zeros
//   'IDPR' f32 x, f32 y (0..1, origin top left), buttons down (1 left, 2 right, 4 middle), 0
//   'IDBX' 0 'IDRM' 0 0 (query mouse support on an IDBX server, old servers ignore it)
//   'IDRM' f32 dx, f32 dy (positive right and down), buttons down, flags
//     Flags 0 gives raw counts. Bit 0 marks host-tracked guest pixels and suppresses
//     a second acceleration curve. Set it only if the server advertised support.
//     Send only after the server replies. Buttons match 'IDPR'. A zero delta is valid.
//   'IDBX' 1 0 0 0 (only after the server advertises 'IDBX', for this connection only)
//   'IDBX' 1 'BGR2' 0 0 also accepts second-display updates. The shell uses
//     IDPR on the primary and IDRM in guest pixels to cross between displays.
//
// Plain C, so the shell and the kernel both include it.
#pragma once
#include <stdint.h>

enum {
  kPanelDefaultPort = 27042,
  kPanelFrame = 0x42464449,   // 'IDFB'
  kPanelBgrx = 0x58424449,    // 'IDBX'
  kPanelBgrx2 = 0x32524742,   // 'BGR2'
  kPanelFrame2 = 0x324D5246,  // 'FRM2'
  kPanelPower = 0x57504449,   // 'IDPW'
  kPanelSensor = 0x52534449,  // 'IDSR'
  kPanelTouch = 0x43544449,   // 'IDTC'
  kPanelKey = 0x594B4449,     // 'IDKY'
  kPanelWheel = 0x52434449,   // 'IDCR'
  kPanelPointer = 0x52504449, // 'IDPR'
  kPanelRelative = 0x4D524449, // 'IDRM'
  kPanelMotion = 0x4D444449,  // 'IDDM' (48 bytes, client to server)
};

enum { kPanelServerHeader = 16, kPanelClientMessage = 20, kPanelMotionMessage = 48 };
// The same range as ikernel --refresh. Older RGBA clients keep their 30 fps limit.
enum { kPanelMinHz = 10, kPanelDefaultHz = 60, kPanelMaxHz = 300, kPanelLegacyFps = 30 };
enum { kTouchDown = 0, kTouchMove = 1, kTouchUp = 2, kTouchCancel = 3 };
enum { kPointerLeft = 1, kPointerRight = 2, kPointerMiddle = 4 };
