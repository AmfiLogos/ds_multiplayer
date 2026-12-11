// mp_fog.c - per-player fog of war (host rule "Shared fog of war: Off" = each player sees only what his own units see).
// DISPLAY ONLY. Research: ~/ds_multiplayer/ext/core_next/fog_research.md (build 25846389).
//
// Rules this file keeps:
//  - The sim's fog state (VisionArea, RawMapData._visitedPositions = save "VisitedPositions", VisionDataHandler stacks
//    and caches) is only READ here, never written. Every hooked presenter method still runs its original, so the shared
//    getters that drain state (GetPlayerVisionDeltas, ConsumeTemporaryVisionRestoreFog, GetHideVisionDeltas) run exactly
//    as in vanilla, on every peer.
//  - Only the LAST step changes: which FogOfWarView leaf (visible / explored / black) a tile ends in, and the bool given to
//    EntityObjectView.SetVisible for non-player units. Both are view (det_ranges class 1).
//  - No session, shared fog on, or a layout check failed: every hook calls its original at once (zero change).
//
// Masks (per map type, world fog coordinates = the Vector2Int the presenter gives the view leaves):
//   my_vis  : tiles seen now by vision sources that count for me (rebuilt from VisionDataHandler._visions each refresh)
//   my_seen : tiles I explored. Reseeded at each map load (SetDefaultVision) from the shared visited list (night decision
//             2026-10-15: "explored after a reload / map change: shared again"); between loads it grows from my_vis only.
// A source counts for me: its guid is in VisionDataHandler._playerVisions AND (dsnet owner == me, or lent to me, or no owner
// (free unit, building, anything not a unit)). Plus the _temporaryPlayerVisions tiles (shown, never added to my_seen,
// like vanilla where temporary vision never marks a tile visited).
// Watcher (owner 2026-10-18): a player with no source of his own on the map (none owned, none lent; a guest watching the
// host's expedition, a spectator) gets every player source: the expedition owner's vision, the union when several play.
// Players with units keep the host's rule. Still display only (same masks, same leaves).
// Blank view (owner 2026-10-18): in a session, a loaded map with no visible tile for 5 s writes one ERROR [view_blank]
// line (rig.log, and dsload.log through the loader's dsl_log when it is there); once per occurrence, at most once a minute.
#include "rig.h"
#include "mp.h"
#include "mp_game.h"
#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* hooks */
#define VA_FOGP_REFRESH_VISION   0xC2B9D4   /* FogOfWarPresenter.RefreshVision(IViewUpdateData)          UpdateType 25 */
#define VA_FOGP_SET_DEFAULT      0xC2B09C   /* FogOfWarPresenter.SetDefaultVision(IViewUpdateData)       UpdateType 24 */
#define VA_FOGP_REFRESH_IMPL     0xC2C3DC   /* FogOfWarPresenter.RefreshImplementedArea(IViewUpdateData) UpdateType 30 */
#define VA_FOGV_SET_VISIBLE      0xC2B838   /* FogOfWarView.SetVisible(Vector2Int) */
#define VA_FOGV_SET_HALF         0xC2C054   /* FogOfWarView.SetHalfVisible(Vector2Int) (Windows: one body with LoadVisible) */
#define VA_FOGV_LOAD_VISIBLE     0xC2B69C   /* FogOfWarView.LoadVisible(Vector2Int) (Mac only, see install) */
#define VA_EOV_SET_VISIBLE       0xE24640   /* EntityObjectView.SetVisible(Guid, bool) */
#define VA_EOP_REFRESH_HIDE      0xE1FD90   /* EntityObjectPresenter.OnRefreshHideVision(IViewUpdateData) */
/* called, not hooked */
#define VA_FOGV_SET_NOT_VISITED  0xC2BEB8   /* FogOfWarView.SetNotVisited(Vector2Int) */
#define VA_IL_CLASS_NAME         0x6F8C20   /* il2cpp_class_get_name */
#define VA_IL_GCH_WEAK           0x6F9544   /* il2cpp_gchandle_new_weakref(obj, track_resurrection) */
#define VA_IL_GCH_TARGET         0x6F9598   /* il2cpp_gchandle_get_target(handle) */
#define VA_IL_GCH_FREE           0x6F95E4   /* il2cpp_gchandle_free(handle) */

typedef struct { int32_t x, y; } V2I;
typedef void (*presenter_fn)(Obj self, Obj data, void *mi);
typedef void (*leaf_fn)(Obj view, V2I pos, void *mi);
typedef void (*eov_fn)(Obj view, Guid g, bool visible, void *mi);

static presenter_fn o_refresh_vision, o_set_default, o_refresh_impl, o_eop_refresh_hide;
static leaf_fn o_set_visible, o_set_half, o_load_visible;
static eov_fn o_eov_set_visible;

/* ------------------------------------------------------------------ state */
#define NMAP 8                       /* MapType values used as keys (0 base, 1 dungeon, ...) */
#define DIM 2048                     /* bitmap side; tiles outside [0, DIM) are left vanilla (logged once) */
#define WORDS (DIM * DIM / 64)
enum { CTX_NONE, CTX_LOAD, CTX_REDRAW, CTX_REFRESH, CTX_IMPL };

typedef struct {
    uint64_t *vis, *seen;            /* lazily allocated */
    uint64_t *evis;                  /* E5c: tiles the enemy PvP team sees (rule "Enemy vision range" On) */
    int32_t *evis_list; int evis_n, evis_cap;
    int32_t *vis_list; int vis_n, vis_cap;   /* tiles set in vis (cleared one by one at the next rebuild) */
    uintptr_t presenter_h;           /* weak gchandle (pointer-sized in this il2cpp, like ui_game.c u_gc_new; uint32 crashed) to this map's FogOfWarPresenter */
    int presenter_epoch;
    uintptr_t eop_h;                 /* weak gchandle to this map's EntityObjectPresenter (its View is the only view called) */
    int eop_epoch;
    uintptr_t vh_h;                  /* weak gchandle to the VisionDataHandler the masks were built from */
    int vh_epoch, seeded;            /* epoch of vh_h; my_seen was seeded by a SetDefaultVision */
    int64_t built_frame;
    int watcher;                     /* last rebuild: no source of mine here, every player source counted */
    int n_own, n_vis, n_all;         /* last rebuild: my sources; tiles shown visible (mask); tiles of all player sources */
} MapFog;

static MapFog M[NMAP];
static int g_shared;                 /* 1 = vanilla (host rule On) */
static int g_bad;                    /* a layout check failed: vanilla for the rest of the run */
static int g_ctx = CTX_NONE, g_ctx_map = -1;
static int g_pending;                /* a full redraw is wanted (main thread, steady game) */
static pthread_t g_main; static int g_main_known;
static int g_logged_layout, g_logged_range;
static int g_watch_rule = 1;         /* test switch (mpm_fog {watch:0}): 0 = the old rule, a watcher sees only his own */
/* Epoch (hotfix v0.1.13 crash, 2026-10-18): every dungeon is map 1 in scene 2, so "same map + same scene" let objects of an
   earlier dungeon or an ended session through (SIGSEGV in EntityObjectView.SetVisible on a freed view). Every cached game
   object is a weak gchandle tagged with the epoch it was seen in; a map load (SetDefaultVision), a scene or map change, a
   load start and a session start or end start a new epoch and drop them all. Views are never stored: the entity view is
   read from the live presenter of this epoch at each use. */
static int g_epoch = 1;

static uintptr_t gch_new(Obj o) { return o ? F(VA_IL_GCH_WEAK, uintptr_t (*)(Obj, bool))(o, false) : 0; }
static Obj gch_get(uintptr_t h) { return h ? F(VA_IL_GCH_TARGET, Obj (*)(uintptr_t))(h) : NULL; }   /* NULL once collected */
static void gch_drop(uintptr_t *h) { if (*h) F(VA_IL_GCH_FREE, void (*)(uintptr_t))(*h); *h = 0; }
static const char *cls_name(Obj o) { return o && *(void **)o ? F(VA_IL_CLASS_NAME, const char *(*)(void *))(*(void **)o) : ""; }
static int is_cls(Obj o, const char *n) { return o && !strcmp(cls_name(o), n); }
static void note_main(void) { if (!g_main_known) { g_main = pthread_self(); g_main_known = 1; } }
static int on_main(void) { return g_main_known && pthread_equal(g_main, pthread_self()); }

/* session + me; -1 = no session (vanilla) */
static dsnet_client *client(int *me) {
    mp_session *s = mp_game_session(); dsnet_client *c = s ? mp_client(s) : NULL;
    int id = c ? dsnet_player_id(c) : -1;
    if (me) *me = id;
    return id >= 0 ? c : NULL;
}
static int tracking(void) { return !g_bad && client(NULL) != NULL; }   /* keep masks up to date */
/* E5 (owner v0.1.20 PvP session: "a player must see only their own units and their vision, never the opponent's"): while a
   PvP match runs (pvp_game.c, weak), the per-player fog is on whatever the shared-fog rule says, a vision source counts
   for me when its unit is on MY team, and an enemy PvP unit (faction Player like mine) is shown only on my visible tiles.
   E5c rule "Enemy vision range" On: the tiles the enemy team sees are also shown visible (its units stay hidden there). */
int pvp_vision_my_team(void) __attribute__((weak_import));
int pvp_vision_team_of(const uint8_t g[16]) __attribute__((weak_import));
int pvp_vision_enemy_range(void) __attribute__((weak_import));
int pvp_vision_units(uint8_t (*g)[16], uint8_t *team, int max) __attribute__((weak_import));
static int pvp_team(void) { return pvp_vision_my_team ? pvp_vision_my_team() : 0; }
static int pvp_unit_team(const uint8_t g[16]) { return pvp_vision_team_of ? pvp_vision_team_of(g) : 0; }
static int filtering(void) { return (!g_shared || pvp_team()) && tracking(); }         /* change what the view shows */
/* A load or a map change frees the old RuntimeMapData: every cached VisionDataHandler is dropped and the view stays
   vanilla until a presenter call (SetDefaultVision / RefreshVision / OnRefreshHideVision) hands a live one again.
   (Loader lane 07:31: SIGBUS in rebuild <- decide <- EntityObjectView.SetVisible during the host's join-point reload.) */
static void drop_vh(void);
static void epoch_sync(void);
static void fog_reset(const char *why);
static int world_changing(void) {
    if (!busy() && !mp_game_load_pending()) return 0;
    epoch_sync();                                   /* a load starting: new epoch */
    drop_vh();
    return 1;
}

static int counts_for_me(dsnet_client *c, int me, const uint8_t g[16]) {
    int pt = pvp_team(), ut = pt ? pvp_unit_team(g) : 0;
    if (ut) return ut == pt;                   /* E5: PvP unit: my team's only */
    int o = dsnet_owner_of(c, g);
    if (o == me || o == -1) return 1;          /* mine, or free / not a unit (buildings ...) */
    return dsnet_lent_to(c, g) == me;          /* lent to me; another player's or reserved: no */
}

/* ------------------------------------------------------------------ bitmaps */
static int idx(V2I p) { return (p.x >= 0 && p.y >= 0 && p.x < DIM && p.y < DIM) ? p.y * DIM + p.x : -1; }
static int bit(const uint64_t *b, int i) { return b && i >= 0 && (b[i >> 6] >> (i & 63) & 1); }
static void setb(uint64_t *b, int i) { b[i >> 6] |= 1ULL << (i & 63); }
static void clrb(uint64_t *b, int i) { b[i >> 6] &= ~(1ULL << (i & 63)); }
static MapFog *mapfog(int map) {
    if (map < 0 || map >= NMAP) return NULL;
    MapFog *m = &M[map];
    if (!m->vis) { m->vis = calloc(WORDS, 8); m->seen = calloc(WORDS, 8); m->evis = calloc(WORDS, 8); }
    return (m->vis && m->seen && m->evis) ? m : NULL;
}
static void range_note(V2I p) {
    if (!g_logged_range) { g_logged_range = 1; rig_log("fog: tile (%d,%d) outside the %d x %d mask: left vanilla", p.x, p.y, DIM, DIM); }
}

/* ------------------------------------------------------------------ IL2CPP collection readers (validated) */
/* Il2CppArray: length at 0x18, data at 0x20. Dictionary: _entries 0x18, _count 0x20, _freeList 0x24, _freeCount 0x28.
   HashSet: _slots 0x18, _count 0x20, _lastIndex 0x24. List: _items 0x10, _size 0x18. Entries: hashCode int @0 (<0 = free). */
static int64_t arr_len(Obj a) { return a ? (int64_t)AT(a, 0x18, uintptr_t) : 0; }

static int layout_fail(const char *what, long a, long b) {
    g_bad = 1;
    rig_log("fog: layout check failed (%s: %ld vs %ld): per-player fog OFF for this run, vanilla fog", what, a, b);
    g_pending = 1;                                  /* redraw vanilla if anything was filtered */
    return -1;
}
/* number of live entries, or -1 (check failed) */
static int dict_live(Obj d, int stride, const char *what) {
    if (!d) return 0;
    Obj e = AT(d, 0x18, Obj); int n = AT(d, 0x20, int32_t), fc = AT(d, 0x28, int32_t), live = 0;
    if (n < 0 || fc < 0 || (n && (!e || n > arr_len(e)))) return layout_fail(what, n, (long)arr_len(e));
    for (int i = 0; i < n; i++) if (*(int32_t *)((char *)e + 0x20 + (int64_t)i * stride) >= 0) live++;
    if (live != n - fc) return layout_fail(what, live, n - fc);
    return live;
}
static int set_live(Obj h, int stride, const char *what) {
    if (!h) return 0;
    Obj s = AT(h, 0x18, Obj); int cnt = AT(h, 0x20, int32_t), last = AT(h, 0x24, int32_t), live = 0;
    if (cnt < 0 || last < 0 || (last && (!s || last > arr_len(s)))) return layout_fail(what, last, (long)arr_len(s));
    for (int i = 0; i < last; i++) if (*(int32_t *)((char *)s + 0x20 + (int64_t)i * stride) >= 0) live++;
    if (live != cnt) return layout_fail(what, live, cnt);
    return live;
}

/* ------------------------------------------------------------------ mask rebuild */
static int vh_ok(Obj vh, int map) {                  /* class + VisionDataHandler._mapData.MapType, every time (cheap) */
    static int logged;
    Obj md = vh ? AT(vh, 0x10, Obj) : NULL;
    if (is_cls(vh, "VisionDataHandler") && md && AT(md, 0x10, int32_t) == map) return 1;
    if (vh && !logged) { logged = 1; rig_log("fog: vision handler %s / map %d does not match map %d: left vanilla", cls_name(vh), md ? AT(md, 0x10, int32_t) : -1, map); }
    return 0;
}
static Obj vh_of_runtime(Obj rt) { return rt ? AT(rt, 0x48, Obj) : NULL; }   /* RuntimeMapData._vision */

static void add_vis(MapFog *m, V2I p, int seen) {
    int i = idx(p);
    if (i < 0) { range_note(p); return; }
    if (!bit(m->vis, i)) {
        setb(m->vis, i);
        if (m->vis_n == m->vis_cap) {
            int nc = m->vis_cap ? m->vis_cap * 2 : 4096; int32_t *nl = realloc(m->vis_list, (size_t)nc * 4);
            if (!nl) return;
            m->vis_list = nl; m->vis_cap = nc;
        }
        m->vis_list[m->vis_n++] = i;
    }
    if (seen) setb(m->seen, i);
}

static void add_evis(MapFog *m, V2I p) {               /* E5c */
    int i = idx(p);
    if (i < 0 || bit(m->evis, i)) return;
    setb(m->evis, i);
    if (m->evis_n == m->evis_cap) {
        int nc = m->evis_cap ? m->evis_cap * 2 : 4096; int32_t *nl = realloc(m->evis_list, (size_t)nc * 4);
        if (!nl) return;
        m->evis_list = nl; m->evis_cap = nc;
    }
    m->evis_list[m->evis_n++] = i;
}
static int evis_shown(const MapFog *m, int i) { return pvp_team() && pvp_vision_enemy_range && pvp_vision_enemy_range() && bit(m->evis, i); }
/* rebuild my_vis of `map` from vh (read only). 0 ok, -1 not possible (caller stays vanilla for this call). */
static void drop_vh(void) { for (int i = 0; i < NMAP; i++) gch_drop(&M[i].vh_h); if (filtering()) g_pending = 1; }   /* redraw after it */
static Obj vh_get(MapFog *m) { return m && m->vh_epoch == g_epoch ? gch_get(m->vh_h) : NULL; }
static void vh_set(MapFog *m, Obj vh) {
    if (m->vh_epoch == g_epoch && m->vh_h && gch_get(m->vh_h) == vh) return;
    gch_drop(&m->vh_h); m->vh_h = gch_new(vh); m->vh_epoch = g_epoch;
}
static int rebuild(int map, Obj vh) {
    MapFog *m = mapfog(map);
    int me; dsnet_client *c = client(&me);
    if (!m || !c || g_bad || world_changing() || !vh_ok(vh, map)) return -1;
    for (int k = 0; k < m->vis_n; k++) clrb(m->vis, m->vis_list[k]);
    m->vis_n = 0;
    for (int k = 0; k < m->evis_n; k++) clrb(m->evis, m->evis_list[k]);
    m->evis_n = 0; vh_set(m, vh); m->built_frame = rig_frames;

    Obj visions = AT(vh, 0x20, Obj), pvs = AT(vh, 0x28, Obj), tmp = AT(vh, 0x50, Obj);
    int nv = dict_live(visions, 0x20, "_visions Dictionary<Guid,VisionArea> stride 0x20"); if (nv < 0) return -1;
    int np = set_live(pvs, 24, "_playerVisions HashSet<Guid> stride 24"); if (np < 0) return -1;
    int nt = dict_live(tmp, 20, "_temporaryPlayerVisions Dictionary<Vector2Int,int> stride 20"); if (nt < 0) return -1;

    /* player-side guids; cnt = counts for me. Watcher: none is mine or lent to me -> all count. */
    Guid pg[1024]; char cnt[1024]; int npg = 0, nm = 0, own = 0;
    if (pvs) {
        Obj s = AT(pvs, 0x18, Obj); int last = AT(pvs, 0x24, int32_t);
        for (int i = 0; i < last && npg < 1024; i++) {
            char *e = (char *)s + 0x20 + (int64_t)i * 24;
            if (*(int32_t *)e < 0) continue;
            const uint8_t *g = (const uint8_t *)(e + 8);
            memcpy(&pg[npg], g, 16); cnt[npg++] = (char)counts_for_me(c, me, g);
            int pt = pvp_team(), ut = pt ? pvp_unit_team(g) : 0;
            if (ut ? ut == pt : (dsnet_owner_of(c, g) == me || dsnet_lent_to(c, g) == me)) own++;
        }
    }
    int was = m->watcher;
    if (npg) m->watcher = g_watch_rule && !own;          /* no player source at all (a load starting): keep the last state */
    if (m->watcher) memset(cnt, 1, (size_t)npg);
    for (int k = 0; k < npg; k++) nm += cnt[k];
    m->n_own = own;
    if (m->watcher != was) {
        rig_log("fog: player %d %s on map %d (%d of %d player sources mine or lent)", me,
                m->watcher ? "has no units: watches with every player's vision" : "has units again: own vision", map, own, npg);
        if (filtering()) g_pending = 1;                  /* tiles the refresh does not touch: full redraw next frame */
    }
    int nsrc = 0, ntiles = 0, nall = 0, first_area_checked = 0;
    if (visions && npg) {
        Obj ent = AT(visions, 0x18, Obj); int n = AT(visions, 0x20, int32_t);
        for (int i = 0; i < n; i++) {
            char *e = (char *)ent + 0x20 + (int64_t)i * 0x20;
            if (*(int32_t *)e < 0) continue;
            int k = 0;
            while (k < npg && memcmp(&pg[k], e + 8, 16)) k++;
            if (k == npg) continue;
            Obj area = *(Obj *)(e + 0x18);
            if (!area) continue;
            if (!first_area_checked) {
                first_area_checked = 1;
                if (!is_cls(area, "VisionArea")) return layout_fail("_visions value class is not VisionArea", 0, 0);
            }
            Obj list = AT(area, 0x20, Obj); if (!list) continue;
            Obj items = AT(list, 0x10, Obj); int sz = AT(list, 0x18, int32_t);
            if (sz < 0 || (sz && (!items || sz > arr_len(items)))) return layout_fail("VisionArea.Positions List size", sz, (long)arr_len(items));
            nall += sz;
            if (!cnt[k]) {                                  /* E5c: an enemy PvP source: its tiles in evis */
                int pt = pvp_team();
                if (pt && pvp_unit_team((const uint8_t *)&pg[k]) && pvp_unit_team((const uint8_t *)&pg[k]) != pt)
                    for (int j = 0; j < sz; j++) add_evis(m, *(V2I *)((char *)items + 0x20 + (int64_t)j * 8));
                continue;
            }
            for (int j = 0; j < sz; j++) add_vis(m, *(V2I *)((char *)items + 0x20 + (int64_t)j * 8), 1);
            nsrc++; ntiles += sz;
        }
    }
    if (tmp && nt) {
        Obj ent = AT(tmp, 0x18, Obj); int n = AT(tmp, 0x20, int32_t);
        for (int i = 0; i < n; i++) {
            char *e = (char *)ent + 0x20 + (int64_t)i * 20;
            if (*(int32_t *)e >= 0) { add_vis(m, *(V2I *)(e + 8), 0); nall++; }
        }
    }
    m->n_vis = m->vis_n; m->n_all = nall;
    if (!g_logged_layout) {
        g_logged_layout = 1;
        rig_log("fog: layout ok (map %d): _visions %d live, _playerVisions %d live (%d count for player %d), temporary tiles %d; "
                "%d of my sources, %d tiles", map, nv, np, nm, me, nt, nsrc, ntiles);
    }
    return 0;
}

/* ------------------------------------------------------------------ presenter cache (weak handles) */
static void cache_presenter(int map, Obj P) {
    MapFog *m = mapfog(map); if (!m) return;
    if (m->presenter_epoch == g_epoch && gch_get(m->presenter_h) == P) return;
    gch_drop(&m->presenter_h); m->presenter_h = gch_new(P); m->presenter_epoch = g_epoch;
}
static Obj presenter_of(int map) {                  /* this epoch's FogOfWarPresenter of `map`, or NULL */
    if (map < 0 || map >= NMAP || M[map].presenter_epoch != g_epoch) return NULL;
    Obj P = gch_get(M[map].presenter_h);
    return (P && is_cls(P, "FogOfWarPresenter") && AT(P, 0x20, int32_t) == map && AT(P, 0x10, Obj)) ? P : NULL;
}
static void cache_eop(int map, Obj P) {
    if (map < 0 || map >= NMAP) return;
    MapFog *m = &M[map];
    if (m->eop_epoch == g_epoch && gch_get(m->eop_h) == P) return;
    gch_drop(&m->eop_h); m->eop_h = gch_new(P); m->eop_epoch = g_epoch;
}
static Obj eov_of(int map) {                        /* the live EntityObjectView of `map` (View of this epoch's presenter), or NULL */
    if (map < 0 || map >= NMAP || M[map].eop_epoch != g_epoch) return NULL;
    Obj P = gch_get(M[map].eop_h);
    if (!P || !is_cls(P, "EntityObjectPresenter") || AT(P, 0x20, int32_t) != map) return NULL;   /* _targetMap */
    Obj V = AT(P, 0x10, Obj);                       /* ViewPresenter<T>.View */
    return (is_cls(V, "EntityObjectView") && AT(V, 0x10, Obj)) ? V : NULL;   /* _objectContainer */
}

/* ------------------------------------------------------------------ presenter hooks */
static void run_ctx(int ctx, int map, presenter_fn orig, Obj P, Obj d, void *mi) {
    int oc = g_ctx, om = g_ctx_map;
    g_ctx = ctx; g_ctx_map = map;
    orig(P, d, mi);
    g_ctx = oc; g_ctx_map = om;
}
static int presenter_map(Obj P) { return AT(P, 0x20, int32_t); }   /* FogOfWarPresenter._targetMap */
static Obj presenter_vh(Obj P) { return vh_of_runtime(AT(P, 0x30, Obj)); }   /* _runtimeData (IRuntimeDataReader) */

static void h_set_default(Obj P, Obj d, void *mi) {
    note_main();
    if (!P || !tracking()) { o_set_default(P, d, mi); return; }
    int map = presenter_map(P); MapFog *m = mapfog(map);
    epoch_sync(); fog_reset("map load");            /* a map (re)loads: objects of the last one are gone */
    cache_presenter(map, P);
    if (!m) { o_set_default(P, d, mi); return; }
    memset(m->seen, 0, WORDS * 8);                  /* reseed: LoadVisible tiles (shared visited) become my explored */
    if (rebuild(map, presenter_vh(P)) < 0) { o_set_default(P, d, mi); return; }
    m->seeded = 1;
    run_ctx(CTX_LOAD, map, o_set_default, P, d, mi);
}
static void h_refresh_vision(Obj P, Obj d, void *mi) {
    note_main();
    if (!P || !tracking()) { o_refresh_vision(P, d, mi); return; }
    int map = presenter_map(P);
    epoch_sync();
    cache_presenter(map, P);
    if (rebuild(map, presenter_vh(P)) < 0) { o_refresh_vision(P, d, mi); return; }
    run_ctx(CTX_REFRESH, map, o_refresh_vision, P, d, mi);
}
static void h_refresh_impl(Obj P, Obj d, void *mi) {
    note_main();
    if (!P || !tracking()) { o_refresh_impl(P, d, mi); return; }
    int map = presenter_map(P);
    epoch_sync();
    cache_presenter(map, P);
    if (rebuild(map, presenter_vh(P)) < 0) { o_refresh_impl(P, d, mi); return; }
    run_ctx(CTX_IMPL, map, o_refresh_impl, P, d, mi);
}

/* ------------------------------------------------------------------ view leaf hooks */
static void not_visited(Obj V, V2I p) { F(VA_FOGV_SET_NOT_VISITED, leaf_fn)(V, p, NULL); }

static void h_set_visible(Obj V, V2I p, void *mi) {
    MapFog *m = (g_ctx != CTX_NONE) ? mapfog(g_ctx_map) : NULL;
    int i = idx(p);
    if (!m || !filtering() || i < 0) { if (m && i < 0) range_note(p); o_set_visible(V, p, mi); return; }
    if (bit(m->vis, i) || evis_shown(m, i)) { o_set_visible(V, p, mi); return; }
    if (g_ctx == CTX_IMPL) {                        /* vanilla: visited tile in the new area -> SetVisible */
        if (bit(m->seen, i)) o_set_visible(V, p, mi); else not_visited(V, p);
        return;
    }
    if (bit(m->seen, i)) o_set_half(V, p, NULL); else not_visited(V, p);
}
/* SetHalfVisible and (Mac) LoadVisible: one rule, because on Windows both are one function body.
   CTX_LOAD: only LoadVisible runs (SetDefaultVision never calls SetHalfVisible) -> seed my explored, show as vanilla. */
static void half_like(leaf_fn orig, Obj V, V2I p, void *mi) {
    MapFog *m = (g_ctx != CTX_NONE) ? mapfog(g_ctx_map) : NULL;
    int i = idx(p);
    if (!m || i < 0) { if (m) range_note(p); orig(V, p, mi); return; }
    if (g_ctx == CTX_LOAD) { setb(m->seen, i); orig(V, p, mi); return; }
    if (!filtering()) { orig(V, p, mi); return; }
    if (bit(m->vis, i) || evis_shown(m, i)) o_set_visible(V, p, NULL);  /* cannot happen in vanilla flows (half = shared stack 0); safe */
    else if (bit(m->seen, i)) orig(V, p, mi);
    else not_visited(V, p);
}
static void h_set_half(Obj V, V2I p, void *mi) { half_like(o_set_half, V, p, mi); }
static void h_load_visible(Obj V, V2I p, void *mi) { half_like(o_load_visible, V, p, mi); }

/* ------------------------------------------------------------------ enemies (units hidden in my fog) */
/* EntityObjectPresenter shows/hides units through EntityObjectView.SetVisible(guid, bool). Player units (faction 1) and
   subfaction 2 are always shown in vanilla: passed through. Other units: visible only if vanilla says so AND my_vis
   has their tile. Each vanilla wish is remembered so a redraw (owner change, rule change) can re-decide it. A record keeps
   no view: a redraw calls the view of the live presenter (eov_of), and only for a unit still on the map. */
typedef struct { Guid g; int map, epoch, want, shown, used; } EntRec;
#define NENT 2048
static EntRec E[NENT];

static Obj dict_guid_get(Obj d, Guid g, int voff) {    /* Dictionary<Guid, X>, stride 0x20, value at voff */
    if (!d) return NULL;
    Obj ent = AT(d, 0x18, Obj); int n = AT(d, 0x20, int32_t);
    if (n < 0 || (n && (!ent || n > arr_len(ent)))) return NULL;
    for (int i = 0; i < n; i++) {
        char *e = (char *)ent + 0x20 + (int64_t)i * 0x20;
        if (*(int32_t *)e >= 0 && !memcmp(e + 8, &g, 16)) return (Obj)(e + voff);
    }
    return NULL;
}
static Obj unit_of(int map, Guid g) { Obj *p = (Obj *)dict_guid_get(units_dict(map), g, 0x18); return p ? *p : NULL; }
static int unit_tile(int map, Guid g, V2I *t) {        /* VectorExtensions.ToLogicalPosition: Math.Round(x - 0.5), half to even */
    float *v = (float *)dict_guid_get(pos_dict(map), g, 0x18);
    if (!v) return 0;
    t->x = (int)rint((double)(v[0] - 0.5f)); t->y = (int)rint((double)(v[1] - 0.5f));
    return 1;
}
static int always_shown(Obj u) {                        /* UnitEntity.get_Faction == 1 || get_SubFaction == 2 (fields read) */
    int pt = pvp_team();
    if (pt) { Guid g = ent_guid(u); int ut = pvp_unit_team((const uint8_t *)&g); if (ut && ut != pt) return 0; }   /* E5: an enemy PvP unit */
    Obj a = AT(u, 0x40, Obj), b = a ? AT(a, 0x10, Obj) : NULL, s = ATF(u, "Refactor", "UnitEntity", "<Data>k__BackingField", 0x50, Obj);
    int fac = b ? AT(b, 0x18, int32_t) : -1, sub = s ? AT(s, 0x34, int32_t) : -1;
    return fac == 1 || sub == 2 || fac < 0;            /* unreadable: leave vanilla */
}
static EntRec *ent_rec(Guid g, int make) {
    int h = (int)((g.lo ^ g.hi ^ (g.hi >> 29)) % NENT), freei = -1;
    for (int k = 0; k < NENT; k++) {
        EntRec *r = &E[(h + k) % NENT];
        if (r->used && !memcmp(&r->g, &g, 16)) return r;
        if (!r->used) { if (freei < 0) freei = (h + k) % NENT; break; }
    }
    if (!make) return NULL;
    if (freei < 0) { memset(E, 0, sizeof E); freei = h; }   /* full: forget all (only redraw precision is lost) */
    EntRec *r = &E[freei]; memset(r, 0, sizeof *r); r->g = g; r->used = 1;
    return r;
}
static void fog_reset(const char *why) {             /* new epoch: forget every cached game object */
    g_epoch++;
    memset(E, 0, sizeof E);
    for (int i = 0; i < NMAP; i++) { gch_drop(&M[i].presenter_h); gch_drop(&M[i].eop_h); gch_drop(&M[i].vh_h); M[i].seeded = 0; }
    rig_log("fog: view cache cleared (%s, epoch %d)", why, g_epoch);
}
static void epoch_sync(void) {                         /* main thread: session, scene, map or load changed -> new epoch */
    static void *k_sess, *k_cli; static int k_me = -1, k_scene = -1, k_map = -1, k_busy;
    mp_session *s = mp_game_session(); dsnet_client *c = s ? mp_client(s) : NULL;
    int me = c ? dsnet_player_id(c) : -1, sc = scene(), map = cur_map(), b = busy() || mp_game_load_pending();
    const char *why = ((void *)s != k_sess || (void *)c != k_cli || me != k_me) ? "session start or end"
                    : sc != k_scene ? "scene change" : map != k_map ? "map change" : (b && !k_busy) ? "load" : NULL;
    k_sess = s; k_cli = c; k_me = me; k_scene = sc; k_map = map; k_busy = b;
    if (why) fog_reset(why);
}
static int decide(int map, Guid g, int want) {         /* 1 = show */
    if (!want || !filtering()) return want;
    MapFog *m = mapfog(map); V2I t;
    Obj vh;
    if (world_changing() || !m || !(vh = vh_get(m))) return want;
    if (m->built_frame != rig_frames && rebuild(map, vh) < 0) return want;
    if (!unit_tile(map, g, &t)) return want;
    int i = idx(t);
    if (i < 0) { range_note(t); return want; }
    return bit(m->vis, i);
}
static void h_eov_set_visible(Obj V, Guid g, bool vis, void *mi) {
    int map;
    if (!tracking() || (map = cur_map()) < 0) { o_eov_set_visible(V, g, vis, mi); return; }
    Obj u = unit_of(map, g);
    if (!u || always_shown(u)) { o_eov_set_visible(V, g, vis, mi); return; }
    int show = decide(map, g, vis ? 1 : 0);          /* first: it may start a new epoch (clears E) */
    EntRec *r = ent_rec(g, 1);
    r->map = map; r->epoch = g_epoch; r->want = vis ? 1 : 0; r->shown = show;
    o_eov_set_visible(V, g, show ? true : false, mi);
}
static void h_eop_refresh_hide(Obj P, Obj d, void *mi) {   /* fresh mask before the presenter re-decides units */
    note_main();
    if (P && tracking()) {
        Obj rt = AT(P, 0x40, Obj);                      /* EntityObjectPresenter._runtimeData (RuntimeMapData) */
        int map = AT(P, 0x20, int32_t);                 /* EntityObjectPresenter._targetMap */
        epoch_sync();
        if (is_cls(P, "EntityObjectPresenter")) cache_eop(map, P);
        if (rt && AT(rt, 0x10, int32_t) == map) rebuild(map, vh_of_runtime(rt));   /* RuntimeMapData.MapType must match */
    }
    o_eop_refresh_hide(P, d, mi);
}

/* ------------------------------------------------------------------ redraw */
static void redraw_entities(int map) {
    int ep = g_epoch;
    for (int k = 0; k < NENT; k++) {
        EntRec *r = &E[k];
        if (!r->used || r->map != map || r->epoch != ep || !r->want) continue;
        if (!unit_of(map, r->g)) { r->want = 0; continue; }   /* left the map / removed: its object may be destroyed */
        int show = decide(map, r->g, 1);
        if (g_epoch != ep) return;                    /* a load started inside decide: E was cleared */
        if (show == r->shown) continue;
        Obj V = eov_of(map);                          /* live view only; none cached this epoch = no redraw */
        if (!V) return;
        r->shown = show; o_eov_set_visible(V, r->g, show ? true : false, NULL);
    }
}
static void redraw_now(void) {
    epoch_sync();
    int map = cur_map();
    if (map < 0 || busy() || mp_game_load_pending() || scene() != 2) return;   /* keep pending until the campaign runs */
    g_pending = 0;
    Obj P = presenter_of(map);
    if (P) {
        MapFog *m = mapfog(map);
        if (m && !g_bad && tracking() && rebuild(map, presenter_vh(P)) == 0) {
            int ctx = m->seeded ? CTX_REDRAW : CTX_LOAD;  /* never loaded under a session: seed my_seen now */
            if (!m->seeded) { memset(m->seen, 0, WORDS * 8); m->seeded = 1; }
            run_ctx(ctx, map, o_set_default, P, NULL, NULL);
        } else o_set_default(P, NULL, NULL);              /* vanilla redraw */
    }
    if (g_main_known) redraw_entities(map);
}
static void want_redraw(void) {
    g_pending = 1;
    if (on_main()) redraw_now();
}
/* CTX_REDRAW: same as a refresh, but LoadVisible must not reseed: half_like treats it as a normal explored check.
   (half_like seeds only in CTX_LOAD; in CTX_REDRAW it filters like CTX_REFRESH.) */

/* ------------------------------------------------------------------ blank view (owner 2026-10-18) */
/* Measured from the masks the leaves follow: per-player fog = my_vis tiles (temporary reveals included), shared = every
   player source's tiles. Report trigger for the crash reports (ds_modloader lane crashrep): the line starts with
   "ERROR [view_blank] view: nothing visible for". */
void ui_view_brief(float *x, float *y, int *follow, int *watching);   /* ui_game.c */
static double mono_s(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec + ts.tv_nsec / 1e9; }
static double b_since, b_next, b_last_log; static int b_logged;
static void log_report(const char *line) {             /* rig.log + the loader's dsload.log (Mac: dsl_log; Windows: not exported) */
    static void (*dl)(const char *, ...); static int looked;
    rig_log("%s", line);
    if (!looked) { looked = 1; dl = (void (*)(const char *, ...))dlsym(RTLD_DEFAULT, "dsl_log"); }
    if (dl) dl("multiplayer: %s", line);
}
static const char *fog_mode(const MapFog *m) {
    if (g_bad) return "vanilla (layout check failed)";
    if (g_shared) return "shared";
    return m->watcher ? "per player, watching (every player's vision)" : g_watch_rule ? "per player" : "per player (watcher rule off)";
}
static int blank_count(int map, MapFog **mo) {          /* visible tiles now, -1 = not measurable (no session, loading, vanilla) */
    MapFog *m = map >= 0 ? mapfog(map) : NULL; *mo = m;
    Obj vh = m ? vh_get(m) : NULL;
    if (!m || !client(NULL) || g_bad || scene() != 2 || busy() || mp_game_load_pending() || !vh) return -1;
    if (m->built_frame != rig_frames && rebuild(map, vh) < 0) return -1;
    return filtering() ? m->n_vis : m->n_all;
}
static void blank_check(void) {                        /* main thread, once a second */
    double t = mono_s();
    if (t < b_next) return;
    b_next = t + 1;
    int me, map = cur_map(); MapFog *m; client(&me);
    int n = blank_count(map, &m);
    if (n != 0) {
        if (b_logged && n > 0) rig_log("view: tiles visible again after %.0f s (map %d, %d visible tiles)", t - b_since, map, n);
        b_since = 0; b_logged = 0;
        return;
    }
    if (!b_since) b_since = t;
    if (b_logged || t - b_since < 5 || (b_last_log && t - b_last_log < 60)) return;
    b_logged = 1; b_last_log = t;
    float cx = 0, cy = 0; int fol = -1, wat = 0;
    ui_view_brief(&cx, &cy, &fol, &wat);
    char line[512];
    snprintf(line, sizeof line, "ERROR [view_blank] view: nothing visible for %.0f s (map %d, camera (%.1f, %.1f), follow target %d, "
             "own units %d, fog %s, visible tile count 0, all players' vision tiles %d, player %d%s)",
             t - b_since, map, cx, cy, fol, m->n_own, fog_mode(m), m->n_all, me, wat ? ", watching box shown" : "");
    log_report(line);
}

/* ------------------------------------------------------------------ API */
void mp_fog_set_shared(int on) {
    on = on ? 1 : 0;
    if (on == g_shared) return;
    g_shared = on;
    rig_log("fog: shared fog of war %s", on ? "on (vanilla)" : "off (per player)");
    want_redraw();
}
void mp_fog_owner_changed(void) { if (!g_shared && tracking()) want_redraw(); }
/* E5: enemy PvP units are faction Player, which the presenter shows always and never re-decides on vision changes: every
   frame each enemy PvP unit on this map is shown only on my visible tiles (view only: EntityObjectView.SetVisible of the
   live presenter of this epoch). When the match ends, the units hidden here are shown again. */
static int n_enemy_hidden, pvp_was, n_enemy_seen, n_enemy_novh, n_enemy_tile;
static int n_erec; static struct { int invis, shown; } erec[32];   /* test: each enemy's tile in my vision / shown (mpm_fog) */
static void pvp_enemy_pass(void) {
    int pt = pvp_team(), map = cur_map();
    if (!pt && !pvp_was) return;
    if (map < 0 || busy() || mp_game_load_pending() || scene() != 2 || !tracking()) return;
    Obj V = eov_of(map); if (!V) return;
    if (!pt) {                                          /* the match is over: show what this pass hid */
        pvp_was = 0;
        for (int k = 0; k < NENT; k++) { EntRec *r = &E[k];
            if (r->used && r->map == map && r->epoch == g_epoch && r->want == 2 && !r->shown && unit_of(map, r->g)) { o_eov_set_visible(V, r->g, true, NULL); r->shown = 1; } }
        return;
    }
    pvp_was = 1;
    uint8_t gl[32][16], tm[32]; int n = pvp_vision_units ? pvp_vision_units(gl, tm, 32) : 0, hid = 0;
    n_enemy_seen = n_enemy_novh = n_enemy_tile = 0; n_erec = 0;
    for (int i = 0; i < n; i++) {
        if (tm[i] == pt) continue;
        Guid g; memcpy(&g, gl[i], 16);
        if (!unit_of(map, g)) continue;
        { MapFog *mm = mapfog(map); V2I tt; n_enemy_seen++; if (!mm || !vh_get(mm)) n_enemy_novh++; if (!unit_tile(map, g, &tt)) n_enemy_tile++; }
        int show = decide(map, g, 1);
        if (n_erec < 32) { MapFog *mm = mapfog(map); V2I tt; int iv = mm && unit_tile(map, g, &tt) && idx(tt) >= 0 && bit(mm->vis, idx(tt)); erec[n_erec].invis = iv; erec[n_erec].shown = show; n_erec++; }
        EntRec *r = ent_rec(g, 1);
        if (r->map != map || r->epoch != g_epoch || r->want != 2 || r->shown != show) {
            r->map = map; r->epoch = g_epoch; r->want = 2; r->shown = show;
            Obj V2 = eov_of(map); if (!V2) return;           /* decide may start a new epoch */
            o_eov_set_visible(V2, g, show ? true : false, NULL);
        }
        hid += !show;
    }
    n_enemy_hidden = hid;
}
void mp_fog_frame(void) { note_main(); epoch_sync(); if (g_pending) redraw_now(); pvp_enemy_pass(); blank_check(); }   /* main thread, once per frame (rig_frame) */
char *mp_fog_state(int watch) {                        /* test (mpm_fog): watch 0/1 sets the watcher rule, -1 reads */
    if (watch >= 0 && watch != g_watch_rule) { g_watch_rule = watch; rig_log("fog: watcher rule %s (test)", watch ? "on" : "off"); g_pending = 1; }
    int map = cur_map(); MapFog *m = map >= 0 && map < NMAP ? &M[map] : NULL;
    char b[1000];
    snprintf(b, sizeof b, "{\"ok\":true,\"watch_rule\":%d,\"shared\":%d,\"bad\":%d,\"map\":%d,\"watcher\":%d,\"own\":%d,\"visible\":%d,\"all\":%d,"
             "\"blank_s\":%.0f,\"blank_logged\":%d,\"pvp_team\":%d,\"enemy_hidden\":%d,\"enemy_vis_tiles\":%d,\"eov\":%d,\"enemy_seen\":%d,\"enemy_novh\":%d,\"enemy_notile\":%d,\"filtering\":%d}", g_watch_rule, g_shared, g_bad, map, m ? m->watcher : -1, m ? m->n_own : -1,
             m ? m->n_vis : -1, m ? m->n_all : -1, b_since ? mono_s() - b_since : 0, b_logged, pvp_team(), n_enemy_hidden, m ? m->evis_n : -1, map >= 0 && eov_of(map) != NULL, n_enemy_seen, n_enemy_novh, n_enemy_tile, filtering());
    size_t L = strlen(b); if (L && b[L - 1] == '}') {                 /* + "enemies":[[in my vision, shown], ...] */
        int o = (int)L - 1; o += snprintf(b + o, sizeof b - (size_t)o, ",\"enemies\":[");
        for (int i = 0; i < n_erec && o < (int)sizeof b - 20; i++) o += snprintf(b + o, sizeof b - (size_t)o, "%s[%d,%d]", i ? "," : "", erec[i].invis, erec[i].shown);
        snprintf(b + o, sizeof b - (size_t)o, "]}");
    }
    return strdup(b);
}

void mp_fog_install(void) {
    int bad = 0;
    bad |= rig_hook(VA_FOGP_SET_DEFAULT, (void *)h_set_default, (void **)&o_set_default, "FogOfWarPresenter.SetDefaultVision");
    bad |= rig_hook(VA_FOGP_REFRESH_VISION, (void *)h_refresh_vision, (void **)&o_refresh_vision, "FogOfWarPresenter.RefreshVision");
    bad |= rig_hook(VA_FOGP_REFRESH_IMPL, (void *)h_refresh_impl, (void **)&o_refresh_impl, "FogOfWarPresenter.RefreshImplementedArea");
    bad |= rig_hook(VA_FOGV_SET_VISIBLE, (void *)h_set_visible, (void **)&o_set_visible, "FogOfWarView.SetVisible");
    bad |= rig_hook(VA_FOGV_SET_HALF, (void *)h_set_half, (void **)&o_set_half, "FogOfWarView.SetHalfVisible");
#ifndef _WIN32   /* Windows: LoadVisible and SetHalfVisible are one body; the SetHalfVisible hook covers both */
    bad |= rig_hook(VA_FOGV_LOAD_VISIBLE, (void *)h_load_visible, (void **)&o_load_visible, "FogOfWarView.LoadVisible");
#else
    o_load_visible = o_set_half;
#endif
    if (bad) {   /* a leaf without its presenter (or the reverse) would show wrong tiles: run vanilla */
        g_bad = 1; rig_log("fog: a fog hook failed: per-player fog OFF (vanilla)");
    }
    int ebad = 0;
    ebad |= rig_hook(VA_EOV_SET_VISIBLE, (void *)h_eov_set_visible, (void **)&o_eov_set_visible, "EntityObjectView.SetVisible");
    ebad |= rig_hook(VA_EOP_REFRESH_HIDE, (void *)h_eop_refresh_hide, (void **)&o_eop_refresh_hide, "EntityObjectPresenter.OnRefreshHideVision");
    if (ebad) rig_log("fog: an entity hook failed: enemies use vanilla visibility");
    rig_log("fog: installed (%s)", bad ? "inactive" : "per-player fog available");
}
