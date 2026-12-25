/* Host security test for src/mp_report.h (used by src/mp_game.c report_parse / g_report_save):
 * Security hole C: guest desync report filenames containing '/', '\', ':', '..', empty, or control chars must be refused. */
#include "mp_report.h"
#include <stdio.h>
#include <stdlib.h>

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static size_t build_pkg(uint8_t *out, const char *name, size_t name_len, const char *body) {
    uint32_t mg = REPORT_MAGIC, ver = 1, nf = 1;
    uint16_t nl = (uint16_t)name_len;
    uint32_t dl = (uint32_t)strlen(body);
    size_t o = 0;
    memcpy(out + o, &mg, 4); o += 4;
    memcpy(out + o, &ver, 4); o += 4;
    memcpy(out + o, &nf, 4); o += 4;
    memcpy(out + o, &nl, 2); o += 2;
    if (nl) { memcpy(out + o, name, nl); o += nl; }
    memcpy(out + o, &dl, 4); o += 4;
    memcpy(out + o, body, dl); o += dl;
    return o;
}

int main(void) {
    uint8_t buf[512];
    RFile rf[4];

    /* Valid standard report filenames must be accepted */
    const char *good[] = { "info.bin", "snap_bad.bin", "snap_good.bin", "fp_window.log", "rig_log_tail.txt", "state_bad.txt", "full_check.txt" };
    for (size_t i = 0; i < sizeof good / sizeof good[0]; i++) {
        size_t n = build_pkg(buf, good[i], strlen(good[i]), "ok");
        int k = mp_report_parse(buf, n, rf, 4);
        CHECK(k == 1 && strcmp(rf[0].name, good[i]) == 0);
    }

    /* Malicious filenames must ALL be refused */
    const char *bad[] = {
        "",
        "..",
        "../evil.txt",
        "/../../../../some/file",
        "..\\..\\evil.dll",
        "sub/file.txt",
        "sub\\file.txt",
        "C:evil.txt",
        "foo:bar",
        "a..b.txt",
        ".hidden",
        "bad\nname",
        "bad\rname",
        "bad\x01name",
        "trail.",
        "trail "
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        size_t n = build_pkg(buf, bad[i], strlen(bad[i]), "x");
        int k = mp_report_parse(buf, n, rf, 4);
        CHECK(k < 0);
    }

    /* Embedded NUL byte inside filename */
    char nul_name[8] = { 'a', '.', 't', '\0', 'x', 't', 0, 0 };
    size_t n_nul = build_pkg(buf, nul_name, 6, "x");
    CHECK(mp_report_parse(buf, n_nul, rf, 4) < 0);

    printf(fails ? "test_sec_report: %d FAIL\n" : "test_sec_report: all PASS\n", fails);
    return fails != 0;
}
