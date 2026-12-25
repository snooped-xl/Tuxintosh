// SPDX-License-Identifier: GPL-3.0-or-later
// Intel macOS guest regression for plain kqueue teardown and slot reuse.
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/event.h>
#include <unistd.h>

#define REQUIRE(e) do { if (!(e)) { dprintf(2, "ERROR line %d %s errno %d\n", \
      __LINE__, #e, errno); _exit(2); } } while (0)

struct sleeper {
  int q, result, error;
  uintptr_t received;
};

static void* wait_for_event(void* arg) {
  struct sleeper* s = arg;
  struct timespec limit = {0, 500000000};
  struct kevent marker, out;
  EV_SET(&marker, 71, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, NULL);
  s->result = kevent(s->q, &marker, 1, &out, 1, &limit);
  s->error = errno;
  s->received = s->result == 1 ? out.ident : 0;
  return NULL;
}

// Delete the marker only after the waiting call added it. This puts the
// close after the thread looked up its queue, without a timing assumption.
static void wait_for_marker(int q) {
  struct kevent change, receipt;
  EV_SET(&change, 71, EVFILT_USER, EV_DELETE | EV_RECEIPT, 0, 0, NULL);
  for (int i = 0; i < 500; ++i) {
    REQUIRE(kevent(q, &change, 1, &receipt, 1, NULL) == 1 && (receipt.flags & EV_ERROR));
    if (receipt.data == 0) return;
    REQUIRE(receipt.data == ENOENT);
    usleep(100);
  }
  REQUIRE(0);
}

static void trigger(int q, uintptr_t id) {
  struct kevent evt;
  EV_SET(&evt, id, EVFILT_USER, EV_ADD | EV_CLEAR, NOTE_TRIGGER, 0, NULL);
  REQUIRE(kevent(q, &evt, 1, NULL, 0, NULL) == 0);
}

static void received(int q, uintptr_t id) {
  struct kevent evt;
  struct timespec zero = {0, 0};
  REQUIRE(kevent(q, NULL, 0, &evt, 1, &zero) == 1);
  REQUIRE(evt.filter == EVFILT_USER && evt.ident == id && !(evt.flags & EV_ERROR));
}

static int concurrent(int keep_alias) {
  pthread_t thread;
  struct sleeper s = {.q = kqueue()};
  REQUIRE(s.q >= 0);
  int alias = keep_alias ? dup(s.q) : -1;
  REQUIRE(!keep_alias || alias >= 0);
  REQUIRE(pthread_create(&thread, NULL, wait_for_event, &s) == 0);
  wait_for_marker(s.q);
  REQUIRE(close(s.q) == 0);
  int other = kqueue();
  REQUIRE(other >= 0);
  trigger(other, 73);
  if (keep_alias) trigger(alias, 72);
  REQUIRE(pthread_join(thread, NULL) == 0);
  int ok = keep_alias ? s.result == 1 && s.received == 72 : s.result == -1 && s.error == EBADF;
  if (!ok) dprintf(2, "FAIL alias %d, waiter result %d errno %d id %llu\n",
                   keep_alias, s.result, s.error, (unsigned long long)s.received);
  received(other, 73);
  REQUIRE(close(other) == 0);
  if (keep_alias) REQUIRE(close(alias) == 0);
  return ok;
}

// A hook notification may still be in transit as the old queue closes.
// Verify the next registration is live and a replacement USER note is idle.
static void mach_port_reuse(void) {
  struct timespec limit = {0, 300000000}, zero = {0, 0};
  for (int i = 0; i < 64; ++i) {
    int q = kqueue();
    mach_port_t name;
    REQUIRE(q >= 0);
    REQUIRE(mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &name) == KERN_SUCCESS);
    struct kevent note, out;
    EV_SET(&note, name, EVFILT_MACHPORT, EV_ADD | EV_CLEAR, 0, 0, NULL);
    REQUIRE(kevent(q, &note, 1, NULL, 0, NULL) == 0);
    mach_msg_header_t msg = {
        .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0),
        .msgh_size = sizeof(msg), .msgh_remote_port = name, .msgh_id = 501};
    REQUIRE(mach_msg(&msg, MACH_SEND_MSG, sizeof(msg), 0, MACH_PORT_NULL, 0, MACH_PORT_NULL) == MACH_MSG_SUCCESS);
    if (i % 2) {
      REQUIRE(kevent(q, NULL, 0, &out, 1, &limit) == 1);
      REQUIRE(out.filter == EVFILT_MACHPORT && out.ident == name && out.data == name);
    }
    REQUIRE(close(q) == 0);
    q = kqueue();
    REQUIRE(q >= 0);
    EV_SET(&note, 301, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, NULL);
    REQUIRE(kevent(q, &note, 1, NULL, 0, NULL) == 0);
    REQUIRE(mach_port_mod_refs(mach_task_self(), name, MACH_PORT_RIGHT_RECEIVE, -1) == KERN_SUCCESS);
    REQUIRE(kevent(q, NULL, 0, &out, 1, &zero) == 0);
    REQUIRE(close(q) == 0);
  }
  dprintf(2, "PASS 64 Mach port queue replacements with pending and delivered events\n");
}

int main(void) {
  mach_port_reuse();
  int ok = concurrent(1);
  ok &= concurrent(0);
  if (ok) dprintf(2, "PASS alias preserves blocked reader, final close wakes it, replacement stays isolated\n");
  int dir = open("/tmp", O_EVTONLY | O_DIRECTORY);
  int permanent = kqueue();
  REQUIRE(dir >= 0 && permanent >= 0);
  struct kevent change, out;
  EV_SET(&change, dir, EVFILT_VNODE, EV_ADD | EV_CLEAR, NOTE_RENAME, 0, NULL);
  REQUIRE(kevent(permanent, &change, 1, NULL, 0, NULL) == 0);
  const struct timespec zero = {0, 0};
  for (int i = 0; i < 10000; ++i) {
    int q = kqueue();
    if (q < 0) {
      dprintf(2, "FAIL queue exhaustion after %d creates, errno %d\n", i, errno);
      return 1;
    }
    REQUIRE(kevent(q, NULL, 0, &out, 1, &zero) == 0);
    // Leave live user, vnode and timer knotes on every retired queue.
    struct kevent list[3];
    list[0] = change;
    EV_SET(&list[1], 77, EVFILT_USER, EV_ADD | EV_CLEAR, NOTE_TRIGGER, 0, NULL);
    EV_SET(&list[2], 78, EVFILT_TIMER, EV_ADD | EV_CLEAR, 0, 60000, NULL);
    REQUIRE(kevent(q, list, 3, NULL, 0, NULL) == 0);
    if (!(i % 7)) {
      int alias = dup(q);
      REQUIRE(alias >= 0 && close(q) == 0);
      received(alias, 77);
      q = alias;
    }
    if (!(i % 5)) REQUIRE(dup2(dir, q) == q);
    REQUIRE(close(q) == 0);
  }
  trigger(permanent, 79);
  received(permanent, 79);
  REQUIRE(close(dir) == 0 && close(permanent) == 0);
  dprintf(2, "PASS 10000 create and close cycles with pending knotes, dup, dup2 and another live queue\n");
  return !ok;
}
