/* A rule written in C instead of the rule language, built with:
 *   clang -O2 -ffreestanding -target bpf -c slow_near_people.c -o slow_near_people.o
 * The gate checks the bytecode exactly as it checks any other rule. */
#include "../../include/ratchet/ctx.h"

unsigned long long rule(ratchet_ctx_t *c)
{
    if (c->person_mm < 3000 && c->cap_speed > 500) {
        c->cap_speed = 500;
        return 1;
    }
    return 0;
}
