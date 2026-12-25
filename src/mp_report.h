/* Desync report container parser & filename validator (shared by mp_game.c and host security tests).
 * Format: "DSRP" (u32), version 1 (u32), nfiles (u32), then per file: u16 name_len, name, u32 data_len, data. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#define REPORT_MAGIC 0x50525344u

typedef struct { char name[64]; const uint8_t *d; uint32_t n; } RFile;

static int mp_report_name_ok(const char *s, size_t n) {
    if (!s || !n || n > 60) return 0;
    if (s[0] == '.' || s[n - 1] == '.' || s[n - 1] == ' ') return 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20 || c == 0x7f || c == '/' || c == '\\' || c == ':') return 0;
        if (c == '.' && i + 1 < n && s[i + 1] == '.') return 0;
    }
    return 1;
}

static int mp_report_parse(const uint8_t *p, size_t n, RFile *f, int max) {
    uint32_t mg, ver, nf; if (n < 12) return -1;
    memcpy(&mg, p, 4); memcpy(&ver, p + 4, 4); memcpy(&nf, p + 8, 4);
    if (mg != REPORT_MAGIC || ver != 1) return -1;
    size_t o = 12; int k = 0;
    for (uint32_t i = 0; i < nf && k < max; i++) {
        if (o + 2 > n) return -1;
        uint16_t nl; memcpy(&nl, p + o, 2); o += 2;
        if (o + nl + 4 > n || !nl || nl > 60) return -1;
        if (!mp_report_name_ok((const char *)(p + o), nl)) return -1;
        memcpy(f[k].name, p + o, nl); f[k].name[nl] = 0; o += nl;
        uint32_t l; memcpy(&l, p + o, 4); o += 4;
        if (o + l > n) return -1;
        f[k].d = p + o; f[k].n = l; o += l; k++;
    }
    return k;
}
