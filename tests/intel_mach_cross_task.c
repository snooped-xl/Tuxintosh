// SPDX-License-Identifier: GPL-3.0-or-later
// Isolated Intel macOS guest only. The parent changes a child task's Mach port
// name space through the child's task port; the child verifies that the right
// arrived there, and operations with the parent's own task port still work.
#include <assert.h>
#include <mach/mach.h>
#include <mach/mach_port.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/wait.h>

extern kern_return_t task_for_pid(mach_port_t, int, mach_port_t *);

static void check_current_task(void) {
  mach_port_name_t port = MACH_PORT_NULL;
  assert(mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port) == KERN_SUCCESS);
  assert(port != MACH_PORT_NULL);
  assert(mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND) == KERN_SUCCESS);
  mach_port_urefs_t refs = 0;
  assert(mach_port_get_refs(mach_task_self(), port, MACH_PORT_RIGHT_SEND, &refs) == KERN_SUCCESS);
  assert(refs == 1);
  mach_port_name_t right = MACH_PORT_NULL;
  mach_msg_type_name_t type = 0;
  assert(mach_port_extract_right(mach_task_self(), port, MACH_MSG_TYPE_MOVE_SEND, &right, &type) ==
         KERN_SUCCESS);
  assert(right != MACH_PORT_NULL && type == MACH_MSG_TYPE_PORT_SEND);
  assert(mach_port_deallocate(mach_task_self(), right) == KERN_SUCCESS);
  assert(mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_RECEIVE, -1) == KERN_SUCCESS);
}

int main(void) {
  alarm(10);
  check_current_task();

  // A non-task port is not a task reference.
  mach_port_name_t plain = MACH_PORT_NULL, rejected = 0;
  assert(mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &plain) == KERN_SUCCESS);
  assert(mach_port_allocate(plain, MACH_PORT_RIGHT_RECEIVE, &rejected) == KERN_INVALID_ARGUMENT);
  assert(mach_port_mod_refs(mach_task_self(), plain, MACH_PORT_RIGHT_RECEIVE, -1) == KERN_SUCCESS);

  int to_child[2], to_parent[2];
  assert(pipe(to_child) == 0 && pipe(to_parent) == 0);
  const pid_t child = fork();
  assert(child >= 0);
  if (child == 0) {
    alarm(10);
    close(to_child[1]);
    close(to_parent[0]);
    mach_port_name_t port = 0;
    assert(read(to_child[0], &port, sizeof port) == sizeof port);
    mach_port_urefs_t refs = 0;
    assert(mach_port_get_refs(mach_task_self(), port, MACH_PORT_RIGHT_RECEIVE, &refs) == KERN_SUCCESS);
    assert(refs == 1);
    assert(mach_port_get_refs(mach_task_self(), port, MACH_PORT_RIGHT_SEND, &refs) == KERN_SUCCESS);
    assert(refs == 0);
    // The parent moved the only send right out and made a separate send-once right.
    assert(mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND) == KERN_SUCCESS);
    assert(mach_port_get_refs(mach_task_self(), port, MACH_PORT_RIGHT_SEND, &refs) == KERN_SUCCESS);
    assert(refs == 1);
    const char ok = 'k';
    assert(write(to_parent[1], &ok, 1) == 1);
    assert(mach_port_deallocate(mach_task_self(), port) == KERN_SUCCESS);
    assert(mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_RECEIVE, -1) == KERN_SUCCESS);
    _exit(0);
  }

  close(to_child[0]);
  close(to_parent[1]);
  mach_port_t task = MACH_PORT_NULL;
  assert(task_for_pid(mach_task_self(), child, &task) == KERN_SUCCESS);
  assert(task != MACH_PORT_NULL);

  // Allocate and manage a receive right in the child's name space.
  mach_port_name_t remote = MACH_PORT_NULL;
  assert(mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &remote) == KERN_SUCCESS);
  assert(remote != MACH_PORT_NULL);
  assert(mach_port_insert_right(task, remote, remote, MACH_MSG_TYPE_MAKE_SEND) == KERN_SUCCESS);
  assert(mach_port_mod_refs(task, remote, MACH_PORT_RIGHT_SEND, 1) == KERN_SUCCESS);
  mach_port_urefs_t refs = 0;
  assert(mach_port_get_refs(task, remote, MACH_PORT_RIGHT_SEND, &refs) == KERN_SUCCESS && refs == 2);
  assert(mach_port_mod_refs(task, remote, MACH_PORT_RIGHT_SEND, -1) == KERN_SUCCESS);
  assert(mach_port_deallocate(task, remote) == KERN_SUCCESS);
  assert(mach_port_get_refs(task, remote, MACH_PORT_RIGHT_SEND, &refs) == KERN_SUCCESS && refs == 0);

  // Extract the send right into this task, then make a send-once right.
  assert(mach_port_insert_right(task, remote, remote, MACH_MSG_TYPE_MAKE_SEND) == KERN_SUCCESS);
  mach_port_name_t right = MACH_PORT_NULL;
  mach_msg_type_name_t type = 0;
  assert(mach_port_extract_right(task, remote, MACH_MSG_TYPE_MOVE_SEND, &right, &type) == KERN_SUCCESS);
  assert(right != MACH_PORT_NULL && type == MACH_MSG_TYPE_PORT_SEND);
  assert(mach_port_get_refs(task, remote, MACH_PORT_RIGHT_SEND, &refs) == KERN_SUCCESS && refs == 0);
  assert(mach_port_deallocate(mach_task_self(), right) == KERN_SUCCESS);
  right = MACH_PORT_NULL;
  assert(mach_port_extract_right(task, remote, MACH_MSG_TYPE_MAKE_SEND_ONCE, &right, &type) ==
         KERN_SUCCESS);
  assert(right != MACH_PORT_NULL && type == MACH_MSG_TYPE_PORT_SEND_ONCE);
  assert(mach_port_deallocate(mach_task_self(), right) == KERN_SUCCESS);

  // Let the child confirm the receive right is really in its own name space.
  assert(write(to_child[1], &remote, sizeof remote) == sizeof remote);
  char ok = 0;
  assert(read(to_parent[0], &ok, 1) == 1 && ok == 'k');
  close(to_child[1]);
  close(to_parent[0]);
  int status = 0;
  assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
  assert(mach_port_deallocate(mach_task_self(), task) == KERN_SUCCESS);
  puts("PASS cross-task Mach port operations and current-task controls");
  return 0;
}
