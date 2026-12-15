/* Ratchet - SPDX-License-Identifier: MIT */
#ifndef RATCHET_CLIENT_H
#define RATCHET_CLIENT_H
#include <signal.h>
#include <stddef.h>

#ifdef __QNX__
#define RT_DEFAULT_GATE "/dev/ratchet"
#else
#define RT_DEFAULT_GATE "/tmp/ratchet.sock"
#endif

/* Returns 0 if an answer was read into out (which may still say ERR). */
int rt_client_request(const char *path, const char *req, char *out, size_t cap);

/* A caller that times requests out (with SIGALRM, installed without SA_RESTART)
 * sets this in its handler: the interrupted request then fails instead of
 * retrying, so a gate that hangs can't block the caller forever. */
extern volatile sig_atomic_t rt_client_timed_out;

#endif
