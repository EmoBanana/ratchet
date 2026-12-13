/*
 * Ratchet - tighten-only safety rules for machines on QNX.
 * SPDX-License-Identifier: MIT
 *
 * elf.c - pull the code out of a `clang -O2 -target bpf -c rule.c` object.
 * Only what a rule needs: one executable section, no relocations (a
 * relocation would mean the C code used a global, map or helper, none of
 * which a rule may have). The verifier still checks every instruction.
 */
#include "ratchet/isa.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EM_BPF 247
#define SHT_PROGBITS 1
#define SHT_REL 9
#define SHT_RELA 4
#define SHF_EXECINSTR 0x4

static uint16_t u16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t u32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint64_t u64(const uint8_t *p) { return (uint64_t)u32(p) | ((uint64_t)u32(p + 4) << 32); }

int rt_load_elf_text(const uint8_t *b, size_t len, rt_insn_t **code, size_t *n, char *err, size_t errcap)
{
    uint64_t shoff;
    uint16_t shentsize, shnum, shstrndx, k;
    const uint8_t *strtab;
    uint64_t strsz;
    int found = -1;

#define FAIL(...) do { snprintf(err, errcap, __VA_ARGS__); return -1; } while (0)
    if (len < 64 || memcmp(b, "\177ELF", 4) != 0) FAIL("not an ELF file");
    if (b[4] != 2 || b[5] != 1) FAIL("need a 64-bit little-endian ELF (clang -target bpf)");
    if (u16(b + 18) != EM_BPF) FAIL("ELF is not for the BPF target");
    shoff = u64(b + 40);
    shentsize = u16(b + 58);
    shnum = u16(b + 60);
    shstrndx = u16(b + 62);
    if (shentsize < 64 || shnum == 0 || shoff > len || (uint64_t)shnum * shentsize > len - shoff || shstrndx >= shnum)
        FAIL("bad section table");
    {
        const uint8_t *sh = b + shoff + (uint64_t)shstrndx * shentsize;
        uint64_t off = u64(sh + 24);
        strsz = u64(sh + 32);
        if (off > len || strsz > len - off) FAIL("bad string table");
        strtab = b + off;
    }
    for (k = 0; k < shnum; k++) {
        const uint8_t *sh = b + shoff + (uint64_t)k * shentsize;
        uint32_t type = u32(sh + 4);
        uint64_t flags = u64(sh + 8), size = u64(sh + 32);
        if (type == SHT_PROGBITS && (flags & SHF_EXECINSTR) && size > 0) {
            if (found >= 0) FAIL("more than one code section; put one rule per file");
            found = k;
        }
    }
    if (found < 0) FAIL("no code section found");
    for (k = 0; k < shnum; k++) {
        const uint8_t *sh = b + shoff + (uint64_t)k * shentsize;
        uint32_t type = u32(sh + 4);
        if ((type == SHT_REL || type == SHT_RELA) && u32(sh + 44) == (uint32_t)found)
            FAIL("the code has relocations: rules can't use globals, maps or helper calls");
    }
    {
        const uint8_t *sh = b + shoff + (uint64_t)found * shentsize;
        uint64_t off = u64(sh + 24), size = u64(sh + 32);
        uint32_t name = u32(sh);
        (void)name; (void)strtab; (void)strsz;
        if (off > len || size > len - off || size % 8) FAIL("bad code section");
        *n = size / 8;
        *code = malloc(size);
        if (!*code) FAIL("out of memory");
        memcpy(*code, b + off, size);
    }
    return 0;
#undef FAIL
}
