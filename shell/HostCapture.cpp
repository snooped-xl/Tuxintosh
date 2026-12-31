// SPDX-License-Identifier: GPL-3.0-or-later

#include "HostCapture.h"

#include <QApplication>
#include <QDebug>
#include <QWidget>
#include <QWindow>
#include <QtGui/qguiapplication_platform.h>
#include <xcb/xcb.h>

#include <cstdlib>
#include <memory>

namespace {

template <class T>
auto reply(T* value) {
  return std::unique_ptr<T, decltype(&std::free)>(value, &std::free);
}

xcb_connection_t* qtConnection() {
#if QT_CONFIG(xcb)
  if (qGuiApp && !QCoreApplication::closingDown()) {
    auto* app = qGuiApp->nativeInterface<QNativeInterface::QX11Application>();
    if (app) return app->connection();
  }
#endif
  return nullptr;
}

// Mutter reads this ClientMessage on the grabbing XID in src/x11/events.c.
// Its XWayland keyboard-grab protocol uses it to decide whether to inhibit
// shortcuts on that surface. No persistent WM or desktop settings change.
xcb_void_cookie_t mayGrabKeyboard(xcb_connection_t* connection, xcb_window_t window,
                                  xcb_window_t root, xcb_atom_t atom, bool allow) {
  xcb_client_message_event_t event{};
  event.response_type = XCB_CLIENT_MESSAGE;
  event.format = 32;
  event.window = window;
  event.type = atom;
  event.data.data32[0] = allow ? 1 : 0;
  event.data.data32[1] = XCB_CURRENT_TIME;
  constexpr uint32_t mask = XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY | XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT;
  return xcb_send_event_checked(connection, false, root, mask, reinterpret_cast<const char*>(&event));
}

void restore(xcb_connection_t* connection, xcb_window_t window, xcb_window_t root, xcb_atom_t atom) {
  // Never wait on the window manager before dropping the actual grabs.
  xcb_ungrab_keyboard(connection, XCB_CURRENT_TIME);
  xcb_ungrab_pointer(connection, XCB_CURRENT_TIME);
  if (atom) {
    const auto cookie = mayGrabKeyboard(connection, window, root, atom, false);
    std::free(xcb_request_check(connection, cookie));
  }
  xcb_flush(connection);
}

}  // namespace

HostCapture::~HostCapture() { end(); }

bool HostCapture::begin(QWidget* panel, bool confineToView) {
  if (!panel || !panel->isVisible() || !panel->isActiveWindow() || !panel->isEnabled()) return false;
  QWindow* top = panel->window()->windowHandle();
  auto* connection = qtConnection();
  if (!top || !connection || xcb_connection_has_error(connection)) return false;
  const auto window = static_cast<xcb_window_t>(top->winId());
  if (!window) return false;
  if (active()) {
    if (window == window_ && connection == connection_) return true;
    end();
  }
  // Do not replace the application's own menu, drag or modal grabs.
  if (QApplication::activePopupWidget() || QApplication::activeModalWidget() ||
      QWidget::keyboardGrabber() || QWidget::mouseGrabber()) return false;

  // Query the root for this particular screen. Use Qt's existing connection
  // for every request so its normal event dispatcher receives all input.
  static constexpr char name[] = "_XWAYLAND_MAY_GRAB_KEYBOARD";
  const auto focusRequest = xcb_get_input_focus(connection);
  const auto geometryRequest = xcb_get_geometry(connection, window);
  const auto atomRequest = xcb_intern_atom(connection, true, sizeof name - 1, name);
  const auto geometry = reply(xcb_get_geometry_reply(connection, geometryRequest, nullptr));
  const auto atom = reply(xcb_intern_atom_reply(connection, atomRequest, nullptr));
  // The active Qt widget can lag behind an external focus change. Never
  // claim another application's input when the deferred capture runs.
  const auto focus = reply(xcb_get_input_focus_reply(connection, focusRequest, nullptr));
  if (!focus || focus->focus != window) return false;
  if (!geometry || !atom || !geometry->width || !geometry->height) return false;

  // A core grab with owner_events=false sends motion, buttons and wheel
  // events to the Qt top-level, where Qt maps them to the panel. confine_to
  // constrains the pointer as well. A QWidget mouse grab alone does not.
  constexpr uint16_t events = XCB_EVENT_MASK_POINTER_MOTION | XCB_EVENT_MASK_BUTTON_MOTION |
                              XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE |
                              XCB_EVENT_MASK_ENTER_WINDOW | XCB_EVENT_MASK_LEAVE_WINDOW;
  // Without XI2 relative motion the physical pointer must be allowed to
  // cross the seam. Keep event ownership on the grabbing window.
  const xcb_window_t bounds = confineToView ? window : xcb_window_t(XCB_WINDOW_NONE);
  const auto mouseRequest = xcb_grab_pointer(connection, false, window, events, XCB_GRAB_MODE_ASYNC,
                                             XCB_GRAB_MODE_ASYNC, bounds, XCB_CURSOR_NONE, XCB_CURRENT_TIME);
  const auto mouse = reply(xcb_grab_pointer_reply(connection, mouseRequest, nullptr));
  if (!mouse || mouse->status != XCB_GRAB_STATUS_SUCCESS) {
    qWarning() << "Tuxintosh: pointer grab failed" << (mouse ? int(mouse->status) : -1);
    return false;
  }
  // The atom is already interned by Mutter. Ordinary X11 needs no message.
  if (atom->atom) {
    const auto request = mayGrabKeyboard(connection, window, geometry->root, atom->atom, true);
    const auto error = reply(xcb_request_check(connection, request));
    if (error) {
      xcb_ungrab_pointer(connection, XCB_CURRENT_TIME);
      xcb_flush(connection);
      qWarning() << "Tuxintosh: XWayland shortcut inhibition request failed" << int(error->error_code);
      return false;
    }
  }
  const auto keyRequest = xcb_grab_keyboard(connection, false, window, XCB_CURRENT_TIME,
                                             XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC);
  const auto keyboard = reply(xcb_grab_keyboard_reply(connection, keyRequest, nullptr));
  if (!keyboard || keyboard->status != XCB_GRAB_STATUS_SUCCESS) {
    // No keyboard grab is owned on failure. Release only the acquired pointer.
    xcb_ungrab_pointer(connection, XCB_CURRENT_TIME);
    if (atom->atom) {
      const auto reset = mayGrabKeyboard(connection, window, geometry->root, atom->atom, false);
      std::free(xcb_request_check(connection, reset));
    }
    xcb_flush(connection);
    qWarning() << "Tuxintosh: keyboard grab failed" << (keyboard ? int(keyboard->status) : -1);
    return false;
  }
  connection_ = connection;
  window_ = window;
  root_ = geometry->root;
  mayGrab_ = atom->atom;
  return true;
}

bool HostCapture::keyStillDown(std::uint32_t code) const {
  // Also used to consume the trailing release after ending the grab.
  auto* connection = qtConnection();
  if (!connection || code < 8 || code > 255) return false;
  const auto map = reply(xcb_query_keymap_reply(connection, xcb_query_keymap(connection), nullptr));
  return map && (map->keys[code >> 3] & (1u << (code & 7)));
}

void HostCapture::end() {
  if (!connection_) return;
  // Qt may already have torn its connection down during application exit.
  // In that case the X server releases the client's grabs automatically.
  if (connection_ == qtConnection() && !xcb_connection_has_error(connection_))
    restore(connection_, window_, root_, mayGrab_);
  connection_ = nullptr;
  window_ = root_ = mayGrab_ = 0;
}
