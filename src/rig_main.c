#include "mpmenu.h"
// Test-rig bootstrap. Injected with DYLD_INSERT_LIBRARIES into an isolated game copy (rig/rig.py).
// Does nothing unless DSRIG_DIR is set. When GameAssembly is mapped (before any of its code runs):
// checks the build, hooks MainFlow.Update (main-thread command pump) and
// Application.get_persistentDataPath (saves go to $DSRIG_DIR/data), starts the control socket.
#include "rig.h"
#include "mp_game.h"
#include "ord_api.h"
#include "ui_mp.h"
#include "trn.h"
void ui_teams_install(void);
#include "../sdk/dsl_sdk.h"
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <dlfcn.h>
#include <stdio.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>
#include <pthread.h>
#include <sys/time.h>
#include <unistd.h>
#include "rig_quiet.inc"     /* test copies: no window but the game's, no outgoing open (here only: never in the module) */

uintptr_t ds_base;
char rig_dir[1024];
static FILE *lf;
static pthread_mutex_t loglock = PTHREAD_MUTEX_INITIALIZER;

void rig_log(const char *fmt, ...) {
    if (!lf) return;
    pthread_mutex_lock(&loglock);
    struct timeval tv; gettimeofday(&tv, NULL);
    char ts[32]; strftime(ts, sizeof ts, "%H:%M:%S", localtime(&tv.tv_sec));
    fprintf(lf, "%s.%03d ", ts, (int)(tv.tv_usec / 1000));
    va_list ap; va_start(ap, fmt); vfprintf(lf, fmt, ap); va_end(ap);
    fputc('\n', lf); fflush(lf);
    pthread_mutex_unlock(&loglock);
}

/* Known Mac arm64 GameAssembly builds (LC_UUID; patching/re-signing preserves it).
   Reference build 25846389 keeps its exact cave/slot defaults; newer builds use image_end from
   Mach-O segments (or optional named rows cave_lo/cave_hi/slot_lo/slot_hi/image_end in rva/<build>_mac.tsv). */
static const RigBuildDesc RIG_BUILDS[] = {
    { RIG_BUILD, RIG_GA_UUID, RIG_CAVE_LO, RIG_CAVE_HI, RIG_SLOT_LO, RIG_SLOT_HI, 0 },
    { "27316807", "C717376C-518E-3DBA-9405-3560978CC671", 0, 0, 0, 0, 0 },
    { "27498443", "73FC0E1E-1523-302E-B031-8DB5DF7695A4", 0, 0, 0, 0, 0 },
    { "27594528", "7E9F35FE-88DA-3F24-8F5F-D518638DAD7C", 0, 0, 0, 0, 0 },
    /* Add additional Mac builds here: { "<build>", "<arm64 LC_UUID>", 0, 0, 0, 0, 0 }, */
};

static void parse_ga_macho(const struct mach_header_64 *h, char *uuid, size_t n, uint64_t *image_end, uint64_t *text_lo) {
    uuid[0] = 0;
    uint64_t end = 0, tlo = UINT64_MAX;
    const uint8_t *p = (const uint8_t*)(h + 1);
    for (uint32_t i = 0; i < h->ncmds; i++) {
        const struct load_command *lc = (const void*)p;
        if (lc->cmd == LC_UUID) {
            const uint8_t *u = ((const struct uuid_command*)lc)->uuid;
            snprintf(uuid, n, "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
                     u[0],u[1],u[2],u[3],u[4],u[5],u[6],u[7],u[8],u[9],u[10],u[11],u[12],u[13],u[14],u[15]);
        } else if (lc->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *s = (const void*)lc;
            if (strcmp(s->segname, "__PAGEZERO") && s->vmaddr + s->vmsize > end) end = s->vmaddr + s->vmsize;
            if (!strcmp(s->segname, "__TEXT")) {
                const struct section_64 *sec = (const void*)(s + 1);
                for (uint32_t k = 0; k < s->nsects; k++)
                    if (sec[k].size && (sec[k].flags & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS)) && sec[k].addr < tlo)
                        tlo = sec[k].addr;
            }
        }
        p += lc->cmdsize;
    }
    if (image_end) *image_end = end;
    if (text_lo) *text_lo = (tlo == UINT64_MAX) ? 0 : tlo;
}

static const RigBuildDesc *find_build(const char *uuid) {
    for (size_t i = 0; i < sizeof RIG_BUILDS / sizeof RIG_BUILDS[0]; i++)
        if (!strcasecmp(uuid, RIG_BUILDS[i].ga_uuid)) return &RIG_BUILDS[i];
    return NULL;
}

/* Directory holding rva/<build>_mac.tsv for standalone dsrig.dylib: DSRIG_MOD_DIR, else next to the dylib,
   else its parent folder (repo root when dylib is in build/dsrig.dylib). */
static const char *find_rv_dir(const char *build, char *out, size_t n) {
    const char *env = getenv("DSRIG_MOD_DIR");
    if (env && *env) { snprintf(out, n, "%s", env); return out; }
    Dl_info di;
    if (!dladdr((void *)rig_log, &di) || !di.dli_fname) return NULL;
    char d[1100]; snprintf(d, sizeof d, "%s", di.dli_fname);
    char *sl = strrchr(d, '/'); if (!sl) return NULL; *sl = 0;
    if (build && *build) {
        char p[1400];
        snprintf(p, sizeof p, "%s/rva/%s_mac.tsv", d, build);
        if (!access(p, R_OK)) { snprintf(out, n, "%s", d); return out; }
        snprintf(p, sizeof p, "%s/../rva/%s_mac.tsv", d, build);
        if (!access(p, R_OK)) { snprintf(out, n, "%s/..", d); return out; }
    }
    snprintf(out, n, "%s", d);
    return out;
}

/* ---- Units Laboratory (custom-modes.dylib; a launcher mod, its My Units test commands only): loaded the way the loader loads a module: dlopen RTLD_LOCAL, then its
   dsl_module_load / dsl_module_early with a host that has what the rig can give (hooks through rig_hook, module_loaded:
   "multiplayer" = this dylib). File: DSRIG_CUSTOM=<path>, else custom-modes.dylib next to this dylib; DSRIG_CUSTOM=0 = none. */
struct DSLPlugin { int unused; };
static struct DSLPlugin cm_self;
static char cm_dir[1024], cm_ga[1024];
static void cm_log(DSLPlugin *self, const char *fmt, ...) {
    (void)self; char b[1200]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    rig_log("custom-modes: %s", b);
}
static const char *cm_id(DSLPlugin *self) { (void)self; return "custom-modes"; }
static void *cm_rva(uintptr_t rva) { return (void *)(ds_base + rv(rva)); }
static int cm_hook_rva(DSLPlugin *self, uintptr_t rva, void *repl, void **orig, const char *name) { (void)self; return rig_hook(rva, repl, orig, name); }
static const char *cm_module_dir(DSLPlugin *self) { (void)self; return cm_dir; }
static const char *cm_ga_path(void) { return cm_ga[0] ? cm_ga : NULL; }
static int cm_module_loaded(const char *id) { return id && (!strcmp(id, "multiplayer") || !strcmp(id, "custom-modes")); }
static DSLHost cm_host = { .api_version = DSL_API_VERSION, .size = sizeof(DSLHost), .game_build = RIG_BUILD, .log = cm_log,
    .plugin_id = cm_id, .rva = cm_rva, .hook_rva = cm_hook_rva, .module_dir = cm_module_dir, .ga_path = cm_ga_path,
    .module_loaded = cm_module_loaded };
static void custom_modes_start(void) {
    const char *e = getenv("DSRIG_CUSTOM");
    if (e && !strcmp(e, "0")) { rig_log("custom-modes: off (DSRIG_CUSTOM=0)"); return; }
    char p[1200];
    if (e && *e) snprintf(p, sizeof p, "%s", e);
    else { Dl_info di; if (!dladdr((void *)rig_log, &di) || !di.dli_fname) return; snprintf(p, sizeof p, "%s", di.dli_fname);
           char *sl = strrchr(p, '/'); if (sl) sl[1] = 0; else p[0] = 0; strlcat(p, "custom-modes.dylib", sizeof p); }
    snprintf(cm_dir, sizeof cm_dir, "%s", p); { char *sl = strrchr(cm_dir, '/'); if (sl) *sl = 0; }
    if (access(p, R_OK)) { rig_log("custom-modes: %s not found (Units Laboratory not loaded)", p); return; }
    void *h = dlopen(p, RTLD_NOW | RTLD_LOCAL);
    if (!h) { rig_log("custom-modes: dlopen failed: %s", dlerror()); return; }
    const uint32_t *api = dlsym(h, "dsl_plugin_api_version");
    dsl_module_load_fn ld = (dsl_module_load_fn)dlsym(h, "dsl_module_load");
    dsl_module_early_fn early = (dsl_module_early_fn)dlsym(h, "dsl_module_early");
    if (!api || *api < 1 || *api > DSL_API_VERSION) { rig_log("custom-modes: not a module (API %d)", api ? (int)*api : -1); return; }
    cm_host.game_build = rig_game_build();
    cm_host.ga_base = ds_base;
    int r = ld ? ld(&cm_host, &cm_self) : 0;
    if (!r && early) r = early(&cm_host, &cm_self);
    rig_log("custom-modes: %s started (rc %d)", p, r);
}

/* ---- hooks */
static int rig_minimal;               /* cached once at init (DSRIG_MINIMAL) */
static void (*o_update)(void *, void *);
static void my_update(void *self, void *mi) {
    { extern int rig_hooks_late; rig_hooks_late = 1; }   /* hooks installed from now on use the late stub page */
    rig_frame(self);
    if (!rig_minimal) rig_det_frame(self);                /* locked: runs this frame's sim ticks; the hooks then skip them in Update */
    o_update(self, mi);
}

typedef void *Obj;
static Obj (*o_pdp)(void *);
static Obj my_pdp(void *mi) {
    (void)mi; (void)o_pdp;
    static char p[1100];
    if (!p[0]) snprintf(p, sizeof p, "%s/data", rig_dir);
    return F(0x6F9738, Obj (*)(const char *))(p);     /* il2cpp_string_new */
}

static void on_image(const struct mach_header *mh, intptr_t slide) {
    (void)slide;
    if (ds_base) return;
    Dl_info di;
    if (!dladdr(mh, &di) || !di.dli_fname || !strstr(di.dli_fname, "/GameAssembly.dylib")) return;
    const struct mach_header_64 *h = (const void*)mh;
    if (h->magic != MH_MAGIC_64) return;
    char uuid[40]; uint64_t macho_end = 0, macho_text_lo = 0;
    parse_ga_macho(h, uuid, sizeof uuid, &macho_end, &macho_text_lo);
    const RigBuildDesc *desc = find_build(uuid);
    RigBuildDesc dyn_desc = { 0 };
    char rv_dir_buf[1200];
    int rv_loaded = 0;
    if (!desc) {
        const char *eb = getenv("DSRIG_BUILD"), *eu = getenv("DSRIG_GA_UUID");
        if (eb && *eb && eu && *eu && !strcasecmp(uuid, eu)) {
            dyn_desc.build = eb; dyn_desc.ga_uuid = uuid;
            desc = &dyn_desc;
        } else if (eb && *eb && (!eu || !*eu)) {
            const char *rdir = find_rv_dir(eb, rv_dir_buf, sizeof rv_dir_buf);
            if (!rig_rv_load(eb, rdir)) {
                const char *tu = rig_rv_str_param("ga_uuid");
                if (tu && !strcasecmp(tu, uuid)) {
                    dyn_desc.build = eb; dyn_desc.ga_uuid = uuid;
                    desc = &dyn_desc; rv_loaded = 1;
                } else {
                    rig_rv_reset();
                    rig_log("GameAssembly uuid %s does not match ga_uuid in rva/%s_mac.tsv: rig inactive", uuid, eb);
                    return;
                }
            }
        }
    }
    if (!desc) { rig_log("GameAssembly uuid %s is not a known build (reference %s): rig inactive", uuid, RIG_BUILD); return; }
    if (!rv_loaded) {
        const char *rdir = find_rv_dir(desc->build, rv_dir_buf, sizeof rv_dir_buf);
        if (rig_rv_load(desc->build, rdir)) return;
    }
    RigHookLayout lay = {
        .image_end = desc->image_end ? desc->image_end : macho_end,
        .text_lo   = macho_text_lo,
        .cave_lo   = desc->cave_lo,
        .cave_hi   = desc->cave_hi,
        .slot_lo   = desc->slot_lo,
        .slot_hi   = desc->slot_hi,
    };
    if (rig_rv_on) {
        uint64_t v = 0;
        if (rig_rv_param("image_end", &v) && v) lay.image_end = v;
        if (rig_rv_param("cave_lo", &v))        lay.cave_lo = v;
        if (rig_rv_param("cave_hi", &v))        lay.cave_hi = v;
        if (rig_rv_param("slot_lo", &v))        lay.slot_lo = v;
        if (rig_rv_param("slot_hi", &v))        lay.slot_hi = v;
    }
    rig_hook_set_layout(&lay);
    ds_base = (uintptr_t)mh;
    rig_log("GameAssembly %s mapped at %p (build %s, uuid %s, image_end %#llx)",
            di.dli_fname, (void*)ds_base, rig_game_build(), uuid, (unsigned long long)lay.image_end);
    snprintf(cm_ga, sizeof cm_ga, "%s", di.dli_fname);
    int bad = 0;
    bad |= rig_hook(0xD1B648, (void*)my_update, (void**)&o_update, "MainFlow.Update");
    bad |= rig_hook(0x507B74C, (void*)my_pdp, (void**)&o_pdp, "Application.get_persistentDataPath");
    if (bad) { rig_log("hook install failed: the rig will not answer game commands"); }
    if (rig_minimal) {      /* perf baseline: only the save-path redirect + command pump, game otherwise stock */
        rig_log("DSRIG_MINIMAL: det / trn / mp / ord / ui hooks NOT installed");
        char sp2[1100]; snprintf(sp2, sizeof sp2, "%s/ctl.sock", rig_dir); rig_sock_start(sp2); return;
    }
    rig_det_install();
    trn_install();                      /* floor seeds, flow barrier, host-only autosave */
    mp_game_install();                  /* speed/pause hooks; mp.json session */
    ord_install();                      /* order capture / replay */
    ui_install();                       /* multiplayer UI (title + campaign) */
    ui_teams_install();                 /* Teams UI hooks at load (ui_teams_frame keeps a late fallback) */
    mpmenu_install();                   /* Multiplayer menu: title, lobby, Esc entries */
    custom_modes_start();               /* Units Laboratory, when next to this dylib (Foreign Expedition / PvP are in mpmenu_install) */
    char sp[1100]; snprintf(sp, sizeof sp, "%s/ctl.sock", rig_dir);
    rig_sock_start(sp);
}

__attribute__((constructor)) static void rig_init(void) {
#if !defined(__arm64__)
    return;
#endif
    const char *d = getenv("DSRIG_DIR");
    if (!d || !*d) return;
    rig_minimal = getenv("DSRIG_MINIMAL") != NULL;
    snprintf(rig_dir, sizeof rig_dir, "%s", d);
    char lp[1100]; snprintf(lp, sizeof lp, "%s/rig.log", rig_dir);
    struct stat lst;                            /* appended across starts: past 32 MB the old one becomes rig.log.1 */
    if (!stat(lp, &lst) && lst.st_size > (32 << 20)) { char lp1[1110]; snprintf(lp1, sizeof lp1, "%s.1", lp); rename(lp, lp1); }
    lf = fopen(lp, "a");
    rig_log("---- rig start pid %d (batchmode arg: %s, hide windows: %s)", getpid(),
            getenv("DSRIG_BATCH") ? "yes" : "no", getenv("DSRIG_HIDEWIN") ? "yes" : "no");
    unsetenv("DYLD_INSERT_LIBRARIES");          /* children (crash reporter etc.) do not inherit the rig */
    if (getenv("DSRIG_LIVE")) rig_log("DSRIG_LIVE: normal game (sound, frame rate, windows untouched)");
    else if (!rig_bg_app()) { rig_log("refused: a test copy must be a background-only app (Info.plist LSBackgroundOnly, rig/make_instance.sh)"); _exit(3); }
    else if (getenv("DSRIG_HIDEWIN") || getenv("DSRIG_BATCH")) rig_win_install();   /* batchmode copies check in with AppKit too */
    else if (getenv("DSRIG_SPACE")) rig_win_space_install();
    if (!getenv("DSRIG_LIVE") && !getenv("DSRIG_SPACE") && !getenv("DSRIG_SHOWWIN")) rig_noact_install();   /* every other copy */
    if (!getenv("DSRIG_LIVE")) rig_quiet_install();
    _dyld_register_func_for_add_image(on_image);
}
