// SPDX-License-Identifier: GPL-3.0-or-later
// macOS guest test: kernel and ordinary messages on the same receive right.
#include <mach/mach.h>
#include <mach/notify.h>
#include <assert.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>

static mach_port_t receive_port(void) {
  mach_port_t port = MACH_PORT_NULL;
  assert(mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port) == KERN_SUCCESS);
  assert(mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND) == KERN_SUCCESS);
  return port;
}

static void check(mach_port_t port, int kernel) {
  union {
    mach_msg_header_t head;
    unsigned char bytes[512];
  } msg = {0};
  int flags = MACH_RCV_MSG | MACH_RCV_TIMEOUT | MACH_RCV_TRAILER_TYPE(MACH_MSG_TRAILER_FORMAT_0) |
              MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_AUDIT);
  assert(mach_msg(&msg.head, flags, 0, sizeof(msg), port, 2500, MACH_PORT_NULL) == KERN_SUCCESS);
  assert(msg.head.msgh_id == MACH_NOTIFY_DEAD_NAME);
  mach_msg_audit_trailer_t t;
  memcpy(&t, msg.bytes + round_msg(msg.head.msgh_size), sizeof(t));
  security_token_t ksec = KERNEL_SECURITY_TOKEN_VALUE;
  audit_token_t kaudit = KERNEL_AUDIT_TOKEN_VALUE;
  assert(t.msgh_trailer_size >= sizeof(t));
  if (kernel) {
    assert(!memcmp(&t.msgh_audit, &kaudit, sizeof kaudit));
    assert(!memcmp(&t.msgh_sender, &ksec, sizeof ksec));
  } else {
    assert(memcmp(&t.msgh_audit, &kaudit, sizeof kaudit));
    assert(t.msgh_audit.val[5] == (uint32_t)getpid());
    assert(t.msgh_sender.val[0] == geteuid() && t.msgh_sender.val[1] == getegid());
  }
}

int main(void) {
  mach_port_t port = receive_port(), watch = receive_port(), prev = MACH_PORT_NULL;
  mach_msg_header_t msg = {0};
  msg.msgh_id = MACH_NOTIFY_DEAD_NAME;
  msg.msgh_remote_port = port;
  msg.msgh_size = sizeof msg;
  msg.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
  assert(mach_msg(&msg, MACH_SEND_MSG, sizeof msg, 0, 0, 0, 0) == KERN_SUCCESS);
  check(port, 0);
  assert(mach_port_request_notification(mach_task_self(), watch, MACH_NOTIFY_DEAD_NAME, 0,
    port, MACH_MSG_TYPE_MAKE_SEND_ONCE, &prev) == KERN_SUCCESS);
  assert(mach_port_mod_refs(mach_task_self(), watch, MACH_PORT_RIGHT_RECEIVE, -1) == KERN_SUCCESS);
  check(port, 1);
  puts("Mach notification credentials OK");
  return 0;
}
