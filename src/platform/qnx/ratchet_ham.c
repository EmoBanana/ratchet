/*
 * Ratchet - tighten-only safety rules for machines on QNX.
 * SPDX-License-Identifier: MIT
 *
 * ratchet-ham - ask QNX's High Availability Manager to start ratchetd and
 * restart it whenever it dies. Rules come back from the state directory and
 * are verified again on every start; while the gate is down, the drive's
 * own watchdog keeps the machine stopped.
 *
 *   ratchet-ham "/tmp/ratchetd --supervisor-key /tmp/supervisor.pub"
 *
 * Needs the `ham` process running on the target (it is not in every
 * image; docs/QNX_BUILD.md has a fallback loop that does the same job).
 * Built only for QNX; not compiled or run in the development container.
 */
#ifdef __QNX__
#include <ha/ham.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv)
{
    ham_entity_t *e;
    ham_condition_t *c;
    const char *cmd = argc > 1 ? argv[1] : "/tmp/ratchetd";
    char path[256];

    if (ham_connect(0) == -1) { perror("ham_connect (is ham running?)"); return 1; }
    e = ham_attach("ratchetd", 0, -1, cmd, 0);
    if (!e) { perror("ham_attach"); ham_disconnect(0); return 1; }
    c = ham_condition(e, CONDDEATH, "died", HREARMAFTERRESTART);
    if (!c) { perror("ham_condition"); ham_disconnect(0); return 1; }
    snprintf(path, sizeof path, "%s", cmd);
    if (ham_action_restart(c, "restart", path, HREARMAFTERRESTART) == NULL) { perror("ham_action_restart"); ham_disconnect(0); return 1; }
    printf("HAM now starts and restarts: %s\n", cmd);
    ham_disconnect(0);
    return 0;
}
#else
int main(void) { return 0; }
#endif
