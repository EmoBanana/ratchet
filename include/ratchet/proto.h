/*
 * Ratchet - tighten-only safety rules for machines on QNX.
 * SPDX-License-Identifier: MIT
 *
 * proto.h - the request/response text protocol spoken on /dev/ratchet
 * (QNX resource manager) and on the host demo's Unix socket.
 *
 * One request per open: write one line, read the whole answer, close.
 * The first line of every answer is "OK ...", "ERR <why>" or
 * "REJECT <CODE> pc=<n> <why>". See docs/DESIGN.md for every command.
 */
#ifndef RATCHET_PROTO_H
#define RATCHET_PROTO_H

#include "ratchet/gate.h"

/* what the server knows that the gate does not */
typedef struct rt_world {
    double   motor_speed;
    double   motor_pos_mm;
    uint64_t motor_trips;
    const char *platform;   /* "host" or "qnx" */
    uint32_t tick_hz;
} rt_world_t;

/* who is asking: on QNX filled from the client's credentials */
typedef struct rt_peer {
    int origin_locked;      /* 1 = the server decides the origin, not the client */
    rt_origin_t origin;
} rt_peer_t;

#define RT_PROTO_MAX_REQ  40000   /* LOAD carries hex code + hex source */
#define RT_PROTO_MAX_RESP 65536

/* Handle one request. Writes a NUL-terminated answer into out. Returns its length. */
size_t rt_proto_handle(rt_gate_t *g, const rt_world_t *w, const rt_peer_t *peer,
                       const char *req, char *out, size_t cap, uint64_t now_ns);

/* a verifier message without its leading code name */
const char *rt_verify_msg_body(const rt_verify_report_t *rep);

#endif
