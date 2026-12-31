// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The read-only state of the Linux host, without SSIDs or hardware identifiers.
// Negative numbers mean the service could not provide the value.
struct host_radios {
  char wifi[16], bluetooth[16], route[16];
  int strength, connected;
};

int network_publish(void);
enum { kLiveHost = 1, kBootStub = 2 };
int network_monitor(int boot_only);
int dns_proxy_enable(int enable);
void dns_proxy_wait(void);
int network_status(struct host_radios* out);
int network_menu(void);
int network_print(void);
void ensure_front_application(const unsigned int self_psn[2], int ignore_pid);
void session_set_log_fd(int fd);
void prewarm_finder_cache(void);
