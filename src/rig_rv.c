// rig_rv.c - game addresses on other game versions (owner 2026-10-18: "move multiplayer's fixed addresses into
// per-game-version tables"). The source keeps the addresses of the reference version RIG_BUILD, in F(), rig_hook(),
// md() and the like; each one goes through rv() (rig.h). Reference version: rv() returns the address as it is, no
// table read. Another version: rva/<build>_<mac|win>.tsv in the module folder, made by ds_modloader
// tools/gameupd/report.py from every address of the source:
//   0xREF <TAB> 0xNEW <TAB> kind <TAB> name <TAB> status       (# lines and GONE rows are comments)
// Optional named build-parameter rows (key <TAB> value):
//   cave_lo / cave_hi / slot_lo / slot_hi / image_end / ga_uuid / prologue_0x<ref> / prologue0_0x<ref> / prologue1_0x<ref>
// No table for a non-reference version = the module stays off (rig_rv_load fails). An address the table lacks is
// logged once per address and returned unchanged. tools/rv_gate.py (in the builds) keeps every source address on rv().
// Tests: DSRIG_RV_TABLE=<file> loads that table on any version (with an identity table: every lookup is checked).
#include "rig.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int rig_rv_on;
static char game_build[32];                                       /* a non-reference version with its table */
typedef struct { uint64_t ref, cur; } RvEnt;
static RvEnt *tab; static int ntab;
#define RV_MAX_PARAMS 64
typedef struct { char key[48]; char sval[64]; uint64_t uval; int has_uval; } RvParam;
static RvParam params[RV_MAX_PARAMS]; static int nparams;
static pthread_mutex_t miss_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t missed[64]; static int nmissed;              /* addresses logged as missing (once each) */
static _Atomic int rig_rv_missing_cnt;

int rig_rv_missing_count(void) { return atomic_load_explicit(&rig_rv_missing_cnt, memory_order_acquire); }
const char *rig_game_build(void) { return game_build[0] ? game_build : RIG_BUILD; }
int rig_is_ref_build(void) { return !rig_rv_on || !strcmp(rig_game_build(), RIG_BUILD); }

static int eq_ci(const char *a, const char *b) {
    for (; *a && *b; a++, b++) {
        unsigned char ca = (unsigned char)*a, cb = (unsigned char)*b;
        if (ca >= 'A' && ca <= 'Z') ca += 'a' - 'A';
        if (cb >= 'A' && cb <= 'Z') cb += 'a' - 'A';
        if (ca != cb) return 0;
    }
    return *a == 0 && *b == 0;
}

static int cmp_ent(const void *a, const void *b) {
    uint64_t x = ((const RvEnt *)a)->ref, y = ((const RvEnt *)b)->ref;
    return x < y ? -1 : x > y;
}

static int find_idx(uintptr_t ref) {
    int lo = 0, hi = ntab - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (tab[mid].ref == ref) return mid;
        if (tab[mid].ref < ref) lo = mid + 1; else hi = mid - 1;
    }
    return -1;
}

int rig_rv_has(uintptr_t ref) {
    if (!rig_rv_on) return 1;
    return find_idx(ref) >= 0;
}

int rig_rv_param(const char *key, uint64_t *out) {
    if (!key || !*key) return 0;
    for (int i = 0; i < nparams; i++) {
        if (eq_ci(params[i].key, key)) {
            if (!params[i].has_uval) return 0;
            if (out) *out = params[i].uval;
            return 1;
        }
    }
    return 0;
}

const char *rig_rv_str_param(const char *key) {
    if (!key || !*key) return NULL;
    for (int i = 0; i < nparams; i++)
        if (eq_ci(params[i].key, key)) return params[i].sval;
    return NULL;
}

uintptr_t rig_rv_slow(uintptr_t ref) {
    int idx = find_idx(ref);
    if (idx >= 0) return (uintptr_t)tab[idx].cur;
    pthread_mutex_lock(&miss_mu);
    int seen = 0;
    for (int i = 0; i < nmissed && i < 64; i++) if (missed[i] == ref) { seen = 1; break; }
    if (!seen) {
        if (nmissed < 64) missed[nmissed] = ref;
        nmissed++;
        atomic_fetch_add_explicit(&rig_rv_missing_cnt, 1, memory_order_acq_rel);
        rig_log("rv: address %#lx is not in the address table of this game version (used unchanged; total missing: %d)",
                (unsigned long)ref, nmissed);
    }
    pthread_mutex_unlock(&miss_mu);
    return ref;
}

static int parse_param(const char *s, RvParam *out) {
    size_t kl = 0;
    while (s[kl] && s[kl] != ' ' && s[kl] != '\t' && s[kl] != '\r' && s[kl] != '\n' && s[kl] != '#') kl++;
    if (!kl || kl >= sizeof out->key) return 0;
    const char *p = s + kl;
    while (*p == ' ' || *p == '\t') p++;
    size_t vl = 0;
    while (p[vl] && p[vl] != ' ' && p[vl] != '\t' && p[vl] != '\r' && p[vl] != '\n' && p[vl] != '#') vl++;
    if (!vl || vl >= sizeof out->sval) return 0;
    memcpy(out->key, s, kl); out->key[kl] = 0;
    memcpy(out->sval, p, vl); out->sval[vl] = 0;
    char *ve = NULL;
    unsigned long long uv = strtoull(out->sval, &ve, 0);
    out->has_uval = (ve != out->sval && *ve == 0);
    out->uval = out->has_uval ? (uint64_t)uv : 0;
    return 1;
}

static int load_file(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    int cap = 1024; RvEnt *t = malloc(sizeof *t * (size_t)cap); int n = 0;
    RvParam ptmp[RV_MAX_PARAMS]; int np = 0;
    char line[512];
    while (t && fgets(line, sizeof line, f)) {
        const char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        if (*s == '#' || *s == '\n' || *s == '\r' || !*s) continue;
        if ((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || *s == '_') {
            RvParam pr;
            if (parse_param(s, &pr)) {
                int dup = -1;
                for (int i = 0; i < np; i++) if (eq_ci(ptmp[i].key, pr.key)) { dup = i; break; }
                if (dup >= 0) ptmp[dup] = pr;
                else if (np < RV_MAX_PARAMS) ptmp[np++] = pr;
            }
            continue;
        }
        char *e; unsigned long long a = strtoull(s, &e, 0), b = strtoull(e, NULL, 0);
        if (e == s || !b) continue;
        if (n == cap) { cap *= 2; RvEnt *u = realloc(t, sizeof *t * (size_t)cap); if (!u) { free(t); t = NULL; break; } t = u; }
        t[n].ref = a; t[n].cur = b; n++;
    }
    fclose(f);
    if (!t) return -1;
    qsort(t, (size_t)n, sizeof *t, cmp_ent);
    for (int i = 1; i < n; i++) if (t[i].ref == t[i - 1].ref) { rig_log("rv: %s lists %#llx twice: not used", path, (unsigned long long)t[i].ref); free(t); return -2; }
    free(tab);
    tab = t; ntab = n;
    memcpy(params, ptmp, sizeof(RvParam) * (size_t)np); nparams = np;
    pthread_mutex_lock(&miss_mu);
    nmissed = 0;
    atomic_store_explicit(&rig_rv_missing_cnt, 0, memory_order_release);
    pthread_mutex_unlock(&miss_mu);
    return 0;
}

void rig_rv_reset(void) {
    rig_rv_on = 0;
    game_build[0] = 0;
    free(tab); tab = NULL; ntab = 0;
    nparams = 0;
    pthread_mutex_lock(&miss_mu);
    nmissed = 0;
    atomic_store_explicit(&rig_rv_missing_cnt, 0, memory_order_release);
    pthread_mutex_unlock(&miss_mu);
}

/* build = this game version, dir = the module folder (NULL: only DSRIG_RV_TABLE). 0 = addresses usable. */
int rig_rv_load(const char *build, const char *dir) {
    const char *forced = getenv("DSRIG_RV_TABLE");
    char p[1400];
    if (forced && *forced) snprintf(p, sizeof p, "%s", forced);
    else if (build && !strcmp(build, RIG_BUILD)) {
        rig_rv_reset();
        rig_log("rv: game version %s is the reference version: no address table", build);
        return 0;
    }
    else if (!dir || !build) { rig_log("rv: game version %s: no module folder for its address table", build ? build : "?"); return -1; }
#ifdef _WIN32
    else snprintf(p, sizeof p, "%s/rva/%s_win.tsv", dir, build);
#else
    else snprintf(p, sizeof p, "%s/rva/%s_mac.tsv", dir, build);
#endif
    int r = load_file(p);
    if (r) { rig_log("rv: address table %s %s: multiplayer stays off on game version %s", p, r == -1 ? "not found" : "unusable", build ? build : "?"); return -1; }
    rig_rv_on = 1;
    if (build && *build && strcmp(build, RIG_BUILD)) snprintf(game_build, sizeof game_build, "%s", build);
    else game_build[0] = 0;
    rig_log("rv: address table %s: %d addresses, %d params (game version %s, reference %s)", p, ntab, nparams, rig_game_build(), RIG_BUILD);
    return 0;
}

/* rig_det.c: the caller ranges belong to one game version: det_ranges.tsv (reference; Windows det_ranges_win.tsv),
   det_ranges_<build>.tsv (another version; Windows det_ranges_win_<build>.tsv) */
#ifdef _WIN32
#define RANGES_STEM "det_ranges_win"
#else
#define RANGES_STEM "det_ranges"
#endif
const char *rig_rv_ranges_name(void) {
    static char n[64];
    if (!game_build[0]) return RANGES_STEM ".tsv";
    snprintf(n, sizeof n, RANGES_STEM "_%s.tsv", game_build);
    return n;
}
