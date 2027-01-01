// SPDX-License-Identifier: GPL-3.0-or-later
// Isolated guest only. Local socket pairs must expose real Darwin
// SOL_SOCKET options, while inert PF_SYSTEM control sockets stay advisory.
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int fail(const char* label, const char* option) {
  fprintf(stderr, "FAIL %s %s: %s\n", label, option, strerror(errno));
  return 1;
}

static int check_buffer_options(int fd, const char* label) {
  const int options[] = {SO_SNDBUF, SO_RCVBUF};
  const char* names[] = {"SO_SNDBUF", "SO_RCVBUF"};
  int errors = 0;
  for (unsigned i = 0; i < sizeof options / sizeof options[0]; ++i) {
    int value = -1;
    socklen_t length = sizeof value;
    if (getsockopt(fd, SOL_SOCKET, options[i], &value, &length) != 0) {
      errors += fail(label, names[i]);
      continue;
    }
    if (length != sizeof value || value <= 0) {
      fprintf(stderr, "FAIL %s %s: initial length=%u value=%d\n", label, names[i],
              (unsigned)length, value);
      errors = 1;
    }
    const int wanted = 64 * 1024;
    if (setsockopt(fd, SOL_SOCKET, options[i], &wanted, sizeof wanted) != 0) {
      errors += fail(label, names[i]);
      continue;
    }
    value = -1;
    length = sizeof value;
    if (getsockopt(fd, SOL_SOCKET, options[i], &value, &length) != 0) {
      errors += fail(label, names[i]);
    } else if (length != sizeof value || value <= 0) {
      fprintf(stderr, "FAIL %s %s: updated length=%u value=%d\n", label, names[i],
              (unsigned)length, value);
      errors = 1;
    }
  }
  return errors;
}

static int check_pair(int type, const char* label) {
  int pair[2] = {-1, -1};
  if (socketpair(AF_UNIX, type, 0, pair) != 0) {
    fprintf(stderr, "FAIL socketpair %s: %s\n", label, strerror(errno));
    return 1;
  }
  int errors = check_buffer_options(pair[0], label);
  errors += check_buffer_options(pair[1], label);
  const char sent = 'x';
  char received = 0;
  if (write(pair[0], &sent, 1) != 1 || read(pair[1], &received, 1) != 1 ||
      received != sent) {
    fprintf(stderr, "FAIL %s data transfer: %s\n", label, strerror(errno));
    errors = 1;
  }
  close(pair[0]);
  close(pair[1]);
  return errors;
}

static int check_inert_control(void) {
  const int fd = socket(PF_SYSTEM, SOCK_DGRAM, 2 /* SYSPROTO_CONTROL */);
  if (fd < 0) {
    fprintf(stderr, "FAIL PF_SYSTEM control: %s\n", strerror(errno));
    return 1;
  }
  const int options[] = {SO_SNDBUF, SO_RCVBUF};
  const char* names[] = {"SO_SNDBUF", "SO_RCVBUF"};
  int errors = 0;
  for (unsigned i = 0; i < sizeof options / sizeof options[0]; ++i) {
    int value = 0x5a5a5a5a;
    socklen_t length = sizeof value;
    if (getsockopt(fd, SOL_SOCKET, options[i], &value, &length) != 0) {
      errors += fail("inert control", names[i]);
    } else if (value != 0) {
      fprintf(stderr, "FAIL inert control %s: value=%d\n", names[i], value);
      errors = 1;
    }
    const int wanted = 64 * 1024;
    if (setsockopt(fd, SOL_SOCKET, options[i], &wanted, sizeof wanted) != 0) {
      errors += fail("inert control", names[i]);
    }
  }
  close(fd);
  return errors;
}

int main(void) {
  const int errors = check_pair(SOCK_STREAM, "stream socketpair") +
                     check_pair(SOCK_DGRAM, "datagram socketpair") + check_inert_control();
  if (!errors) puts("PASS AF_UNIX SOL_SOCKET options and inert PF_SYSTEM control");
  return errors ? 1 : 0;
}
