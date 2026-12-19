// rig.h - test-rig module for Dungeon Settlers build 25846389 (arm64): shared declarations.
// The rig dylib is injected into an isolated copy of the game (DYLD_INSERT_LIBRARIES) and gives an
// agent a control socket. Game access recipes: ~/ds_multiplayer/research/rig_access_spec.md.
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "mp_dlsym.h"      /* dlsym(RTLD_DEFAULT, ...) also finds RTLD_LOCAL images (the loader opens modules so) */

#define RIG_BUILD "25846389"
#define RIG_GA_UUID "3C5DD8BD-E371-3C0E-A674-A81042B0AC9F"
/* runtime hook stubs / slots in GameAssembly's zero tails (same areas as the dsmods loader; the
   rig copies run the STOCK GameAssembly, so nothing else uses them there) */
#define RIG_CAVE_LO 0x604B000ULL
#define RIG_CAVE_HI 0x604B780ULL
#define RIG_SLOT_LO 0x6B9B800ULL
#define RIG_SLOT_HI 0x6B9C000ULL

typedef struct {
    const char *build;                 /* Steam build id, e.g. "25846389" */
    const char *ga_uuid;               /* arm64 GameAssembly.dylib LC_UUID (uppercase dashed) */
    uint64_t cave_lo, cave_hi;         /* optional fallback __TEXT zero tail (0 = none) */
    uint64_t slot_lo, slot_hi;         /* optional fallback slot area (0 = none) */
    uint64_t image_end;                /* optional image end RVA (0 = auto from Mach-O segments) */
} RigBuildDesc;

typedef struct {
    uint64_t image_end;                /* end of GameAssembly image (RVA; 0 = reference default) */
    uint64_t text_lo;                  /* start of __TEXT executable sections (RVA) */
    uint64_t cave_lo, cave_hi;         /* optional fallback __TEXT zero tail (0 = none) */
    uint64_t slot_lo, slot_hi;         /* optional fallback slot area (0 = none) */
} RigHookLayout;

extern uintptr_t ds_base;
extern char rig_dir[1024];             /* instance folder (env DSRIG_DIR) */
void rig_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* rig_hook.c */
void rig_hook_set_layout(const RigHookLayout *lay);
int rig_hook(uintptr_t rva, void *repl, void **orig, const char *who);

/* rig_win.c: keep every window invisible and the app inactive */
void rig_win_install(void);
int rig_bg_app(void);              /* Info.plist LSBackgroundOnly = a test copy */
void rig_noact_install(void);     /* never activates, activation policy held at Prohibited */
void rig_win_frame(void);
void rig_win_place(void);
void rig_win_space_install(void);  /* demo: DSRIG_SPACE=<space id> */
void rig_win_space_frame(void);   /* demo: DSRIG_SHOWWIN=left|right */

/* rig_sock.c: control socket; requests are run on the main thread by rig_drain() */
typedef struct RigReq {
    char *line;                        /* request JSON (one line) */
    char *resp;                        /* response JSON, malloc'd by the handler */
    int done;
    struct RigReq *next;
} RigReq;
void rig_sock_start(const char *path);   /* Mac: only with DSRIG_CTL=1; Windows: only with DSRIG_PORT (path = port, NULL = off) */
/* a test command's file path: NULL = allowed, else why not (logged). wr = 1: a write. rig_dir, DSRIG_WRITE_DIRS, DSRIG_READ_DIRS. */
const char *rig_path_refused(const char *path, int wr);
char *rig_path_err(const char *why);     /* {"ok":false,"error":why}, malloc'd */
RigReq *rig_take_requests(void);       /* main thread: take every queued request (FIFO) */
void rig_finish(RigReq *r, char *resp);/* main thread: hand the response back */

/* tiny JSON helpers (flat objects only) */
int jstr(const char *j, const char *key, char *out, size_t n);   /* 1 = found */
int jnum(const char *j, const char *key, double *out);           /* 1 = found */

/* growable text buffer */
typedef struct { char *p; size_t n, cap; } Buf;
void bput(Buf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void bstr(Buf *b, const char *s);      /* JSON string with escapes */

/* rig_cmd.c */
char *rig_exec(const char *line);      /* main thread */
void rig_frame(void *mainflow);        /* main thread, once per MainFlow.Update before the original */
extern volatile int64_t rig_frames;

/* rig_cmd.c helpers shared with rig_det.c */
typedef void *Obj;
typedef struct { uint64_t lo, hi; } Guid;
typedef struct { uint32_t s[4]; } RState;
#define AT(o, off, T) (*(T *)((char *)(o) + (off)))
/* rig_rv.c: every game address in the source is one of build RIG_BUILD (the reference version); rv() gives its place
   in the running version (identity on the reference version, else the version's address table) */
extern int rig_rv_on;
uintptr_t rig_rv_slow(uintptr_t ref);
static inline uintptr_t rv(uintptr_t ref) { return rig_rv_on ? rig_rv_slow(ref) : ref; }
int rig_rv_load(const char *build, const char *module_dir);
void rig_rv_reset(void);
int rig_rv_has(uintptr_t ref);
int rig_rv_param(const char *key, uint64_t *out);
const char *rig_rv_str_param(const char *key);
const char *rig_game_build(void);
int rig_is_ref_build(void);
int rig_rv_missing_count(void);
const char *rig_rv_ranges_name(void);
/* Runtime IL2CPP field offset lookup (rig_cmd.c): returns ref_off with zero overhead on reference build 25846389,
   and looks up by (namespace, class, field) via il2cpp exports (cached per call site) on other builds.
   cls supports nested types via "Outer/Inner" (e.g. "SystemVar/Task").
   RVFO subtracts 0x10 for unboxed C# ValueTypes (structs). RFO_OPT returns -1 if the field does not exist. */
void *rig_find_class(const char *ns, const char *cls);
int rig_field_off(const char *ns, const char *cls, const char *field, int ref_off);
int rig_field_off_opt(const char *ns, const char *cls, const char *field);
int rig_val_field_off(const char *ns, const char *cls, const char *field, int ref_off);
int rig_enum_val(const char *ns, const char *cls, const char *name, int ref_val, int *out);
bool rig_unit_conscious(Obj u);
#define RFO(ns, cls, fld, ref) ({ static int _o = -1; if (__builtin_expect(_o < 0, 0)) { int _r = rig_rv_on ? rig_field_off((ns), (cls), (fld), (ref)) : (ref); if (_r >= 0) _o = _r; } _o >= 0 ? _o : (ref); })
#define RFO_OPT(ns, cls, fld) ({ static int _o = -2; if (__builtin_expect(_o == -2, 0)) _o = rig_field_off_opt((ns), (cls), (fld)); _o; })
#define RVFO(ns, cls, fld, ref) ({ static int _o = -1; if (__builtin_expect(_o < 0, 0)) { int _r = rig_rv_on ? rig_val_field_off((ns), (cls), (fld), (ref)) : (ref); if (_r >= 0) _o = _r; } _o >= 0 ? _o : (ref); })
#define RENV(ns, cls, name, ref) ({ static int _v, _ok; if (__builtin_expect(!_ok, 0)) _ok = rig_enum_val((ns), (cls), (name), (ref), &_v); _ok ? _v : (ref); })
#define ATF(o, ns, cls, fld, ref, T) AT((o), RFO((ns), (cls), (fld), (ref)), T)
#define F(va, T) ((T)(void *)(ds_base + rv(va)))
extern Obj mf;                         /* MainFlow instance (from the hook) */
void *md(uint64_t slot);
Obj obj_new(uint64_t ti_slot);
void guid_str(Guid g, char *out);
int guid_parse(const char *s, Guid *g);
Obj dict_int_get(Obj d, int key);
Obj cdc(void);
int scene(void);
int cur_map(void);
int64_t tick(void);
Obj units_dict(int map);
Obj pos_dict(int map);
int busy(void);
bool unit_dead(Obj u);
float unit_stat(Obj u, int stat);
int unit_task(Obj u);
Obj find_unit(int map, Guid g);
uint64_t fnv(uint64_t h, const void *p, size_t n);
RState rstate(void);
Guid ent_guid(Obj e);
void unit_combat(Obj u, int *state, Guid *cur, Guid *force, Guid *task_target);
/* world fingerprint: h[0] all, h[1] units, h[2] positions, h[3] rng+tick */
void rig_world_hash(RState rs, uint64_t h[4], int *nunits, int *npos);

/* rig_det.c: lockstep determinism layer */
int  rig_det_install(void);            /* hooks; called from the GameAssembly add-image callback; 0 = ok, -1 = hook failed */
int  rig_det_ok(void);                 /* 1 = required det hooks installed cleanly */
int rig_det_frame(void *mainflow);     /* main thread, after rig_frame: runs locked sim cycles; 1 = locked */
char *rig_det_exec(const char *cmd, const char *line); /* NULL = not a det command */
void rig_det_status(Buf *b);           /* extra status fields */
int rig_det_locked(void);
RState rig_det_sim_state(void);
void rig_det_on_load(void);
void rig_det_arm(void);               /* mp session start: det on, auto-lock on a runnable campaign */
void rig_det_disarm(void);            /* mp session end: unlock, the game's own clock runs again */
int rig_order_move(Guid g, int x, int y);
int rig_save_campaign(const char *name);
int rig_load_save_file(const char *path);
void rig_det_write_detail(const char *why);
uint64_t rig_det_extra_hash(uint64_t h);            /* load_save: reset deterministic counters / seed */
