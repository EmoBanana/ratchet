/* Ratchet - SPDX-License-Identifier: MIT */
#ifndef RATCHET_CLIENT_H
#define RATCHET_CLIENT_H
#include <stddef.h>

#ifdef __QNX__
#define RT_DEFAULT_GATE "/dev/ratchet"
#else
#define RT_DEFAULT_GATE "/tmp/ratchet.sock"
#endif

/* Returns 0 if an answer was read into out (which may still say ERR). */
int rt_client_request(const char *path, const char *req, char *out, size_t cap);

#endif
