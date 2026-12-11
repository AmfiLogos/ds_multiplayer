// mp_game: real game binding of mp_core (build 25846389, arm64). Dylib only; see mp_game.h for the
// functions the determinism lane must expose, MP_NOTES.md for the design.
#include "mp_api.h"
#include "mp_dlsym.h"
#include "mp_game.h"
#include "mp_bridge.h"
#include "mp.h"
#include "ord_api.h"
#include "trn.h"
#include "mp_steam.h"
#include "ds_i18n.h"
#define DSMC_TR(s) TR(s)                             /* ds_modcheck.h: the guest's mod-mismatch text in the player's language */
#include "net/ds_modcheck.h"                         /* wrong-modset text (launcher lane, header only) */
#include "mpmenu.h"                                  /* MPM_END_* (why a session ended, for the menu's logic) */
#include "mp_owners_pick.h"                          /* which saved owner table goes with the hosted world */
#include <time.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <dirent.h>
#include <dlfcn.h>

/* GameSpeedSetting (TypeDefIndex 6123): _gameSpeed +0x10, _requestedGameSpeed +0x14,
   _pauseReasons Dictionary<GamePauseReason,int> +0x18, _gameSpeedLockCount +0x20 */
#define VA_GS_SETSPEED   0xD24114   /* bool SetSpeed(GameSpeed speed, SwitchPauseState pauseState) */
#define VA_GS_ADDPAUSE   0xD24848   /* bool AddPauseReason(GamePauseReason reason) */
#define VA_GS_REMPAUSE   0xD249BC   /* bool RemovePauseReason(GamePauseReason reason) */
enum { PS_ROLLBACK = 0, PS_ABSOLUTE = 1 };   /* SwitchPauseState */

#define MP_SAVE_NAME "mp_sync"
#define TI_QUIT_TITLE_REQ   0x6652F28   /* QuitToTitleSceneRequested */
#define VA_QUIT_TITLE_CTOR  0xD61E50    /* .ctor(bool autoSaveBeforeQuit) */
/* Steamworks.NET (in GameAssembly): NativeMethods.SteamAPI_ManualDispatch_GetNextCallback, the P/Invoke wrapper.
   Only the fallback when the name lookup fails (steamcb_find): IL2CPP inlined it into CallbackDispatcher.RunFrame
   (0x1167898), which reads the wrapper's native-function slot itself, so a hook on this address never runs. */
#define VA_STEAM_GETNEXT 0x1141AAC  /* bool (HSteamPipe pipe, IntPtr pCallbackMsg) */
/* SystemMenuView.QuitToTitleSceneCallback: the confirmed "Quit to title" (UIInput 0x5c on the view's stream +0x28) */
#define VA_QUIT_TO_TITLE 0xF2F234

static mp_config cfg;
static int cfg_ok, start_failed;
static mp_session *S;
/* lan_v9: +1 per started session. A rejoin's new session can get the freed one's address (malloc reuse), so "the
   session pointer changed" misses it and per-session order handlers stay unregistered (run 49: the rejoined guest
   ignored every ui order). Lanes compare this instead. */
static unsigned S_gen;
unsigned mp_game_session_gen(void) { return S_gen; }
static int hooks_done, steam_ok = -1;     /* steam_ok: -1 not tried, 0 no (retried every 2 s), 1 libsteam_api found + logged on */
static double steam_next_try;
static int ended, quit_pending;           /* ended: MP_STEAM_ENDED until mp_steam_ack */
static int played;                        /* this session reached a running campaign (stock quit = leave) */
static double mono_ms(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6; }
static char ended_msg[512]; static int ended_code;   /* ended_code: MPM_END_* (the text is in the player's language) */
static uint64_t join_lobby_id;
static dsnet_steam_host *steam_host;
static dsnet_steam_join *steam_join;      /* joiner: waiting for the Steam bridge's local port */
static Obj gs_seen;                 /* last GameSpeedSetting seen by a hook */
static int showing;                 /* show_speed is calling the original */
static int host_reload;             /* host: reload its own join-point save after this frame (see g_ready) */

static bool (*o_setspeed)(Obj, int, int, void *);
static bool (*o_addpause)(Obj, int, void *);
static bool (*o_rempause)(Obj, int, void *);

static Obj speed_setting(void) { Obj s = mf ? ATF(mf, "Refactor.Main", "MainFlow", "_campaignSetting", 0xD8, Obj) : NULL; return s ? AT(s, 0x10, Obj) : NULL; }
/* Not ready = loading (join, resync, host reload) or title: the load flow's own SetSpeed / pause calls stay local.
   Before 2026-10-12 they became this player's votes and left both peers paused after a resync. */
static int pass_through(void) { return !S || showing || mp_is_applying(S) || rig_det_in_sim() || !rig_det_mp_ready() || host_reload; }

/* ---------------------------------------------------------------- speed / pause hooks */
/* The speed bar, hotkeys and SetGameSpeedRequested / ChangeGameSpeedRequested all end in SetSpeed.
   From the UI it becomes a vote and the local setting is left alone; mp's show_speed sets it on
   every peer at the same step. */
static bool h_setspeed(Obj gs, int speed, int ps, void *mi) {
    gs_seen = gs;
    if (pass_through()) return o_setspeed(gs, speed, ps, mi);
    if (mp_is_spectator(S)) { rig_log("mp: spectator: SetSpeed ignored (no votes)"); return false; }   /* hotkeys too: nothing changes */
    rig_log("mp: local SetSpeed(%s, %s) -> vote", mp_speed_name(speed, 0), ps == PS_ABSOLUTE ? "absolute pause" : "toggle");
    if (speed == 0) {
        if (ps == PS_ABSOLUTE) mp_vote_pause(S, 1);
        else mp_toggle_pause(S);
    } else {
        mp_stats st; mp_get_stats(S, &st);
        mp_vote_speed(S, speed);
        if (st.paused) mp_vote_pause(S, 0);                  /* picking a speed also un-pauses, like the game */
    }
    return false;
}
static bool h_addpause(Obj gs, int reason, void *mi) {
    gs_seen = gs;
    if (pass_through()) return o_addpause(gs, reason, mi);
    rig_log("mp: local AddPauseReason(%d)", reason);
    switch (reason) {
    case MP_PAUSE_USER: mp_vote_pause(S, 1); return false;
    case MP_PAUSE_ESSENTIAL_POPUP: case MP_PAUSE_POPUP_TIMELOCK: case MP_PAUSE_CONSECRATION:
        mp_popup_pause(S, reason, 1); return false;          /* never pauses locally; a vote if allow_pause */
    default: return o_addpause(gs, reason, mi);             /* CheatConsole, Loading: local only */
    }
}
static bool h_rempause(Obj gs, int reason, void *mi) {
    gs_seen = gs;
    if (pass_through()) return o_rempause(gs, reason, mi);
    rig_log("mp: local RemovePauseReason(%d)", reason);
    switch (reason) {          /* also removed locally: the add may have been local (before the lock); harmless if absent */
    case MP_PAUSE_USER: mp_vote_pause(S, 0); { int sh = showing; showing = 1; o_rempause(gs, reason, mi); showing = sh; } return false;
    case MP_PAUSE_ESSENTIAL_POPUP: case MP_PAUSE_POPUP_TIMELOCK: case MP_PAUSE_CONSECRATION:
        mp_popup_pause(S, reason, 0); { int sh = showing; showing = 1; o_rempause(gs, reason, mi); showing = sh; } return false;
    default: return o_rempause(gs, reason, mi);
    }
}

/* ---------------------------------------------------------------- accepted Steam invites (steamaccept, 2026-10-20)
   Every callback the game's Steam dispatcher takes. The game registers no lobby/invite callbacks, so
   GameLobbyJoinRequested (333) / GameRichPresenceJoinRequested (337) would be dropped: hand them to dsnet_steam.
   The game's CallbackDispatcher.RunFrame has the P/Invoke wrapper of SteamAPI_ManualDispatch_GetNextCallback inlined:
   it loads the wrapper's lazily filled static slot (the native libsteam_api function) and calls it directly (Mac
   RunFrame 0x1167c3c / 0x1167c68 read slot 0x696eb38; Windows 0xe317db reads 0x51f3a78). Until v0.1.19 we hooked the
   wrapper (never called: no invite ever arrived). Now the SLOT holds cb_wrap: a data write, no code hook.
   The slot is found by name (NativeMethods.SteamAPI_ManualDispatch_GetNextCallback -> its methodPointer = the wrapper ->
   its first slot load), the rv() address of the wrapper only when the name fails; both decoded the same way.
   The game fills the slot at its first Steam frame; steamcb_frame (main thread, like RunFrame) swaps it then, and
   again if anything ever writes another function there (that one becomes the original). */
typedef struct { int32_t user, id; uint8_t *param; int32_t cub; } steam_cbmsg;   /* CallbackMsg_t */
typedef bool (*steam_getnext_fn)(int32_t pipe, void *msg);                        /* T2: bool, never int */
static void **cb_slot;                    /* the slot in GameAssembly's data */
static int cb_state;                      /* 0 not looked up, 1 found, -1 not found (log once, invites only by +connect_lobby) */
static const char *cb_by = "";            /* "name" / "rv" */
static steam_getnext_fn cb_orig;          /* the native function the game put in the slot */
static uint64_t cb_total, cb_fed, cb_swaps;
static bool cb_wrap(int32_t pipe, void *msg) {
    steam_getnext_fn o = cb_orig;
    bool r = o ? o(pipe, msg) : false;
    if (r && msg) {
        steam_cbmsg *m = msg;
        cb_total++;
        if (m->id == 333 || m->id == 337) { cb_fed++; dsnet_steam_feed_callback(m->id, m->param, m->cub); }
    }
    return r;
}
/* the wrapper's first load of a static pointer slot (the cached native function): arm64 adrp + ldr x, [x, #imm];
   x64 mov rax, [rip + disp32]. NULL when the code does not look like that (a game update changed it). */
static void **slot_of_wrapper(const uint8_t *fn) {
    if (!fn) return NULL;
#if defined(__aarch64__)
    const uint32_t *w = (const uint32_t *)fn;
    for (int i = 0; i < 24; i++) {
        uint32_t a = w[i], b = w[i + 1];
        if ((a & 0x9F000000u) != 0x90000000u) continue;                          /* adrp */
        if ((b & 0xFFC00000u) != 0xF9400000u || ((b >> 5) & 31) != (a & 31)) continue;   /* ldr Xt, [Xn(adrp's), #imm*8] */
        int64_t imm = (int64_t)(((a >> 29) & 3) | (((a >> 5) & 0x7FFFF) << 2));
        imm = (imm << 43) >> 43;                                                  /* 21-bit signed page count */
        uintptr_t page = ((uintptr_t)(w + i) & ~(uintptr_t)0xFFF) + (uintptr_t)(imm * 4096);
        return (void **)(page + ((b >> 10) & 0xFFF) * 8);
    }
#elif defined(__x86_64__) || defined(_M_X64)
    for (int i = 0; i < 64; i++)
        if (fn[i] == 0x48 && fn[i + 1] == 0x8B && fn[i + 2] == 0x05) {           /* mov rax, [rip + disp32] */
            int32_t d; memcpy(&d, fn + i + 3, 4);
            return (void **)(fn + i + 7 + d);
        }
#endif
    return NULL;
}
static int slot_sane(void **s) { return s && (uintptr_t)s > ds_base && (uintptr_t)s - ds_base < ((uintptr_t)192 << 20); }   /* inside GameAssembly */
void *class_by_name(const char *ns, const char *name);      /* mpmenu.c */
static void steamcb_find(void) {
    void *k = class_by_name("Steamworks", "NativeMethods");
    void *mi = k ? F(0x6F8C1C, void *(*)(void *, const char *, int))(k, "SteamAPI_ManualDispatch_GetNextCallback", 2) : NULL;
    void **by_name = mi ? slot_of_wrapper(*(const uint8_t **)mi) : NULL;           /* MethodInfo->methodPointer = the wrapper */
    void **by_rv = slot_of_wrapper((const uint8_t *)(ds_base + rv(VA_STEAM_GETNEXT)));
    if (slot_sane(by_name)) { cb_slot = by_name; cb_by = "name"; }
    else if (slot_sane(by_rv)) { cb_slot = by_rv; cb_by = "rv"; }
    cb_state = cb_slot ? 1 : -1;
    if (cb_slot) rig_log("mp: Steam callback slot at +0x%lx (found by %s%s): accepted invites come through it", (unsigned long)((uintptr_t)cb_slot - ds_base),
                         cb_by, slot_sane(by_name) && slot_sane(by_rv) && by_name != by_rv ? "; the rv() table says otherwise" : "");
    else rig_log("mp: Steam callback slot NOT found (method %s): accepted invites only work through +connect_lobby", mi ? "found, code changed" : "not found");
}
/* test (mp_test_steamcb only): a native GetNextCallback with a fixed queue: PersonaStateChange 304, UserStatsReceived
   1101, GameLobbyJoinRequested 333 (lobby, friend), UserStatsStored 1102 (the stock ones must reach the game unchanged) */
static const int test_ids[] = { 304, 1101, 333, 1102 };
static uint8_t test_bufs[4][24]; static uint8_t *test_param[4]; static int test_q; static uint64_t test_lobby;
static bool test_getnext(int32_t pipe, void *msg) {
    (void)pipe;
    if (test_q >= 4) return false;
    int i = test_q++; steam_cbmsg *m = msg;
    memset(test_bufs[i], 0, sizeof test_bufs[i]);
    if (test_ids[i] == 333) { uint64_t fr = 76561190000000001ULL; memcpy(test_bufs[i], &test_lobby, 8); memcpy(test_bufs[i] + 8, &fr, 8); }
    test_param[i] = test_bufs[i];
    m->user = 1; m->id = test_ids[i]; m->param = test_bufs[i]; m->cub = test_ids[i] == 333 ? 16 : 12;
    return true;
}
static void steamcb_frame(void) {
    if (!cb_state) steamcb_find();
    if (cb_state != 1) return;
    void *cur = __atomic_load_n(cb_slot, __ATOMIC_ACQUIRE);
    if (!cur || cur == (void *)cb_wrap) return;                                   /* not filled yet (no Steam frame) / ours */
    cb_orig = (steam_getnext_fn)cur;
    __atomic_store_n(cb_slot, (void *)cb_wrap, __ATOMIC_RELEASE);
    cb_swaps++;
    rig_log("mp: Steam callbacks now pass through the multiplayer mod (slot swap %llu)", (unsigned long long)cb_swaps);
}

/* ---------------------------------------------------------------- the world's save lives only on the host (owner 2026-10-13)
   The join-point save travels as mp_sync.json: the game can only load a file in Saves/ whose stem equals its SaveName.
   Every peer deletes that file once its load is done, so it never stays in a save list (or in "Continue").
   A guest never writes a save of an mp world: CampaignSaveLoader.Save (manual save, autosave, save-before-exit; the
   transitions lane already stops guest autosaves earlier) returns false on a guest and while its mp world is loaded. */
#define VA_SAVE        0x814890     /* bool CampaignSaveLoader.Save(string campaignName, bool isAutoSave, string displayName) */
#define VA_TRYREFRESH  0x812AB8     /* void CampaignSaveLoader.TryRefreshSave() */
#define VA_KEEPONLY    0x814E88     /* bool CampaignSaveLoader.KeepOnlyRetainedCampaignSave(Guid campaignGuid, string retainedSaveName) */
static bool (*o_save_ref)(Obj, Obj, bool, Obj, void *);
static bool (*o_save_v2)(Obj, Obj, bool, Obj, Obj, void *);
static bool (*o_keeponly)(Obj, uint64_t, uint64_t, Obj, void *);
static int guest_world;             /* this copy runs a world it received from a host (until back on the title) */
static int sync_file_pending;       /* delete Saves/mp_sync.json once the load that reads it is done */
static int mp_saving;               /* host: inside the join-point save */
static uint64_t saves_blocked, sync_files_deleted, cache_refreshes;

static void sync_file_delete(const char *why) {
    char p[1400]; int n = 0;
    snprintf(p, sizeof p, "%s/data/Saves/%s.json", rig_dir, MP_SAVE_NAME); n += unlink(p) == 0;
    snprintf(p, sizeof p, "%s/data/Saves/%s.json.tmp", rig_dir, MP_SAVE_NAME); n += unlink(p) == 0;
    if (n) { sync_files_deleted++; rig_log("mp: %s.json deleted (%s)", MP_SAVE_NAME, why); }
    /* the save list's header cache (persistentDataPath/SaveHeaderCache.json + the loader's in-memory set) still names
       the file: CampaignSaveLoader.TryRefreshSave -> SaveLoadHelper.RefreshSaveCache drops missing files and rewrites it */
    Obj ld = mf ? ATF(mf, "Refactor.Main", "MainFlow", "_campaignSaveLoader", 0x180, Obj) : NULL;
    if (n && ld) { F(VA_TRYREFRESH, void (*)(Obj, void *))(ld, NULL); cache_refreshes++; }
}
/* Owners persist with the world (lead 2026-10-13): each host save of the campaign writes dsnet's owner tables to
   <data>/mp_owners/<campaign guid>.bin (outside Saves/, so the save list never shows it); the next host session of
   that campaign imports them (DSNET_OWNERS_LOAD commands, applied on every peer). Keyed by ClanDataContainer.CampaignGuid
   (CampaignDataContainer +0x50 -> +0x10), the same id the game's autosaves use. */
/* Keyed by campaign AND world tick (bug 2026-10-13, pair CD): keyed by campaign only, a host loading an OLDER save of
   the campaign (or a fresh copy of a test save) got the owner table of a later save, so the units were already owned
   and the guest's claims failed. Now a table is only restored into the exact world state it was saved with. */
static int owners_path(char *p, size_t n, int64_t t) {
    Obj c = cdc(); Obj clan = c ? AT(c, 0x50, Obj) : NULL;
    if (!clan || !rig_dir[0] || t < 0) return 0;
    char gs[40]; guid_str(AT(clan, 0x10, Guid), gs);
    snprintf(p, n, "%s/data/mp_owners/%s_%lld.bin", rig_dir, gs, (long long)t);
    return 1;
}
static void owners_store(void) {
    if (!S || !cfg.host) return;
    char p[1400]; if (!owners_path(p, sizeof p, tick())) return;   /* the world tick this save holds */
    dsnet_client *c = mp_client(S);
    size_t n = dsnet_export_owners(c, NULL, 0); if (!n) return;
    uint8_t *b = malloc(n); size_t m = dsnet_export_owners(c, b, n);
    char d[1400]; snprintf(d, sizeof d, "%s/data/mp_owners", rig_dir); mkdir(d, 0755);
    char tmp[1500]; snprintf(tmp, sizeof tmp, "%s.tmp", p);
    FILE *f = fopen(tmp, "wb");
    if (f && m == n) { fwrite(b, 1, n, f); fclose(f); rename(tmp, p); rig_log("mp: owners saved with the world (%zu bytes)", n); }
    else if (f) fclose(f);
    free(b);
}
static int owners_restored;
static void owners_restore(void) {
    if (owners_restored || !S || !cfg.host) return;
    owners_restored = 1;
    /* The loaded world's tick: the menu loads the save without det, so the campaign runs freely for a moment (about
       60-70 ticks seen) before the session locks it. The table saved at the highest tick <= now, however old
       (mp_owners_pick.h: claims come back after single-player play); a table from a LATER save of the campaign (the
       2026-10-13 bug) has a higher tick and is never taken. */
    int64_t now = tick();
    char p[1400]; if (!owners_path(p, sizeof p, 0)) return;
    char *us = strrchr(p, '_'), *sl = strrchr(p, '/'); if (!us || !sl || us < sl) return;
    char gs[64]; snprintf(gs, sizeof gs, "%.*s", (int)(us - sl - 1), sl + 1);            /* ".../mp_owners/<guid>_0.bin" */
    char dir[1400]; snprintf(dir, sizeof dir, "%s/data/mp_owners", rig_dir);
    int64_t best = mp_owners_pick(dir, gs, now);
    if (best < 0) { rig_log("mp: no saved owners for this world (now tick %lld)", (long long)now); return; }
    if (now - best > 1200)
        rig_log("mp: owners saved at tick %lld: the world was played %lld ticks without a session since; the claims come back",
                (long long)best, (long long)(now - best));
    owners_path(p, sizeof p, best);
    FILE *f = fopen(p, "rb"); if (!f) return;
    rig_log("mp: owners saved at tick %lld match this world (now %lld)", (long long)best, (long long)now);
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc((size_t)n); size_t got = fread(b, 1, (size_t)n, f); fclose(f);
    int rc = got == (size_t)n ? dsnet_import_owners(mp_client(S), b, (size_t)n) : -1;
    rig_log("mp: owners restored from the world (%ld bytes): rc %d", n, rc);
    free(b);
}
int fe_world_hub_any(void);                                 /* fe_game.c: a Foreign Expedition hub is open */
static uint64_t hub_saves_blocked;
static int h_save_block(bool is_auto) {
    if (!mp_saving && (guest_world || (S && !cfg.host))) {
        saves_blocked++;
        rig_log("mp: guest save blocked (%s): the world's save lives on the host", is_auto ? "auto" : "manual");
        return 1;
    }
    /* the hub is made new for each session from the map in the mod (fe_hub.c) and never saved, on the host too (owner
       2026-10-25: "Foreign Expedition Hub shouldn't create a local save as well"): autosave, manual save, save on exit.
       The join point and the checks save through mp_saving (mp_sync / mp_fullcheck, deleted after use). */
    if (!mp_saving && fe_world_hub_any()) {
        hub_saves_blocked++;
        rig_log("mp: hub save blocked (%s): the hub is never saved", is_auto ? "auto" : "manual");
        return 1;
    }
    return 0;
}
static bool h_save_ref(Obj ld, Obj name, bool is_auto, Obj disp, void *mi) {
    if (h_save_block(is_auto)) return false;
    bool ok = o_save_ref(ld, name, is_auto, disp, mi);
    if (ok && !mp_saving) owners_store();
    return ok;
}
static bool h_save_v2(Obj ld, Obj name, bool is_auto, Obj disp, Obj lease, void *mi) {
    if (h_save_block(is_auto)) return false;
    bool ok = o_save_v2(ld, name, is_auto, disp, lease, mi);
    if (ok && !mp_saving) owners_store();
    return ok;
}
/* a temporary save of the open world that the caller moves out of Saves/ or deletes at once (Foreign Expedition end,
   test reads): allowed in the hub, no owners table, no iron-mode cleanup. 1 ok. */
int mp_game_save_temp(const char *name) {
    mp_saving = 1; int ok = rig_save_campaign(name); mp_saving = 0;
    return ok;
}
/* In iron mode Save(isAutoSave = true) keeps ONLY the save just written and deletes the campaign's others: the
   join-point save must never delete the host's real saves (and mp_sync is deleted after the reload). */
static bool h_keeponly(Obj ld, uint64_t glo, uint64_t ghi, Obj name, void *mi) {
    if (mp_saving) { rig_log("mp: join-point save: iron-mode KeepOnlyRetainedCampaignSave skipped (host saves kept)"); return true; }
    return o_keeponly(ld, glo, ghi, name, mi);
}

/* Bug 2026-10-13 (pair IJ, return to base -> desync -> host reload hung on the title): the game deleted mp_sync.json
   between the reload being queued and the load reading it ("Save became unavailable before campaign transition",
   ErrorLog 03:02:06; our own delete never ran). In iron campaigns the map-change autosave cleans the campaign's other
   saves (KeepOnlyRetainedCampaignSave / CleanupAutoSaves), and mp_sync.json is one of them. Every game delete goes
   through CampaignSaveLoader.Delete(string name): mp_sync is never deleted by the game while a session or an mp load is
   pending (mp deletes it itself once the load is done). */
#define VA_SAVE_DELETE 0x815748     /* void CampaignSaveLoader.Delete(string campaignName) */
static void (*o_delete)(Obj, Obj, void *);
static uint64_t game_deletes_blocked;
static char test_race[16];          /* test: act right after the next host reload is queued (mp_test_race) */
static int is_sync_name(Obj name) {
    if (!name) return 0;
    int32_t n = AT(name, 0x10, int32_t); const uint16_t *c = (const uint16_t *)((char *)name + 0x14);
    static const char w[] = MP_SAVE_NAME;
    if (n != (int32_t)(sizeof w - 1)) return 0;
    for (int i = 0; i < n; i++) { uint16_t ch = c[i]; if (ch >= 'A' && ch <= 'Z') ch += 32; if (ch != (uint16_t)w[i]) return 0; }
    return 1;
}
static void h_delete(Obj ld, Obj name, void *mi) {
    if (name) {                                              /* Foreign Expedition: an original we applied results over */
        char nm[300]; int32_t n = AT(name, 0x10, int32_t); const uint16_t *ch = (const uint16_t *)((char *)name + 0x14); int k = 0;
        for (int i = 0; i < n && k < (int)sizeof nm - 1; i++) nm[k++] = ch[i] < 128 ? (char)ch[i] : '?';
        nm[k] = 0;
        if (mpx_save_keep(nm)) { rig_log("mp: the game wanted to delete %s (an original kept by the Foreign Expedition): kept", nm); return; }
    }
    if ((S || sync_file_pending || host_reload) && is_sync_name(name)) {
        game_deletes_blocked++;
        rig_log("mp: the game wanted to delete %s.json during a session / mp load: kept", MP_SAVE_NAME);
        return;
    }
    o_delete(ld, name, mi);
}

/* ---------------------------------------------------------------- faster mp loads (core_next lane_join, 2026-10-15)
   CampaignLoadingEventHandler.LoadCampaign (d__73 MoveNext 0xD7209C) ends with FinalizeCampaignLoad ->
   "LoadCampaign.FinalizeCompleted" -> WaitUntilGameStabilizes -> "LoadCampaign.Stabilized". That wait (d__103, constants
   at 0x57041B0: stable 0 / need 1.5 s / frame < 0.033 s / timeout 3.5 s) only counts unscaled frame time: it waits until
   1.5 s of frames each under 33 ms, else 3.5 s. No sim tick runs in it (the world is locked and mp_ready is false while
   the EventQueue coroutine runs), and its frame count already differs per machine, so ending it at once changes
   nothing a peer can see. The world is the same; only the view gets its first heavy frames without the delay.
   Only during an mp load (join point, guest load, resync, host reload): sync_file_pending, and only when this player turned
   on "Fast join" (cog row, mp_ui.json; on by default since owner 2026-10-17, Off = stock wait). Per player: each copy waits or not
   for its own load only; mp_ready / the resume vote already wait for the slowest peer. DSRIG_JOIN_FAST=0 / 1 forces it.
   The map-loading poll (while MapLoadingChecker.IsLoading: WaitForDefaultTicks = WaitForSecondsRealtime(3 x tick))
   polls every frame instead during an mp load. */
#define VA_LOAD_CHECKPOINT 0xD6F9FC  /* void CampaignLoadingEventHandler.LogLoadCheckpoint(string step, string extra, bool census) */
#define VA_STABILIZE_NEXT  0xD772A0  /* bool <WaitUntilGameStabilizes>d__103.MoveNext() (+0x10 state, +0x18 current) */
#define VA_DEFTICKS_NEXT   0xD7709C  /* bool <WaitForDefaultTicks>d__102.MoveNext() (+0x10 state, +0x18 current) */
static unsigned stab_skips, poll_frames;
static double load_t0;               /* first checkpoint of the current mp load (ms) */
static int fast_opt(void) {          /* this player's "Fast join" (ui_game.c, dlsym); env DSRIG_JOIN_FAST=0 / 1 wins */
    const char *e = getenv("DSRIG_JOIN_FAST");
    if (e && (e[0] == '0' || e[0] == '1')) return e[0] == '1';
    static int (*get)(void); static int looked;
    if (!looked) { looked = 1; get = (int (*)(void))dlsym(RTLD_DEFAULT, "ui_fast_join"); }
    return get ? get() != 0 : 1;   /* no UI: the default (on) */
}
static int fast_on(void) { return sync_file_pending && fast_opt(); }
static void (*o_checkpoint)(Obj, Obj, Obj, bool, void *);
static void h_checkpoint(Obj self, Obj step, Obj extra, bool census, void *mi) {
    if (sync_file_pending && step) {
        char s[96]; int32_t n = AT(step, 0x10, int32_t); const uint16_t *c = (const uint16_t *)((char *)step + 0x14);
        int k = 0; for (int i = 0; i < n && k < (int)sizeof s - 1; i++) s[k++] = c[i] < 128 ? (char)c[i] : '?';
        s[k] = 0;
        double now = mono_ms();
        if (!strcmp(s, "LoadCampaign.StartLoading") || !load_t0) load_t0 = now;
        rig_log("mp: load step %s (+%.0f ms)", s, now - load_t0);
    }
    o_checkpoint(self, step, extra, census, mi);
}
static bool (*o_stabilize)(Obj, void *);
static bool h_stabilize(Obj it, void *mi) {
    if (fast_on()) {
        AT(it, 0x10, int32_t) = -1;                          /* as at its own timeout: done */
        stab_skips++;
        rig_log("mp: load: stabilize wait skipped (mp load)");
        return false;
    }
    return o_stabilize(it, mi);
}
static bool (*o_defticks)(Obj, void *);
static bool h_defticks(Obj it, void *mi) {
    if (fast_on() && AT(it, 0x10, int32_t) == 0) {         /* first step: yield null (one frame) instead of the timer; */
        AT(it, 0x10, int32_t) = 1;                           /* the original's state 1 then ends it */
        AT(it, 0x18, Obj) = NULL;
        poll_frames++;
        return true;
    }
    return o_defticks(it, mi);
}
/* fastboot_mp (2026-10-17): the game's fade to black before an mp load. CampaignViewLoadHelper.CallFadeOut
   (<CallFadeOut>d__15.MoveNext 0xDB02B8, called by LoadCampaign before the save is read) starts ScreenFadeEffectView's
   fade (a view: SetLoadingRegion, PrepareFadeOut, ViewScreenFadeOutData) and then yields WaitUntil(IsFadeOutCompleted,
   +0x51): 0.8 s of frames. In an mp load (sync_file_pending, not ready) the wait ends after one frame instead; the fade
   goes on on screen and is over long before the world is built (1.4 s and more). No sim state changes: no tick runs in
   a load (det hold), the old world is replaced by the save, and the det streams come from the host's det state at the
   lock; the frame count of this wait already differs per machine. DSRIG_MP_FADE=1 keeps the stock wait.
   The world -> title -> world trip (MoveSceneToTitle) is NOT skipped: ClearOnSceneChange (CampaignEntityLoadHelper.
   ClearOnMapChange, ResourceLoader.ReleaseSceneAssets, SelectProcessor.Clear...) and the scene unload are what make
   the load start from a clean world; without them the old world's objects (on a desynced guest: different ones)
   would stay (ext/fastboot_mp/NOTES.md). */
#define VA_FADEOUT_NEXT 0xDB02B8     /* bool <CallFadeOut>d__15.MoveNext() (+0x10 state, +0x18 current) */
static unsigned fade_skips;
#ifdef __APPLE__
static int fade_skip_opt(void) { const char *e = getenv("DSRIG_MP_FADE"); return !(e && e[0] == '1'); }
static bool (*o_fadeout)(Obj, void *);
static bool h_fadeout(Obj it, void *mi) {
    int st = AT(it, 0x10, int32_t);
    bool r = o_fadeout(it, mi);
    if (r && st == 0 && AT(it, 0x10, int32_t) == 1 && sync_file_pending && !rig_det_mp_ready() && fade_skip_opt()) {
        AT(it, 0x18, Obj) = NULL;                            /* yield null (one frame) instead of the WaitUntil; */
        fade_skips++;                                        /* the original's state 1 then ends it */
        rig_log("mp: load: fade-out wait skipped (mp load)");
    }
    return r;
}
/* A hook added by fastboot_mp goes in only when the method starts with build 25846389's bytes on the reference build,
   or is explicitly present in the active build's RVA table (optional prologue0_0x<ref> / prologue1_0x<ref> guards)
   when rig_rv_on is active: a missing mapping or bad bytes = stock behaviour. */
static int hook_checked(uintptr_t va, uint32_t w0, uint32_t w1, void *repl, void **orig, const char *who) {
    if (rig_rv_on) {
        if (!rig_rv_has(va)) {
            rig_log("mp: %s not hooked: %#lx is not in build %s address table (stock behaviour)", who, (unsigned long)va, rig_game_build());
            return -1;
        }
        uintptr_t cur = rv(va);
        const volatile uint32_t *p = (const volatile uint32_t *)(ds_base + cur);
        if (!cur || p[0] == 0 || p[0] == 0xFFFFFFFFu || p[1] == 0 || p[1] == 0xFFFFFFFFu) {
            rig_log("mp: %s not hooked: %#lx -> %#lx invalid bytes %08x %08x on build %s (stock behaviour)",
                    who, (unsigned long)va, (unsigned long)cur, p[0], p[1], rig_game_build());
            return -1;
        }
        uint64_t exp0 = 0, exp1 = 0;
        char k0[32], k1[32];
        snprintf(k0, sizeof k0, "prologue0_%#lx", (unsigned long)va);
        snprintf(k1, sizeof k1, "prologue1_%#lx", (unsigned long)va);
        if ((rig_rv_param(k0, &exp0) && p[0] != (uint32_t)exp0) ||
            (rig_rv_param(k1, &exp1) && p[1] != (uint32_t)exp1)) {
            rig_log("mp: %s not hooked: %#lx -> %#lx bytes %08x %08x do not match build %s table guard (stock behaviour)",
                    who, (unsigned long)va, (unsigned long)cur, p[0], p[1], rig_game_build());
            return -1;
        }
        if (p[0] != w0 || p[1] != w1)
            rig_log("mp: %s build %s: %#lx -> %#lx prologue %08x %08x (ref %08x %08x, table-mapped)",
                    who, rig_game_build(), (unsigned long)va, (unsigned long)cur, p[0], p[1], w0, w1);
        return rig_hook(va, repl, orig, who);
    }
    const volatile uint32_t *p = (const volatile uint32_t *)(ds_base + rv(va));
    if (p[0] != w0 || p[1] != w1) { rig_log("mp: %s not hooked: its first bytes %08x %08x are not build %s's (stock behaviour)", who, p[0], p[1], RIG_BUILD); return -1; }
    return rig_hook(va, repl, orig, who);
}
#endif

/* Second guard: the last join-point save stays in memory until its load is done; if the load still lands on the
   title without a campaign (file gone, preflight failed), it is written again and re-queued (2 tries). */
static uint8_t *retry_json, *retry_det; static size_t retry_n, retry_dl;
static double pending_since; static int load_retries;
static void retry_keep(const uint8_t *det, size_t dl, const uint8_t *json, size_t n) {
    free(retry_json); free(retry_det);
    retry_json = malloc(n); memcpy(retry_json, json, n); retry_n = n;
    retry_det = malloc(dl); memcpy(retry_det, det, dl); retry_dl = dl;
    load_retries = 0; pending_since = 0;
}

/* Custom Modes (mp_api.h, PvP): tick, fingerprint and join-point blocks ("PVPB"). Nothing registered = no block.
   A round reset / match end: the host's join-point save is a stored snapshot (det state + JSON) instead of the world now
   (mpx_jp_override); it also moves the PvP state on (next round / off), so the blocks written below are the new ones. */
static size_t jp_blocks_size(int always) {
    size_t px = 0;
    for (int i = 0; i < mpx_jp_count(); i++) { size_t pl = mpx_jp_at(i)->size(); if (pl || always) px += 8 + pl; }
    return px;
}
static int jp_blocks_put(uint8_t *b, int always) {                  /* b = where the first block goes; -1 = a block came short */
    for (int i = 0; i < mpx_jp_count(); i++) {
        const mp_joinpoint *jp = mpx_jp_at(i); size_t pl = jp->size();
        if (!pl && !always) continue;
        uint32_t l32 = (uint32_t)pl; memcpy(b, jp->tag, 4); memcpy(b + 4, &l32, 4);
        if (jp->write(b + 8, pl) != pl) return -1;
        b += 8 + pl;
    }
    return 0;
}
/* ---------------------------------------------------------------- mp_game_api */
/* Host reload at the join point (MP_NOTES risk, confirmed 2026-10-12): the save drops in-progress tasks and
   snaps moving units to cells, so a loaded peer differs from the host's memory. The host therefore reloads
   its own save right after the upload; every peer then starts from the same loaded state. */
static uint8_t *host_det;
static int g_ready(void *u) { (void)u; return !host_reload && rig_det_mp_ready(); }
static void g_tick(void *u) { (void)u; if (mpx_tick_frozen()) return; rig_det_sim_tick(); mpx_tick(); }
static void g_scope(void *u, int enter) { (void)u; rig_det_sim_scope(enter); }
static uint64_t g_fp(void *u) { (void)u; uint64_t h[4]; rig_world_hash(rig_det_sim_state(), h, NULL, NULL);
    uint64_t mix; return mpx_fp_mix(&mix) ? h[0] ^ (mix * 0x9E3779B97F4A7C15ULL) : h[0]; }
static int g_move(void *u, const uint8_t guid[16], int32_t x, int32_t y) {
    (void)u; Guid g; memcpy(&g, guid, 16);
    return rig_order_move(g, x, y);
}
static void g_show(void *u, int speed, int paused) {
    (void)u;
    Obj gs = speed_setting(); if (!gs) gs = gs_seen;
    if (!gs || !o_setspeed) return;
    showing = 1;
    if (paused) o_setspeed(gs, 0, PS_ABSOLUTE, NULL);
    else {
        /* The session runs: no local pause reason may hold the local speed at 0 (it drives animations). A popup or
           the Esc / lobby menu opened before the lock added its reason locally; its later removal became a vote. */
        if (o_rempause) {
            static const int reasons[] = { MP_PAUSE_USER, MP_PAUSE_ESSENTIAL_POPUP, MP_PAUSE_POPUP_TIMELOCK, MP_PAUSE_CONSECRATION };
            for (int i = 0; i < 4; i++) o_rempause(gs, reasons[i], NULL);
        }
        o_setspeed(gs, speed, PS_ROLLBACK, NULL);
    }
    showing = 0;
    /* Tell the view, as SystemEventHandler does after its own SetSpeed: ViewIntData(0x431, effective speed) to the
       ViewUpdateDispatcher (mf+0x78). EntityObjectPresenter.OnGameSpeedChanged then sets every unit Animator's speed
       (UnitGraphic.ChangeGameSpeed), FX and paths follow. Without it the host's animators kept the speed of the last
       stock change (0 from the pause before the lock): units slid without walking, dead monsters never fell. */
    Obj vd = mf ? AT(mf, 0x78, Obj) : NULL;
    if (vd) {
        Obj d = obj_new(0x6656D48);                                                       /* ViewIntData */
        F(0xE33AA8, void (*)(Obj, int, int, void *))(d, 0x431, AT(gs, 0x10, int32_t), NULL);
        F(0xE5AC14, void (*)(Obj, Obj, void *))(vd, d, NULL);                             /* ViewUpdateDispatcher.AddViewUpdateCall */
    }
}

/* save = u32 det_len, det state, game save JSON */
/* PvP snapshot (host): the same save as a join point, kept in memory by the caller; nothing is uploaded or reloaded. */
int mp_game_snapshot(uint8_t **det, size_t *dl, uint8_t **json, size_t *jn) {
    mp_saving = 1;
    int saved = rig_save_campaign(MP_SAVE_NAME);
    mp_saving = 0;
    if (!saved) return -1;
    char p[1400]; snprintf(p, sizeof p, "%s/data/Saves/%s.json", rig_dir, MP_SAVE_NAME);
    FILE *f = fopen(p, "rb"); if (!f) return -1;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    *dl = rig_det_state_size(); *det = malloc(*dl); rig_det_state_get(*det);
    *json = malloc((size_t)n); *jn = fread(*json, 1, (size_t)n, f); fclose(f);
    if (*jn != (size_t)n) { free(*det); free(*json); return -1; }
    return 0;
}
static int g_save_override(uint8_t **data, size_t *len) {
    const uint8_t *od, *oj; size_t odl, ojn;
    if (!mpx_jp_override(&od, &odl, &oj, &ojn)) return 0;
    if (odl != rig_det_state_size()) { rig_log("mp: pvp snapshot det size %zu, want %zu", odl, rig_det_state_size()); return -1; }
    char p[1400], tmp[1500]; snprintf(p, sizeof p, "%s/data/Saves/%s.json", rig_dir, MP_SAVE_NAME); snprintf(tmp, sizeof tmp, "%s.tmp", p);
    FILE *f = fopen(tmp, "wb"); if (!f) return -1;
    fwrite(oj, 1, ojn, f); fclose(f); rename(tmp, p);                 /* the host reloads this file after the upload */
    size_t px = jp_blocks_size(1);
    uint32_t dl = (uint32_t)odl;
    uint8_t *b = malloc(4 + dl + px + ojn);
    memcpy(b, &dl, 4); memcpy(b + 4, od, dl);
    if (jp_blocks_put(b + 4 + dl, 1) < 0) { free(b); return -1; }
    memcpy(b + 4 + dl + px, oj, ojn);
    *data = b; *len = 4 + dl + px + ojn;
    free(host_det); host_det = malloc(dl); memcpy(host_det, od, dl); host_reload = 1;
    retry_keep(od, dl, oj, ojn);
    rig_log("mp: join point sends the PvP snapshot (%zu bytes)", *len);
    return 1;
}
static int g_save(void *u, uint8_t **data, size_t *len) {
    (void)u;
    { int o = g_save_override(data, len); if (o) return o > 0 ? 0 : -1; }
    mp_saving = 1;
    int saved = rig_save_campaign(MP_SAVE_NAME);
    mp_saving = 0;
    if (!saved) { rig_log("mp: CampaignSaveLoader.Save failed"); return -1; }
    char p[1400]; snprintf(p, sizeof p, "%s/data/Saves/%s.json", rig_dir, MP_SAVE_NAME);
    if (cfg.host) mpx_world_build(p, MP_SAVE_NAME);              /* Custom Modes: Foreign Expedition hub build, PvP own-units world */
    FILE *f = fopen(p, "rb"); if (!f) return -1;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    uint32_t dl = (uint32_t)rig_det_state_size();
    /* mod blocks (mp_api joinpoint, PvP "PVPB"): tag, u32 len, bytes; between the det state and the JSON (JSON starts with '{') */
    size_t px = jp_blocks_size(0);
    uint8_t *b = malloc(4 + dl + px + (size_t)n);
    memcpy(b, &dl, 4);
    rig_det_state_get(b + 4);
    if (px && jp_blocks_put(b + 4 + dl, 0) < 0) { fclose(f); free(b); return -1; }
    size_t got = fread(b + 4 + dl + px, 1, (size_t)n, f); fclose(f);
    if (got != (size_t)n) { free(b); return -1; }
    *data = b; *len = 4 + dl + px + (size_t)n;
    if (cfg.host) { free(host_det); host_det = malloc(dl); memcpy(host_det, b + 4, dl); host_reload = 1; }
    if (cfg.host) retry_keep(b + 4, dl, b + 4 + dl + px, (size_t)n);
    return 0;
}
static int g_load(void *u, const uint8_t *data, size_t len) {
    (void)u;
    uint32_t dl; if (len < 4) return -1;
    memcpy(&dl, data, 4);
    if (dl != rig_det_state_size() || 4 + (size_t)dl > len) { rig_log("mp: det state size %u, want %zu", dl, rig_det_state_size()); return -1; }
    size_t px = 0;                                   /* mod blocks (mp_api joinpoint), see g_save; in registration order */
    for (int i = 0; i < mpx_jp_count(); i++) {
        const mp_joinpoint *jp = mpx_jp_at(i);
        if (len >= 12 + (size_t)dl + px && !memcmp(data + 4 + dl + px, jp->tag, 4)) {
            uint32_t pl; memcpy(&pl, data + 8 + dl + px, 4);
            if (12 + (size_t)dl + px + pl > len) return -1;
            jp->read(data + 12 + dl + px, pl);
            px += 8 + (size_t)pl;
        } else jp->read(NULL, 0);
    }
    if (mp_moddata_refused(NULL, 0)) { rig_log("mp: join point save not loaded: the host's mod data files were refused"); return -1; }
    char dir[1400], p[1500], tmp[1600];
    snprintf(dir, sizeof dir, "%s/data/Saves", rig_dir); mkdir(dir, 0755);
    snprintf(p, sizeof p, "%s/%s.json", dir, MP_SAVE_NAME);
    snprintf(tmp, sizeof tmp, "%s.tmp", p);
    FILE *f = fopen(tmp, "wb"); if (!f) return -1;
    fwrite(data + 4 + dl + px, 1, len - 4 - dl - px, f); fclose(f);
    rename(tmp, p);
    rig_det_state_set(data + 4);                 /* applied at the auto-lock after the load */
    retry_keep(data + 4, dl, data + 4 + dl + px, len - 4 - dl - px);
    if (!cfg.host) guest_world = 1;
    int ok = rig_load_save_file(p);
    if (ok) sync_file_pending = 1; else sync_file_delete("load failed");
    return ok ? 0 : -1;
}

/* ---------------------------------------------------------------- lan_v10: partial resync + desync report (game side) */
static void g_fp4(void *u, uint64_t h[4]) { (void)u; rig_world_hash(rig_det_sim_state(), h, NULL, NULL); }
static void g_fp_step(void *u, uint32_t step) { (void)u; rig_snap_ring_put(step); }
static uint64_t g_deep(void *u) { (void)u; return rig_deep_hash(); }
/* full-state check: the game's own save (CampaignSaveLoader.Save, guests allowed through mp_saving, iron-mode cleanup
   skipped), written as Saves/mp_fullcheck.json, read back, deleted (save list refreshed). One FNV hash per top-level
   section ("  \"Key\": ...", 2-space indent) and per second-level key (4 spaces), as "name hash" lines. Not compared
   (local to each player, not simulation): CampaignSaveHeader (the save's own time) and in CampaignSettingSaveData the
   GameSpeed, CameraSettingSaveData and CampaignUISettingSaveData (soak 2026-10-14: the camera differed at once), and
   PlayerUnitsSaveData/SkillLearnNotices = UnitSkillContainer._skillLearnNotices, the red dot on the unit panel's skill
   button: only EntitySummaryUIPresenter writes it (Observe / Clear for the units THIS player selects or opens the panel
   of) and reads it (HasSelectedLearnableSkillNotice); no sim code uses it (decomp 25846389: the notice interfaces are used
   by that presenter only; spawn / despawn only add / remove the unit's key, which SkillTrees also has). A guest's unit
   click made the next check differ and forced a full resync (lane dslock probe 2026-10-25). */
static int full_local(const char *top, const char *sub) {
    if (!strcmp(top, "CampaignSaveHeader")) return 1;
    if (!strcmp(top, "PlayerUnitsSaveData")) return !strcmp(sub, "SkillLearnNotices");
    return !strcmp(top, "CampaignSettingSaveData") && (!strcmp(sub, "GameSpeed") || !strcmp(sub, "CameraSettingSaveData") || !strcmp(sub, "CampaignUISettingSaveData"));
}
#define FULL_NAME "mp_fullcheck"
static int g_full(void *u, uint8_t **data, size_t *len) {
    (void)u;
    mp_saving = 1; int ok = rig_save_campaign(FULL_NAME); mp_saving = 0;
    char p[1400]; snprintf(p, sizeof p, "%s/data/Saves/%s.json", rig_dir, FULL_NAME);
    FILE *f = ok ? fopen(p, "rb") : NULL;
    if (!f) { rig_log("mp: full-state check: save failed"); return -1; }
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    char *j = malloc((size_t)n + 1); size_t got = fread(j, 1, (size_t)n, f); fclose(f); j[got] = 0;
    if (getenv("DSRIG_FULL_KEEP")) {                  /* tests: keep each check's save to diff the two peers' files */
        char d[1300], q[1500]; snprintf(d, sizeof d, "%s/data/fullcheck", rig_dir); mkdir(d, 0755);
        snprintf(q, sizeof q, "%s/%u.json", d, S ? mp_cur_step(S) : 0); rename(p, q);
    } else unlink(p);
    Obj ld = mf ? ATF(mf, "Refactor.Main", "MainFlow", "_campaignSaveLoader", 0x180, Obj) : NULL; if (ld) F(VA_TRYREFRESH, void (*)(Obj, void *))(ld, NULL);
    Buf o = {0};
    char top[96] = "", sub[160] = ""; uint64_t ht = 0, hs = 0; int in_top = 0, in_sub = 0, local = 0, view_skip = 0;
    #define FLUSH_SUB() do { if (in_sub && !local) bput(&o, "%s/%s %016llx\n", top, sub, (unsigned long long)hs); in_sub = 0; local = 0; } while (0)
    #define FLUSH_TOP() do { FLUSH_SUB(); if (in_top && strcmp(top, "CampaignSaveHeader")) bput(&o, "%s %016llx\n", top, (unsigned long long)ht); in_top = 0; } while (0)
    for (char *ln = j, *nx; ln && *ln; ln = nx) {
        nx = strchr(ln, '\n'); size_t L = nx ? (size_t)(nx - ln) : strlen(ln); if (nx) nx++;
        if (L && ln[L - 1] == '\r') L--;               /* Windows writes CRLF: hash the same bytes as the Mac (gate 2026-10-14:
                                                          every section differed on Mac host + Windows guest) */
        if (L > 3 && ln[0] == ' ' && ln[1] == ' ' && ln[2] == '"') {                    /* top-level key */
            FLUSH_TOP();
            const char *e = memchr(ln + 3, '"', L - 3); size_t kl = e ? (size_t)(e - ln - 3) : 0; if (kl > 90) kl = 90;
            memcpy(top, ln + 3, kl); top[kl] = 0; ht = 0xCBF29CE484222325ULL; in_top = 1; view_skip = 0;
        } else if (in_top && L > 5 && !memcmp(ln, "    \"", 5)) {                     /* second-level key */
            FLUSH_SUB();
            const char *e = memchr(ln + 5, '"', L - 5); size_t kl = e ? (size_t)(e - ln - 5) : 0; if (kl > 150) kl = 150;
            memcpy(sub, ln + 5, kl); sub[kl] = 0; hs = 0xCBF29CE484222325ULL; in_sub = 1; local = full_local(top, sub);
        }
        /* a map's BuildingVariations / BuildingVariationSavedFlags (8-space keys under RawMapContainerSaveData/Maps/<map>):
           the sprite variant each building tile shows, picked by the VIEW (EntityObjectsContainer.ResolveSavedSpriteVariation)
           when the tile's object is built on screen, so it depends on where each player's camera has been. Display only:
           not compared (soak 2026-10-15, DSRIG_FULL_KEEP: the only field that differed, 7 of 87 checks; fingerprints and
           deep hash equal). Owner 2026-10-14: view / fog state need not be synced. */
        if (!strcmp(top, "RawMapContainerSaveData") && L > 9 && !memcmp(ln, "        \"", 9))
            view_skip = !memcmp(ln + 9, "BuildingVariation", 17);
        if (view_skip) continue;
        if (in_top && !local) ht = fnv(ht, ln, L);
        if (in_sub) hs = fnv(hs, ln, L);
    }
    FLUSH_TOP();
    #undef FLUSH_SUB
    #undef FLUSH_TOP
    free(j);
    *data = (uint8_t *)o.p; *len = o.n;
    return o.p ? 0 : -1;
}
static int g_snap(void *u, uint8_t **data, size_t *len) { (void)u; *len = rig_snap_build(data); return *data ? 0 : -1; }
static int g_patch(void *u, const uint8_t *data, size_t len) {
    (void)u;
    if (!rig_det_mp_ready()) { rig_log("mp: partial resync: the world is not ready (loading / map change): refused"); return -1; }
    char why[256]; int parts = 0;
    int rc = rig_snap_apply(data, len, why, sizeof why, &parts);
    rig_log("mp: partial resync %s: %s", rc ? "REFUSED" : "applied", why);
    return rc;
}

/* A report part = "DSRP", u32 version, u32 files, then per file: u16 name length, name, u32 length, data. */
#define REPORT_MAGIC 0x50525344u
typedef struct { uint8_t *p; size_t n, cap; int files; } RBuf;
static void rb_raw(RBuf *b, const void *d, size_t n) {
    if (b->n + n > b->cap) { while (b->n + n > b->cap) b->cap = b->cap ? b->cap * 2 : 65536; b->p = realloc(b->p, b->cap); }
    memcpy(b->p + b->n, d, n); b->n += n;
}
static void rb_file(RBuf *b, const char *name, const void *d, size_t n) {
    uint16_t nl = (uint16_t)strlen(name); uint32_t l = (uint32_t)n;
    rb_raw(b, &nl, 2); rb_raw(b, name, nl); rb_raw(b, &l, 4); if (n) rb_raw(b, d, n);
    b->files++;
}
/* the last `max` bytes of a file, from the first whole line */
static char *file_tail(const char *path, size_t max, size_t *n) {
    *n = 0;
    FILE *f = fopen(path, "rb"); if (!f) return NULL;
    fseek(f, 0, SEEK_END); long sz = ftell(f);
    long from = sz > (long)max ? sz - (long)max : 0;
    fseek(f, from, SEEK_SET);
    char *b = malloc((size_t)(sz - from) + 1);
    size_t got = fread(b, 1, (size_t)(sz - from), f); fclose(f);
    b[got] = 0;
    char *s = b;
    if (from) { char *nl = strchr(b, '\n'); if (nl) s = nl + 1; }
    *n = got - (size_t)(s - b);
    memmove(b, s, *n + 1);
    return b;
}
/* fp.log lines (one per world tick: tick, hash, units, positions, rng, nunits, npos, guid_n, srand_n) for ticks [a, b] */
static char *fp_window(int64_t a, int64_t b, size_t *n) {
    char p[1200]; snprintf(p, sizeof p, "%s/fp.log", rig_dir);
    size_t tn; char *t = file_tail(p, 8u << 20, &tn);
    Buf o = {0};
    for (char *line = t ? strtok(t, "\n") : NULL; line; line = strtok(NULL, "\n")) {
        long long tk = strtoll(line, NULL, 10);
        if (tk >= a && tk <= b) bput(&o, "%s\n", line);
    }
    free(t);
    if (!o.p) bput(&o, "(no fp.log lines for ticks %lld-%lld)\n", (long long)a, (long long)b);
    *n = o.n;
    return o.p;
}
static int64_t snap_tick(const uint8_t *p, size_t n) { int64_t t = -1; if (p && n >= 16) memcpy(&t, p + 8, 8); return t; }

/* this peer's part, for the steps in di (the guest's view: its own hashes and the host's) */
static void report_build(RBuf *b, const dsnet_desync_info *di, int64_t ta, int64_t tb) {
    uint32_t mg = REPORT_MAGIC, ver = 1, nf = 0;
    rb_raw(b, &mg, 4); rb_raw(b, &ver, 4); rb_raw(b, &nf, 4);
    size_t sb = 0, sg = 0;
    const uint8_t *bad = rig_snap_ring_get(di->bad_tick, &sb), *good = rig_snap_ring_get(di->last_good, &sg);
    rb_file(b, "info.bin", di, sizeof *di);
    if (bad) rb_file(b, "snap_bad.bin", bad, sb);
    if (good) rb_file(b, "snap_good.bin", good, sg);
    if (ta < 0) ta = snap_tick(good, sg) >= 0 ? snap_tick(good, sg) - 30 : snap_tick(bad, sb) - 600;
    if (tb < 0) tb = snap_tick(bad, sb) + 30;
    size_t fn; char *fw = fp_window(ta, tb, &fn); rb_file(b, "fp_window.log", fw, fn); free(fw);
    char p[1200]; snprintf(p, sizeof p, "%s/rig.log", rig_dir);
    size_t ln; char *lt = file_tail(p, 256u << 10, &ln); rb_file(b, "rig_log_tail.txt", lt ? lt : "", lt ? ln : 0); free(lt);
    Buf s = {0};
    bput(&s, "player %d (%s), %s, world tick now %lld, step now %u\n", S ? dsnet_player_id(mp_client(S)) : -1, cfg.name,
         cfg.host ? "host" : "guest", (long long)tick(), S ? dsnet_timer(mp_client(S)) : 0);
    bput(&s, "snapshot at the bad step %u: %s (world tick %lld); at the last good step %u: %s (world tick %lld)\n",
         di->bad_tick, bad ? "kept" : "GONE", (long long)snap_tick(bad, sb), di->last_good, good ? "kept" : "GONE", (long long)snap_tick(good, sg));
    if (bad) rig_snap_text(bad, sb, &s);
    rb_file(b, "state_bad.txt", s.p, s.n); free(s.p);
    if (S && mp_full_diff(S)[0]) rb_file(b, "full_check.txt", mp_full_diff(S), strlen(mp_full_diff(S)));   /* full-state difference */
    if (good) { Buf g = {0}; rig_snap_text(good, sg, &g); rb_file(b, "state_good.txt", g.p, g.n); free(g.p); }
    memcpy(b->p + 8, &b->files, 4);
}
static int g_report_part(void *u, const dsnet_desync_info *di, uint8_t **data, size_t *len) {
    (void)u;
    RBuf b = {0}; report_build(&b, di, -1, -1);
    *data = b.p; *len = b.n;
    return 0;
}

/* host: the newest report written (for "Desync report saved: <path>") */
static char report_path[1200]; static uint32_t report_seq;
__attribute__((visibility("default"))) uint32_t mp_game_desync_report(char *path, size_t n) {
    if (path && n) snprintf(path, n, "%s", report_path);
    return report_seq;
}

typedef struct { char name[64]; const uint8_t *d; uint32_t n; } RFile;   /* own name copy: two parts are parsed at once */
static int report_parse(const uint8_t *p, size_t n, RFile *f, int max) {
    uint32_t mg, ver, nf; if (n < 12) return -1;
    memcpy(&mg, p, 4); memcpy(&ver, p + 4, 4); memcpy(&nf, p + 8, 4);
    if (mg != REPORT_MAGIC || ver != 1) return -1;
    size_t o = 12; int k = 0;
    for (uint32_t i = 0; i < nf && k < max; i++) {
        if (o + 2 > n) return -1;
        uint16_t nl; memcpy(&nl, p + o, 2); o += 2;
        if (o + nl + 4 > n || nl > 60) return -1;
        memcpy(f[k].name, p + o, nl); f[k].name[nl] = 0; o += nl;
        uint32_t l; memcpy(&l, p + o, 4); o += 4;
        if (o + l > n) return -1;
        f[k].d = p + o; f[k].n = l; o += l; k++;
    }
    return k;
}
static const RFile *rfind(const RFile *f, int n, const char *name) { for (int i = 0; i < n; i++) if (!strcmp(f[i].name, name)) return &f[i]; return NULL; }
static void write_file(const char *dir, const char *name, const void *d, size_t n) {
    char p[1400]; snprintf(p, sizeof p, "%s/%s", dir, name);
    FILE *f = fopen(p, "wb"); if (!f) return;
    if (n) fwrite(d, 1, n, f);
    fclose(f);
}
/* first world tick where the two fp.log windows differ, per column (hash, units, positions, rng) */
static void fp_first_diff(const RFile *h, const RFile *g, Buf *o) {
    if (!h || !g) { bput(o, "fp.log windows: missing\n"); return; }
    char *hs = strndup((const char *)h->d, h->n), *gs = strndup((const char *)g->d, g->n);
    int64_t first[4] = { -1, -1, -1, -1 }; long common = 0;
    char *save1 = NULL;
    for (char *hl = strtok_r(hs, "\n", &save1); hl; hl = strtok_r(NULL, "\n", &save1)) {
        long long ht = strtoll(hl, NULL, 10);
        char key[24]; snprintf(key, sizeof key, "\n%lld ", ht);
        char *gl = strstr(gs, key + 1) == gs ? gs : strstr(gs, key);
        if (!gl) continue;
        if (*gl == '\n') gl++;
        common++;
        char hc[4][20], gc[4][20];
        if (sscanf(hl, "%*s %19s %19s %19s %19s", hc[0], hc[1], hc[2], hc[3]) != 4 || sscanf(gl, "%*s %19s %19s %19s %19s", gc[0], gc[1], gc[2], gc[3]) != 4) continue;
        for (int i = 0; i < 4; i++) if (first[i] < 0 && strcmp(hc[i], gc[i])) first[i] = ht;
    }
    bput(o, "fp.log (every world tick): %ld ticks in both windows; first differing tick: all %lld, units %lld, positions %lld, rng+tick %lld (-1 = equal)\n",
         common, (long long)first[0], (long long)first[1], (long long)first[2], (long long)first[3]);
    free(hs); free(gs);
}
static void g_report_save(void *u, int from, const uint8_t *data, size_t len) {
    (void)u;
    RFile gf[16]; int gn = report_parse(data, len, gf, 16);
    if (gn < 0) { rig_log("mp: desync report part from player %d is damaged (%zu bytes): ignored", from, len); return; }
    const RFile *ginfo = rfind(gf, gn, "info.bin");
    dsnet_desync_info di; memset(&di, 0, sizeof di);
    if (ginfo && ginfo->n == sizeof di) memcpy(&di, ginfo->d, sizeof di);
    const RFile *gbad = rfind(gf, gn, "snap_bad.bin"), *ggood = rfind(gf, gn, "snap_good.bin");
    int64_t ta = ggood ? snap_tick(ggood->d, ggood->n) - 30 : gbad ? snap_tick(gbad->d, gbad->n) - 600 : -1;
    int64_t tb = gbad ? snap_tick(gbad->d, gbad->n) + 30 : -1;
    RBuf hb = {0}; report_build(&hb, &di, ta, tb);          /* the host's own part for the same steps and ticks */
    RFile hf[16]; int hn = report_parse(hb.p, hb.n, hf, 16);
    char dir[1200]; snprintf(dir, sizeof dir, "%s/data/desync_reports", rig_dir); mkdir(dir, 0755);
    char ts[32]; time_t now = time(NULL); strftime(ts, sizeof ts, "%Y%m%d-%H%M%S", localtime(&now));
    char sub[1300]; snprintf(sub, sizeof sub, "%s/%s-player%d-step%u", dir, ts, from, di.bad_tick);
    mkdir(sub, 0755);
    for (int i = 0; i < gn; i++) { char nm[80]; snprintf(nm, sizeof nm, "guest_%s", gf[i].name); write_file(sub, nm, gf[i].d, gf[i].n); }
    for (int i = 0; i < hn; i++) { char nm[80]; snprintf(nm, sizeof nm, "host_%s", hf[i].name); write_file(sub, nm, hf[i].d, hf[i].n); }
    Buf r = {0};
    const char *sec[5] = { "game hash", "units", "positions", "rng+tick", "owner tables (dsnet)" };
    const char *gname = S ? dsnet_player_name(mp_client(S), from) : NULL;
    bput(&r, "Desync report (lan_v10)\nplayer %d (%s) flagged a desync at step %u; last equal step %u.\n\n", from, gname ? gname : "?", di.bad_tick, di.last_good);
    bput(&r, "Fingerprint at step %u, guest vs host:\n", di.bad_tick);
    for (int i = 0; i < 5; i++)
        bput(&r, "  %-22s guest %016llx host %016llx  %s\n", sec[i], (unsigned long long)di.mine[i], (unsigned long long)di.host[i],
             i >= 1 && i <= 3 && !di.host[i] ? "(not sent)" : di.mine[i] == di.host[i] ? "equal" : "DIFFERENT");
    if (di.deep_mine || di.deep_host)
        bput(&r, "  %-22s guest %016llx host %016llx  %s\n", "deep hash", (unsigned long long)di.deep_mine, (unsigned long long)di.deep_host,
             di.deep_mine == di.deep_host ? "equal" : "DIFFERENT (found by the deep check; the fingerprint was equal)");
    bput(&r, "\n");
    fp_first_diff(rfind(hf, hn, "fp_window.log"), rfind(gf, gn, "fp_window.log"), &r);
    const RFile *hbad = rfind(hf, hn, "snap_bad.bin"), *hgood = rfind(hf, hn, "snap_good.bin");
    bput(&r, "\nState at the bad step %u, host vs guest (what differs):\n", di.bad_tick);
    if (hbad && gbad) rig_snap_diff_text(hbad->d, hbad->n, gbad->d, gbad->n, &r, 60);
    else bput(&r, "  snapshot missing (%s%s): the step left the 16-step ring before the report was built\n", hbad ? "" : "host ", gbad ? "" : "guest");
    if (hgood && ggood) {
        Buf d = {0}; int nd = rig_snap_diff_text(hgood->d, hgood->n, ggood->d, ggood->n, &d, 20);
        bput(&r, "\nState at the last equal step %u: %d difference(s)%s\n%s", di.last_good, nd, nd ? " (the fingerprint does not cover them all? see below)" : "", nd > 0 ? d.p : "");
        free(d.p);
    }
    const RFile *gfull = rfind(gf, gn, "full_check.txt");
    if (gfull) bput(&r, "\nFull-state check (the game's save, per section / key) differed: %.*s\n", (int)gfull->n, (const char *)gfull->d);
    bput(&r, "\nFiles: host_* = this computer, guest_* = player %d. state_*.txt = every unit and entity (det state on top),\n"
             "snap_*.bin = the same as data, fp_window.log = fp.log around the steps, rig_log_tail.txt = the log.\n", from);
    write_file(sub, "README.txt", r.p, r.n);
    free(r.p); free(hb.p);
    snprintf(report_path, sizeof report_path, "%s", sub); report_seq++;
    rig_log("mp: Desync report saved: %s", sub);
}

static const mp_game_api api = { NULL, g_ready, g_tick, g_scope, g_fp, g_move, g_save, g_load, g_show,
                                  g_fp4, g_fp_step, g_snap, g_patch, g_report_part, g_report_save, g_deep, g_full };

/* ---------------------------------------------------------------- entry points */
static void mp_rig_log(const char *line) { rig_log("mp: %s", line); }
/* dsnet lines ("steam: lobby N created", invite results, joins) into rig.log; at most 40 a second (a lagging link
   logs per command), the rest counted. Called from the Steam pump thread too: rig_log has its own lock. */
static void dsnet_rig_log(const char *line) {
    static volatile long win_s, n_in_win, dropped;
    long now = (long)time(NULL);
    if (now != win_s) { if (dropped) rig_log("dsnet: %ld lines not logged (over 40/s)", (long)dropped); win_s = now; n_in_win = 0; dropped = 0; }
    if (++n_in_win > 40) { dropped++; return; }
    rig_log("dsnet: %s", line);
}

/* Quitting the app (stock Quit, Cmd-Q, window close) closes the session first: the socket is closed cleanly and the
   server issues PLAYER_LEAVE at once, instead of the others waiting until the process is gone. */
#define VA_APP_QUIT    0x507B1A0    /* static void UnityEngine.Application.Quit() */
#define VA_APP_QUIT_I  0x507B150    /* static void UnityEngine.Application.Quit(int exitCode) */
static void (*o_app_quit)(void *);
static void (*o_app_quit_i)(int, void *);
void upnpport_quit(void);                                 /* upnpport.c: delete the router mapping this process added */
static void leave_for_quit(const char *why) {
    upnpport_quit();
    if (!S && !steam_join && !steam_host) return;
    rig_log("mp: %s: leaving the session first", why);
    mp_steam_leave();
}
static void h_app_quit(void *mi) { leave_for_quit("Application.Quit"); o_app_quit(mi); }
static void h_app_quit_i(int code, void *mi) { leave_for_quit("Application.Quit(code)"); o_app_quit_i(code, mi); }
static void mp_atexit(void) {
    if (S) { mp_stop(S); S = NULL; }
    if (cb_swaps) rig_log("mp: Steam callbacks through the slot: %llu (invites %llu)", (unsigned long long)cb_total, (unsigned long long)cb_fed);
}

/* The stock "Quit to title" (system menu confirm -> InputEventFactory) and ReturnTitleAction both build a
   QuitToTitleSceneRequested; the load path does not. Building one while in a session = leave NOW (the title takes ~1 s
   to come up; the others must not wait for it). Our own host-left quit runs with no session, so it passes. */
static void (*o_quit_ctor_ref)(Obj, bool, void *);
static void (*o_quit_ctor_v2)(Obj, bool, Guid, void *);
static void h_quit_ctor_after(void) {
    if (S || steam_join || steam_host) { rig_log("mp: quit to title requested: leaving the session now"); mp_steam_leave(); }
}
static void h_quit_ctor_ref(Obj ev, bool autosave, void *mi) { o_quit_ctor_ref(ev, autosave, mi); h_quit_ctor_after(); }
static void h_quit_ctor_v2(Obj ev, bool autosave, Guid expected, void *mi) { o_quit_ctor_v2(ev, autosave, expected, mi); h_quit_ctor_after(); }

static void install_hooks(void) {
    if (hooks_done) return;
    hooks_done = 1;
    int bad = 0;
    bad |= rig_hook(VA_GS_SETSPEED, (void *)h_setspeed, (void **)&o_setspeed, "GameSpeedSetting.SetSpeed");
    bad |= rig_hook(VA_GS_ADDPAUSE, (void *)h_addpause, (void **)&o_addpause, "GameSpeedSetting.AddPauseReason");
    bad |= rig_hook(VA_GS_REMPAUSE, (void *)h_rempause, (void **)&o_rempause, "GameSpeedSetting.RemovePauseReason");
    if (bad) rig_log("mp: SPEED HOOKS FAILED");
    if (rig_hook(VA_APP_QUIT, (void *)h_app_quit, (void **)&o_app_quit, "Application.Quit") ||
        rig_hook(VA_APP_QUIT_I, (void *)h_app_quit_i, (void **)&o_app_quit_i, "Application.Quit(int)"))
        rig_log("mp: quit hooks failed: a quitting copy leaves only when its process ends");
    if (rig_hook(VA_SAVE_DELETE, (void *)h_delete, (void **)&o_delete, "CampaignSaveLoader.Delete"))
        rig_log("mp: Delete hook failed: an iron-mode autosave can delete a pending mp_sync.json");
    void *h_quit_ctor = rig_is_ref_build() ? (void *)h_quit_ctor_ref : (void *)h_quit_ctor_v2;
    void **o_quit_ctor = rig_is_ref_build() ? (void **)&o_quit_ctor_ref : (void **)&o_quit_ctor_v2;
    if (rig_hook(VA_QUIT_TITLE_CTOR, h_quit_ctor, o_quit_ctor, "QuitToTitleSceneRequested..ctor"))
        rig_log("mp: quit-to-title hook failed: a guest leaves only when the title shows");
    atexit(mp_atexit);
    void *h_save = rig_is_ref_build() ? (void *)h_save_ref : (void *)h_save_v2;
    void **o_save = rig_is_ref_build() ? (void **)&o_save_ref : (void **)&o_save_v2;
    if (rig_hook(VA_SAVE, h_save, o_save, "CampaignSaveLoader.Save") ||
        rig_hook(VA_KEEPONLY, (void *)h_keeponly, (void **)&o_keeponly, "CampaignSaveLoader.KeepOnlyRetainedCampaignSave"))
        rig_log("mp: SAVE HOOKS FAILED: a guest could write the mp world, an iron-mode host could lose its saves");
    if (rig_hook(VA_LOAD_CHECKPOINT, (void *)h_checkpoint, (void **)&o_checkpoint, "CampaignLoadingEventHandler.LogLoadCheckpoint") ||
        rig_hook(VA_STABILIZE_NEXT, (void *)h_stabilize, (void **)&o_stabilize, "WaitUntilGameStabilizes.MoveNext") ||
        rig_hook(VA_DEFTICKS_NEXT, (void *)h_defticks, (void **)&o_defticks, "WaitForDefaultTicks.MoveNext"))
        rig_log("mp: load-speed hooks failed: mp loads keep the stock waits");
#ifdef __APPLE__
    if (hook_checked(VA_FADEOUT_NEXT, 0xA9BC5FF8u, 0xA90157F6u, (void *)h_fadeout, (void **)&o_fadeout, "CallFadeOut.MoveNext"))
        rig_log("mp: fade hook off: mp loads keep the stock fade wait");
#endif
}

/* Hooks always go in: with no session they pass through. mp.json (optional) starts a session at the
   first locked frame; the title-screen buttons start one with mp_game_host / mp_game_join. */
/* ui_player_color: slot -> the world's per-uid colour (owner 2026-10-14: one colour per player, rejoin keeps it) */
extern int (*ui_color_resolver)(int player);
static int color_of_slot(int player) { return S ? dsnet_player_color(mp_client(S), player) : -1; }
/* ---------------------------------------------------------------- "Get the host's mods" (v0.1.14, hostmods CONTRACT)
   The last guest join attempt (address + port, or the Steam lobby; spectator; the world a Recent worlds row asked for):
   after a DSNET_REJ_MODSET refusal mpmenu passes it to the loader as DSMP_REJOIN=<line>, and the new process joins
   that host once, the same way (mpmenu, mp_game_rejoin_take). */
static dsmc_rejoin rj_last; static uint64_t rj_lobby;
static char rejoin_line[300];                       /* DSMP_REJOIN of this process, until mpmenu takes it */
static int rejoin_seen;                             /* this process started with DSMP_REJOIN (used or not) */
/* mpmenu (dlsym): 1 = this process came from "Get the host's mods" (its test hook never clicks again: no loop) */
__attribute__((visibility("default"))) int mp_game_rejoined(void) { return rejoin_seen; }
static void rj_note(const mp_config *c) {
    memset(&rj_last, 0, sizeof rj_last); rj_lobby = 0;
    if (c->host) return;
    if (!strncmp(c->host_addr, "steam:", 6)) {
        snprintf(rj_last.how, sizeof rj_last.how, "steam");
        rj_lobby = strtoull(c->host_addr + 6, NULL, 10);
        rj_last.steamid = rj_lobby && steam_ok == 1 ? dsnet_steam_lobby_owner(rj_lobby) : 0;
    } else { snprintf(rj_last.how, sizeof rj_last.how, "ip"); snprintf(rj_last.addr, sizeof rj_last.addr, "%s", c->host_addr); rj_last.port = c->port; }
    rj_last.watch = c->spectator != 0;
    snprintf(rj_last.world, sizeof rj_last.world, "%s", c->expect_world);
}
static void rejoin_env_read(void) {
    const char *e = getenv("DSMP_REJOIN");
    if (!e || !*e) return;
    rejoin_seen = 1;
    snprintf(rejoin_line, sizeof rejoin_line, "%s", e);
#ifdef _WIN32
    _putenv("DSMP_REJOIN=");                         /* used once: never handed on to a later process */
#else
    unsetenv("DSMP_REJOIN");
#endif
    dsmc_rejoin r;
    if (dsmc_rejoin_parse(rejoin_line, &r)) { rig_log("mp: rejoin: bad DSMP_REJOIN \"%s\": not used", rejoin_line); rejoin_line[0] = 0; return; }
    rig_log("mp: rejoin: DSMP_REJOIN %s (joins once at the title)", rejoin_line);
}
/* mpmenu (dlsym): this process's DSMP_REJOIN line, once (1 = out filled) */
__attribute__((visibility("default"))) int mp_game_rejoin_take(char *out, size_t n) {
    if (!rejoin_line[0]) return 0;
    snprintf(out, n, "%s", rejoin_line); rejoin_line[0] = 0;
    return 1;
}
/* mpmenu (dlsym): the DSMP_REJOIN line of the last guest join attempt (1 = out filled). steam_hint: the host's
   SteamID64 when mpmenu knows it (friend row, Recent worlds row) and the lobby's owner cannot be read. */
__attribute__((visibility("default"))) int mp_game_rejoin_line(uint64_t steam_hint, char *out, size_t n) {
    dsmc_rejoin r = rj_last;
    if (!strcmp(r.how, "steam") && !r.steamid) r.steamid = rj_lobby && steam_ok == 1 ? dsnet_steam_lobby_owner(rj_lobby) : 0;
    if (!strcmp(r.how, "steam") && !r.steamid) r.steamid = steam_hint;
    return dsmc_rejoin_format(&r, out, n) == 0;
}

/* the loader's lines of custom difficulty mods that run but are not counted now (dsl_mp_optional_lines, ds_modloader
   2026-10-25): the HELLO offers them to a host on that difficulty (mp_core.c). An older loader: none (refused as before). */
static int session_optional(char *out, size_t n) {
    static int (*f)(char *, size_t); static int looked;
    if (!looked) { looked = 1; f = (int (*)(char *, size_t))mpmenu_loader_sym("dsl_mp_optional_lines"); }
    return f ? f(out, n) : 0;
}
void mp_game_install(void) {
    mp_set_build_id(rig_game_build());
    mp_session_optional = session_optional;
    ui_color_resolver = color_of_slot;
    mp_set_log(mp_rig_log);
    dsnet_set_log(dsnet_rig_log);
    install_hooks();
    sync_file_delete("left over from an earlier run");
    mp_moddata_init();                                       /* mod data sync files in the join point (mp_moddata.c) */
    rejoin_env_read();
    char p[1200]; snprintf(p, sizeof p, "%s/mp.json", rig_dir);
    int rc = mp_config_load(p, &cfg);
    if (rc == -1) return;                                    /* no mp.json: lobby buttons only */
    if (rc) { rig_log("mp: %s is not valid (need role host|client, client needs host + port)", p); return; }
    cfg_ok = 1;
    rig_log("mp: mp.json %s %s:%u name %s allow_speedup %d allow_pause %d", cfg.host ? "host" : "client", cfg.host ? "*" : cfg.host_addr,
            cfg.port, cfg.name, cfg.allow_speedup, cfg.allow_pause);
    if (rejoin_line[0] && !cfg.host) { rig_log("mp: rejoin: mp.json joins the host already (same path): %s not used", rejoin_line); rejoin_line[0] = 0; }
}

/* ---------------------------------------------------------------- lobby (title screen) */
static double now_s(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec + ts.tv_nsec / 1e9; }
/* The game initialises Steam itself (Steamworks.NET, MP app = no Steam gate); the rig test copies never do. */
static int steam_ready(void) {
    if (steam_ok == 1) return 1;
    if (now_s() < steam_next_try) return 0;
    steam_next_try = now_s() + 2;
    int ok = dsnet_steam_load(NULL) == 0 && dsnet_steam_initialized() && dsnet_steam_logged_on();
    if (ok || steam_ok < 0) rig_log("mp: Steam %s", ok ? "available" : dsnet_steam_load(NULL) ? dsnet_steam_error() : "not initialised / not logged on");
    steam_ok = ok;
    return ok;
}

static void ar_off(void);
static int ar_on(void);
/* keep_world 1 (auto rejoin): det stays locked, so the world on screen stands still until the rejoin's save comes */
static void session_teardown(int keep_world) {
    if (S) { ord_mp_attach(NULL); mp_bridge_attach(NULL); mp_stop(S); S = NULL; }
    trn_clear_role();
    if (!keep_world) rig_det_disarm();                    /* fully off: the world (if one stays) runs as single player */
    if (steam_join) { dsnet_steam_join_close(steam_join); steam_join = NULL; }
    if (steam_host) { dsnet_steam_host_stop(steam_host); steam_host = NULL; }
    cfg_ok = 0; start_failed = 0; host_reload = 0; join_lobby_id = 0; played = 0; owners_restored = 0;
}
static void end_session_c(int code, const char *why) {
    rig_log("mp: session ended (%d): %s", code, why);
    snprintf(ended_msg, sizeof ended_msg, "%s", why); dsi_utf8_fix_end(ended_msg); ended = 1; ended_code = code;
    if (ar_on()) ar_off();                                 /* an auto rejoin (below) ends with it */
    session_teardown(0);
}

static void end_session(const char *why) { end_session_c(MPM_END_OTHER, why); }
static const char *reject_text(int why) {                  /* one wording for every refusal: dsnet_reject_text (ux #22); a MPM_END_REFUSED text */
    static char t[300], x[240];
    const char *w = dsnet_reject_text(why);
    if (!*w) return TR("Could not connect to the host");
    if (why == DSNET_REJ_MODSET) return TR("Could not join: your gameplay mods are not the same as the host's");   /* details: mp_game_modset_text */
    if (why == DSNET_REJ_OTHER_WORLD && mp_last_other_world()[0]) { snprintf(x, sizeof x, "%s (%s)", w, mp_last_other_world()); w = x; }
    snprintf(t, sizeof t, TR("Could not join: %s"), w);         /* mpmenu_model fail() drops this same translated start */
    return t;
}

/* Campaign -> title. First choice: the game's own QuitToTitleSceneRequested(autoSaveBeforeQuit = false) on the global
   EventQueue (what ReturnTitleAction sends; async handler). It needs no open menu, unlike SystemMenuView's quit, which
   failed when the system menu had never been built ("no SystemMenuView / input stream"). Only from a campaign scene. */
static int stock_quit_title(void);
static void quit_to_title(void) {
    if (scene() != 2) return;
    Obj eq = mf ? AT(mf, 0x48, Obj) : NULL;
    if (eq) {
        Obj ev = obj_new(TI_QUIT_TITLE_REQ);
        if (rig_is_ref_build()) F(VA_QUIT_TITLE_CTOR, void (*)(Obj, bool, void *))(ev, false, NULL);
        else F(VA_QUIT_TITLE_CTOR, void (*)(Obj, bool, Guid, void *))(ev, false, (Guid){ 0, 0 }, NULL);
        F(0xCCFAD4, void (*)(Obj, Obj, void *))(eq, ev, NULL);                 /* EventQueue.AddEvent */
        rig_log("mp: quit to title (QuitToTitleSceneRequested, no autosave)");
        return;
    }
    stock_quit_title();
}
/* the system menu's own confirmed "Quit to title" (UIInput 0x5C -> QuitToTitleSceneRequested); 0 ok, -1 no menu view */
Obj mpmenu_view_now(uintptr_t *h, void **k, const char *ns, const char *name, bool inactive);   /* mpmenu.c: the kit's view_find (NOW), else one search */
static int stock_quit_title(void) {
    static uintptr_t h_sm; static void *k_sm;
    Obj v = mpmenu_view_now(&h_sm, &k_sm, "Refactor.UI", "SystemMenuView", true);   /* shown or hidden (was FindObjectOfType(t, true)) */
    if (!v || !AT(v, 0x28, Obj)) { rig_log("mp: no SystemMenuView / input stream: cannot quit to title"); return -1; }
    rig_log("mp: quit to title (system menu)");
    F(VA_QUIT_TO_TITLE, void (*)(Obj, void *))(v, NULL);
    return 0;
}

/* Player identity across reconnects (owner rule: a leaver's units stay reserved for the same uid):
   with Steam, uid = "DSMPSTM\0" + SteamID64 (LE); without Steam (LAN / direct TCP), 16 random bytes made once and kept
   in <data>/mp_uid (one per install, so a LAN guest who rejoins gets his units back); dsnet's random id only if that
   file cannot be written. */
static int file_uid(uint8_t u[16]) {
    if (!rig_dir[0]) return 0;
    char p[1300]; snprintf(p, sizeof p, "%s/data/mp_uid", rig_dir);
    FILE *f = fopen(p, "rb");
    if (f) { size_t n = fread(u, 1, 16, f); fclose(f); if (n == 16) return 1; }
    arc4random_buf(u, 16);
    char d[1300]; snprintf(d, sizeof d, "%s/data", rig_dir); mkdir(d, 0755);
    f = fopen(p, "wb"); if (!f) return 0;
    size_t n = fwrite(u, 1, 16, f); fclose(f);
    rig_log("mp: new player id saved in %s", p);
    return n == 16;
}
static void set_uid(void) {
    uint64_t id = steam_ready() ? dsnet_steam_my_id() : 0;
    if (!id) { uint8_t u[16]; dsnet_set_player_uid(file_uid(u) ? u : NULL); return; }
    uint8_t u[16] = { 'D', 'S', 'M', 'P', 'S', 'T', 'M', 0 };
    for (int i = 0; i < 8; i++) u[8 + i] = (uint8_t)(id >> (8 * i));
    dsnet_set_player_uid(u);
}

static int last_reject;              /* enum dsnet_reject of the last failed start, 0 if none */
static int modset_unshown;           /* the last refusal was DSNET_REJ_MODSET and its details were not shown yet */
/* mpmenu (dlsym), once per DSNET_REJ_MODSET refusal: the notice text naming the missing / extra / other-version gameplay
 * mods (host lines from the REJECT against this copy's own lines). 1 = out filled, 0 = nothing (new) to show. */
__attribute__((visibility("default"))) int mp_game_modset_text(char *out, size_t n) {
    if (!modset_unshown || last_reject != DSNET_REJ_MODSET) return 0;
    modset_unshown = 0;
    static char host[DSNET_MODLINES_MAX]; int rule = 0;
    if (dsnet_reject_host_mods(&rule, host, sizeof host) != 0) host[0] = 0;
    char body[1024];
    static int (*plan)(const char *, int, char *, size_t);
    {   /* mod settings: the setting's label and value words in the player's language (the loader's dsl_setting_text) */
        static int looked; if (!looked) { looked = 1; dsmc_set_setting_text((dsmc_setting_fn)mpmenu_loader_sym("dsl_setting_text"));
                                          plan = (int (*)(const char *, int, char *, size_t))mpmenu_loader_sym("dsl_hostmods_plan"); } }
    static char names[4096]; names[0] = 0;          /* "id\tName": the mods' display names from the loader's plan (installed: */
    if (plan && host[0]) {                          /* its mod.json; missing: the official release's, once fetched), else ids */
        static char json[32768]; static dsmc_plan pl; size_t k = 0;
        if (plan(host, rule == 1, json, sizeof json) > 0 && dsmc_plan_parse(json, &pl) > 0)
            for (int i = 0; i < pl.n && k < sizeof names - 1; i++)
                if (pl.row[i].name[0] && strcmp(pl.row[i].name, pl.row[i].id) && !strpbrk(pl.row[i].name, "\t\n")) {
                    int w = snprintf(names + k, sizeof names - k, "%s\t%s\n", pl.row[i].id, pl.row[i].name);
                    if (w < 0 || (size_t)w >= sizeof names - k) { names[k] = 0; break; }
                    k += (size_t)w;
                }
    }
    if (!dsmc_guest_text(host, dsnet_my_mod_lines(), rule == 1, names, body, sizeof body, NULL))
        snprintf(body, sizeof body, "%s", dsnet_reject_text(DSNET_REJ_MODSET));   /* same lines, other hash: the host's words */
    else {                                     /* loader releases differ: say so first (the host's words already do) */
        char rel[96];
        if (dsnet_release_text(dsnet_reject_host_release(), dsnet_my_release(), rel, sizeof rel)) {
            char tmp[sizeof body]; snprintf(tmp, sizeof tmp, "%s\n%s", rel, body); snprintf(body, sizeof body, "%s", tmp);
        }
    }
    snprintf(out, n, "<size=150%%>%s</size>\n%s", TR("Could not join"), body); dsi_utf8_fix_end(out);
    for (char *q = body; *q; q++) if (*q == '\n') *q = '|';                      /* one log line */
    rig_log("mp: modset refusal: %s", body);
    for (char *q = body; *q; q++) if (*q == '|') *q = '\n';
    return 1;
}
/* mpmenu (dlsym, hostmods): the host's gameplay lines of the last DSNET_REJ_MODSET refusal and its rule (vanilla = 1:
 * "Vanilla check"). 1 = filled; 0 = the last start was not refused for mods. Does not use up mp_game_modset_text. */
__attribute__((visibility("default"))) int mp_game_modset_host(int *vanilla, char *out, size_t n) {
    if (last_reject != DSNET_REJ_MODSET) return 0;
    int rule = 0;
    if (dsnet_reject_host_mods(&rule, out, n) != 0 && n) out[0] = 0;
    if (vanilla) *vanilla = rule == 1;
    return 1;
}
static int start_now(const mp_config *c) {                   /* game thread (dsnet reads fegetround) */
    int why = 0;
    set_uid();
    S = mp_start(c, &api, &why);
    last_reject = S ? 0 : why; modset_unshown = last_reject == DSNET_REJ_MODSET;
    if (S) { S_gen++; ord_mp_attach(S); mp_bridge_attach(S); trn_set_role(c->host); rig_det_arm(); }
    if (!S) { rig_log("mp: session did not start (reject reason %d)", why); return why ? -why : -1; }
    return 0;
}

mp_session *mp_game_session(void) { return S; }

/* mpmenu (dlsym): why the last start failed (enum dsnet_reject, e.g. DSNET_REJ_DUP_ID), 0 if none */
__attribute__((visibility("default"))) int mp_game_last_reject(void) { return last_reject; }
/* mpmenu (dlsym): 1 while an mp load is in progress (join, resync, host join-point reload, or its stuck-load retry):
   the game may sit on the title then, which is not a teardown */
__attribute__((visibility("default"))) int mp_game_load_pending(void) {
    if (sync_file_pending || host_reload) return 1;
    if (!S) return 0;
    mp_stats st; mp_get_stats(S, &st);
    return st.loading || st.needs_state;
}

/* host popup "<name> disconnected" (mpui): players waited for, and the choice */
int mp_game_left_players(int *ids, char (*names)[32], int max) { return S && cfg.host ? mp_left_players(S, ids, names, max) : 0; }
void mp_game_left_choice(int keep_playing) { if (S && cfg.host) mp_left_choice(S, keep_playing); }
int mp_game_left_waiting(void) { return S && cfg.host ? mp_left_waiting(S) : 0; }

/* ord_mp.c (dlsym): 1 if the local player may equip `unit` under the host's gear mode. No session = 1. */
__attribute__((visibility("default"))) int mp_gear_check(const uint8_t unit[16]) {
    if (!S) return 1;
    dsnet_client *c = mp_client(S);
    if (dsnet_is_spectator(c)) return 0;                     /* a spectator changes nothing */
    return dsnet_may_equip(c, dsnet_player_id(c), unit) ? 1 : 0;
}

/* ord_game.c (dlsym, ux_flow F19): why the gear rule refused an equip on `unit`, for the notice on this screen */
__attribute__((visibility("default"))) void mp_gear_refusal_text(const uint8_t unit[16], char *out, size_t n) {
    if (!S) { snprintf(out, n, "%s", TR("You cannot equip this unit")); return; }
    dsnet_client *c = mp_client(S);
    if (dsnet_is_spectator(c)) { snprintf(out, n, "%s", TR("You are watching: spectators cannot change gear")); return; }
    uint8_t uid[16]; char name[32] = "";
    int o = dsnet_owner_info(c, unit, uid, name);
    if (o == DSNET_OWNER_RESERVED) snprintf(out, n, TR("This unit is reserved for %s: only its owner can change its gear"), name[0] ? name : TR("a player who left"));
    else if (o < 0) snprintf(out, n, "%s", TR("Only the host can change the gear of a unit nobody owns"));
    else { const char *pn = dsnet_player_name(c, o);
           snprintf(out, n, TR("This is %s's unit. The host's Gear rule lets you equip only your own units"), pn && pn[0] ? pn : TR("another player")); }
    dsi_utf8_fix_end(out);
}

int mp_game_host(const mp_config *c) {
    if (S || steam_join) return -1;
    cfg = *c; cfg.host = 1; cfg_ok = 1; start_failed = 0;
    guest_world = 0;
    if (start_now(&cfg)) { start_failed = 1; return -2; }
    ended = 0;
    if (steam_ready()) {
        steam_host = dsnet_steam_host_start(mp_server_port(S), mp_build_id(), MP_MOD_VERSION, 8 + DSNET_SPECTATORS_MAX);   /* + spectators */
        rig_log("mp: Steam lobby %s", steam_host ? "being created" : "failed");
    }
    return 0;
}

/* host_addr "steam:<lobby id>" joins through Steam (the bridge gives a local port); anything else is TCP. */
/* mpmenu (dlsym, ux_flow F17): the next join (address or Steam) is for this world (campaign id as in the Recent worlds key);
   "" or NULL = any. A host running another world refuses it: mp_game_last_reject() == DSNET_REJ_OTHER_WORLD, and
   mp_game_other_world() gives the world the host runs instead. */
static char expect_next[40];
/* mpmenu (dlsym): the next join (address, Recent worlds row, Steam) is to watch (spectator) or to play */
static int spect_next;
__attribute__((visibility("default"))) void mp_game_next_spectator(int on) { spect_next = on != 0; }
__attribute__((visibility("default"))) void mp_game_expect_world(const char *campaign_id) { snprintf(expect_next, sizeof expect_next, "%s", campaign_id ? campaign_id : ""); }
__attribute__((visibility("default"))) const char *mp_game_other_world(void) { return mp_last_other_world(); }
int mp_game_join(const mp_config *c) {
    if (S || steam_join) return -1;
    if (ar_on()) { rig_log("mp: a join replaces the auto rejoin"); ar_off(); rig_det_disarm(); }
    cfg = *c; cfg.host = 0; cfg_ok = 1; start_failed = 0;
    if (expect_next[0]) { snprintf(cfg.expect_world, sizeof cfg.expect_world, "%s", expect_next); expect_next[0] = 0; }
    cfg.need_save = 1;                                       /* a lobby joiner is on the title screen: no campaign */
    if (spect_next) { cfg.spectator = 1; spect_next = 0; }
    rj_note(&cfg);                                           /* hostmods: how to join this host again */
    if (!strncmp(cfg.host_addr, "steam:", 6)) {
        if (!steam_ready()) return -3;
        uint64_t lobby = strtoull(cfg.host_addr + 6, NULL, 10);
        steam_join = lobby ? dsnet_steam_join_lobby(lobby, mp_build_id(), MP_MOD_VERSION) : NULL;
        if (steam_join) { join_lobby_id = lobby; ended = 0; }
        return steam_join ? 0 : -3;                          /* connects in mp_game_poll once the bridge is up */
    }
    if (start_now(&cfg)) { start_failed = 1; return -2; }
    return 0;
}

int mp_game_steam_invite(void) { return steam_host ? dsnet_steam_host_invite(steam_host) : -1; }

/* conninfo (owner 2026-10-20): how `player` is connected, as this copy may say it (enum dsnet_via).
   Host: itself = DSNET_VIA_HOST; a guest = DIRECT / STEAM with its "ip:port" in addr (only the host has guests' addresses).
   Guest: the kind from the host's player list. Its own row and the host's row (player 0) = how this copy reached the host;
   addr (host's row only) = the address it joined for a direct join. Another guest's address is never known here. */
__attribute__((visibility("default"))) int mp_game_conn(int player, char *addr, size_t n) {
    if (addr && n) addr[0] = 0;
    if (!S) return steam_join && !cfg.host ? DSNET_VIA_STEAM : DSNET_VIA_UNKNOWN;
    if (cfg.host) return player == 0 ? DSNET_VIA_HOST : dsnet_server_peer(mp_server(S), player, addr, n);
    dsnet_client *c = mp_client(S); int me = c ? dsnet_player_id(c) : -1;
    if (player != 0 && player != me) return c ? dsnet_player_via(c, player) : DSNET_VIA_UNKNOWN;
    int v = me >= 0 ? dsnet_player_via(c, me) : DSNET_VIA_UNKNOWN;   /* how the host sees this copy's link */
    if (v != DSNET_VIA_STEAM && v != DSNET_VIA_DIRECT) v = steam_join ? DSNET_VIA_STEAM : DSNET_VIA_DIRECT;
    if (v == DSNET_VIA_DIRECT && player == 0 && addr && n) {
        if (strchr(cfg.host_addr, ':')) snprintf(addr, n, "[%s]:%u", cfg.host_addr, (unsigned)cfg.port);
        else snprintf(addr, n, "%s:%u", cfg.host_addr, (unsigned)cfg.port);
    }
    return v;
}

/* ux_flow F9: an invite accepted while a single-player world runs never replaces it on its own. The join waits for the
   player's answer (mpmenu shows "Join <host>? Your unsaved progress here will be lost." with Save and join / Join / Cancel):
   mp_game_invite_pending gives the host's name, mp_game_invite_answer the choice. On the title it joins at once. */
static int invite_open; static mp_config invite_cfg; static char invite_host[48];
static int cb_test_join;               /* test (mp_test_steamcb): take join requests without Steam (the rig has none) */
static void invite_accepted(const mp_config *c, const char *host, const char *how) {
    if (scene() == 2 && !guest_world) {
        invite_cfg = *c; snprintf(invite_host, sizeof invite_host, "%s", host && *host ? host : TR("your friend")); dsi_utf8_fix_end(invite_host); invite_open = 1;
        rig_log("mp: %s invite from %s accepted during a single-player game: asking first", how, invite_host);
        return;
    }
    mp_config cc = *c;
    rig_log("mp: %s invite accepted (%s): join %d", how, c->host_addr, mp_game_join(&cc));
}
__attribute__((visibility("default"))) int mp_game_invite_pending(char *host, size_t n) {
    if (invite_open && host && n) snprintf(host, n, "%s", invite_host);
    return invite_open;
}
/* 0 Cancel, 1 Join (the running world is left without saving), 2 Save and join (the game's own autosave first;
   if that fails: -2 and the invite stays pending, nothing else changes) */
__attribute__((visibility("default"))) int mp_game_invite_answer(int choice) {
    if (!invite_open) return -1;
    if (choice == 2) {                 /* a failed save keeps the question open (-2): mpmenu asks "Join anyway?" -> 1 or 0 */
        Obj eh = mf ? AT(mf, 0x50, Obj) : NULL; Obj ce = eh ? AT(eh, 0x20, Obj) : NULL;
        Obj sh = ce ? ATF(ce, "Refactor.Main.Event", "CampaignEventHandler", "_campaignSaveHelper", 0xA8, Obj) : NULL;
        int ok = !sh ? 0 : rig_is_ref_build()
            ? F(0xFCB300, bool (*)(Obj, void *))(sh, NULL)
            : F(0xFCB300, bool (*)(Obj, Obj, void *))(sh, NULL, NULL);   /* CampaignSaveHelper.SaveAutoSaveFile */
        rig_log("mp: save before joining %s: %s", invite_host, ok ? "autosave written" : "autosave FAILED (question stays open)");
        if (!ok) return -2;
    }
    invite_open = 0;
    if (choice == 0) { rig_log("mp: invite from %s declined", invite_host); return 0; }
    int rc = mp_game_join(&invite_cfg);
    rig_log("mp: joining %s (%s): rc %d", invite_host, invite_cfg.host_addr, rc);
    return rc;
}

/* ---------------------------------------------------------------- auto rejoin (owner 2026-10-20, lane autorejoin)
   A guest's own link drops (receive silence DSNET_RX_TIMEOUT_MS, a TCP reset, the Steam link; no BYE from the host)
   while it plays: no title. The world on screen stands still (det stays locked, no session) under "Connection lost,
   rejoining..." with Cancel (mpmenu, mp_game_autorejoin / _cancel), and this copy joins the same host again the way it
   joined (TCP address + port, or the Steam lobby), for the same world (expect_world = the running campaign), the same uid
   (its RESERVED units come back; the host's hold ends). Tries every 2 s for DSMP_AUTOREJOIN_MS (60000; 0 = off). Never
   waits on the game thread: the TCP connect runs on dsnet's helper thread, the HELLO / WELCOME through mp_start_poll.
   A refusal other than "already in this game" (the host has not seen the old link close yet) ends it at once (mods,
   full, other world...). Out of time: the old way, title + "Connection to the host lost" (Recent worlds rejoin stays).
   Not for a BYE (host Leave / quit: "The host left the game"), the guest's own Leave, a save failure, spectators-off. */
enum { AR_OFF, AR_WAIT, AR_CONNECT, AR_STEAM, AR_HELLO, AR_LOADING };
static struct {
    int phase, tries, done, failed;
    double t0, next, att_t0;
    mp_config cfg;                  /* the join to repeat (host_addr "steam:<lobby>" or an address) */
    dsnet_connector *k;
    dsnet_steam_join *sj;
    mp_session *ps;                 /* HELLO sent, WELCOME not yet */
} AR;
static int ar_on(void) { return AR.phase != AR_OFF; }
static int ar_budget_ms(void) {
    const char *e = getenv("DSMP_AUTOREJOIN_MS");
    return e && *e ? atoi(e) : 60000;
}
static void ar_attempt_free(void) {
    if (AR.k) { dsnet_connect_free(AR.k); AR.k = NULL; }
    if (AR.sj) { dsnet_steam_join_close(AR.sj); AR.sj = NULL; }
    if (AR.ps) { mp_stop(AR.ps); AR.ps = NULL; }
}
static void ar_off(void) { ar_attempt_free(); AR.phase = AR_OFF; }
/* in a running world this copy received (or still loading the host's world during an auto rejoin) */
static int ar_wanted(void) { return !cfg.host && scene() == 2 && (played || ar_on()) && ar_budget_ms() > 0; }
static void ar_start(void) {
    double now = mono_ms();
    mp_config c = cfg;
    c.need_save = 1;                                     /* the host's world comes as a join point (resync) */
    Obj cd = cdc(); Obj clan = cd ? AT(cd, 0x50, Obj) : NULL;
    if (clan) { Guid g = AT(clan, 0x10, Guid); if (g.lo || g.hi) guid_str(g, c.expect_world); }
    if (!ar_on()) { AR.t0 = now; AR.tries = 0; }
    ar_attempt_free();
    AR.cfg = c; AR.phase = AR_WAIT; AR.next = now + 1000;
    rig_log("mp: connection to the host lost: rejoining by itself (%s, world %s, %.0f s left)",
            c.host_addr, c.expect_world[0] ? c.expect_world : "any", (ar_budget_ms() - (now - AR.t0)) / 1000);
    session_teardown(1);
    ended = 0; quit_pending = 0;
}
static void ar_retry(const char *why) {
    rig_log("mp: rejoin try %d failed (%s)", AR.tries, why);
    ar_attempt_free();
    AR.phase = AR_WAIT; AR.next = mono_ms() + 2000;
}
static void ar_give_up(int code, const char *why) {
    rig_log("mp: rejoin: gave up after %.1f s, %d tries: %s", (mono_ms() - AR.t0) / 1000, AR.tries, why);
    ar_off(); AR.failed++;
    rig_det_disarm();
    snprintf(ended_msg, sizeof ended_msg, "%s", why); dsi_utf8_fix_end(ended_msg); ended = 1; ended_code = code;
    quit_pending = 1;                                    /* the title, as before this feature */
}
static void ar_hello(const char *addr, uint16_t port) {
    mp_config c = AR.cfg;
    snprintf(c.host_addr, sizeof c.host_addr, "%s", addr); c.port = port;
    set_uid();                                           /* the same uid as before: RESERVED units back */
    AR.ps = mp_start_begin(&c, &api);
    if (!AR.ps) { ar_retry("no connection"); return; }
    AR.phase = AR_HELLO;
}
static int ar_final_reject(int why) { return why && why != DSNET_REJ_DUP_ID; }
static void ar_frame(void) {
    if (!ar_on()) return;
    double now = mono_ms();
    if (AR.phase == AR_LOADING) {                        /* rejoined: until the host's world runs here */
        if (S && rig_det_mp_ready() && !dsnet_needs_state(mp_client(S))) {
            rig_log("mp: rejoined by itself after %.1f s (%d tries)", (now - AR.t0) / 1000, AR.tries);
            AR.phase = AR_OFF; AR.done++;
        } else if (!S) AR.phase = AR_OFF;               /* ended another way (end_session_c said why) */
        return;
    }
    if (now - AR.t0 > ar_budget_ms()) { ar_give_up(MPM_END_LINK_LOST, TR("Connection to the host lost")); return; }
    if (AR.phase == AR_WAIT) {
        if (now < AR.next) return;
        AR.tries++; AR.att_t0 = now;
        if (!strncmp(AR.cfg.host_addr, "steam:", 6)) {
            if (!steam_ready()) { AR.next = now + 2000; AR.tries--; return; }
            uint64_t lobby = strtoull(AR.cfg.host_addr + 6, NULL, 10);
            AR.sj = lobby ? dsnet_steam_join_lobby(lobby, mp_build_id(), MP_MOD_VERSION) : NULL;
            if (!AR.sj) { ar_retry("Steam lobby join did not start"); return; }
            AR.phase = AR_STEAM;
        } else {
            AR.k = dsnet_connect_start(AR.cfg.host_addr, AR.cfg.port, 4000);
            if (!AR.k) { ar_retry("connect did not start"); return; }
            AR.phase = AR_CONNECT;
        }
        rig_log("mp: rejoin try %d (%s:%u)", AR.tries, AR.cfg.host_addr, (unsigned)AR.cfg.port);
        return;
    }
    if (AR.phase == AR_CONNECT) {
        int r = dsnet_connect_poll(AR.k);
        if (!r) return;
        if (r != 1) { char w[32]; snprintf(w, sizeof w, "connect %d", r); ar_retry(w); return; }
        dsnet_connect_adopt(AR.k); dsnet_connect_free(AR.k); AR.k = NULL;
        ar_hello(AR.cfg.host_addr, AR.cfg.port);
        return;
    }
    if (AR.phase == AR_STEAM) {
        uint16_t port = 0;
        int r = dsnet_steam_join_poll(AR.sj, &port);
        if (!r) { if (now - AR.att_t0 > 20000) ar_retry("Steam lobby: no answer in 20 s"); return; }
        if (r < 0) { char e[160]; ar_retry(dsnet_steam_join_error_text(AR.sj, e, sizeof e)); return; }
        ar_hello("127.0.0.1", port);
        return;
    }
    if (AR.phase == AR_HELLO) {
        int why = 0, r = mp_start_poll(&AR.ps, &why);
        if (!r) { if (now - AR.att_t0 > 20000) ar_retry("no WELCOME in 20 s"); return; }
        if (r < 0) {
            if (ar_final_reject(why)) { ar_give_up(MPM_END_REFUSED, reject_text(why)); return; }
            char w[48]; snprintf(w, sizeof w, "no WELCOME (reject reason %d)", why); ar_retry(w); return;
        }
        rig_det_disarm();                               /* then armed again: lock, the host's join point loads */
        S = AR.ps; AR.ps = NULL;
        cfg = AR.cfg; cfg_ok = 1; start_failed = 0; last_reject = 0; modset_unshown = 0; ended = 0;
        if (AR.sj) { steam_join = AR.sj; AR.sj = NULL; join_lobby_id = strtoull(cfg.host_addr + 6, NULL, 10); }
        S_gen++; ord_mp_attach(S); mp_bridge_attach(S); trn_set_role(0); rig_det_arm();
        AR.phase = AR_LOADING;
        rig_log("mp: rejoin try %d: in (player %d), waiting for the host's world", AR.tries, dsnet_player_id(mp_client(S)));
    }
}
/* mpmenu (dlsym): 0 none, 1 trying to rejoin, 2 rejoined, loading the host's world */
__attribute__((visibility("default"))) int mp_game_autorejoin(void) { return !ar_on() ? 0 : AR.phase == AR_LOADING ? 2 : 1; }
/* mpmenu (dlsym): the Cancel of "Connection lost, rejoining...": the title at once, no notice */
__attribute__((visibility("default"))) void mp_game_autorejoin_cancel(void) {
    if (!ar_on()) return;
    rig_log("mp: rejoin cancelled by the player (try %d, %.1f s)", AR.tries, (mono_ms() - AR.t0) / 1000);
    ar_off();
    if (S || steam_join) mp_steam_leave();
    rig_det_disarm(); ended = 0; quit_pending = 1;
}

/* Every frame, title screen too (rig_frame): Steam bridge for a joiner, accepted Steam invites. */
void mp_game_poll(void) {
    /* Stock "Quit to title" (or any way back to the title) while in a session = leave it at once, so the others
       get PLAYER_LEAVE now and do not wait for this copy. Loads of an mp save also pass the title (a running campaign
       is closed first), so not while one is in progress. */
    if (S && rig_det_mp_ready() && !host_reload) played = 1;
    if (S && played && scene() == 1 && !host_reload && !sync_file_pending) {
        mp_stats st; mp_get_stats(S, &st);
        if (!st.loading && !st.needs_state) { rig_log("mp: back on the title: leaving the session"); mp_steam_leave(); }
    }
    if (sync_file_pending && rig_det_mp_ready() && !host_reload) {
        sync_file_pending = 0; sync_file_delete("load done"); load_t0 = 0;
        free(retry_json); free(retry_det); retry_json = retry_det = NULL; pending_since = 0;
    }
    /* load stuck? On the title (the campaign was closed, then the preflight failed) or still in the old campaign
       (preflight failed before closing it: det holds, never locks). Not while the game is busy loading. */
    if (sync_file_pending && retry_json && (scene() == 1 || scene() == 2) && !busy() && !rig_det_mp_ready()) {
        double now = mono_ms();
        if (!pending_since) pending_since = now;
        char p[1400]; snprintf(p, sizeof p, "%s/data/Saves/%s.json", rig_dir, MP_SAVE_NAME);
        struct stat sb; int gone = stat(p, &sb) != 0;
        if ((gone ? now - pending_since > 3000 : now - pending_since > 20000) && load_retries < 2) {
            load_retries++; pending_since = now;
            FILE *f = fopen(p, "wb");
            if (f) { fwrite(retry_json, 1, retry_n, f); fclose(f); }
            rig_det_state_set(retry_det);
            int ok = rig_load_save_file(p);
            rig_log("mp: mp load stuck (scene %d, %s): written again and re-queued, try %d: %s",
                    scene(), gone ? "file was gone" : "20 s", load_retries, ok ? "queued" : "FAILED");
        }
    } else pending_since = 0;
    if (guest_world && !S && scene() == 1) guest_world = 0;    /* back on the title with no session: own saves again */
    if (!S && scene() == 1) mp_moddata_session_over();        /* ... and the own mod data files (mp_moddata.c) */
    if (S && !cfg.host) {                                      /* the host's mod data files were refused: no load, the join ends */
        char why[400]; int r = mp_moddata_refused(why, sizeof why);
        if (r) {
            char id[64] = "", m[400]; const char *c = strstr(why, ": ");
            if (c && c - why < (long)sizeof id) { snprintf(id, sizeof id, "%.*s", (int)(c - why), why); for (char *q = id; *q; q++) if (*q == ' ' || *q == '"') { id[0] = 0; break; } }
            if (r == 1 && id[0]) snprintf(m, sizeof m, TR("Could not join: the mod %s has more data files than can be sent (over 1 MB)"), id);
            else if (id[0]) snprintf(m, sizeof m, TR("Could not join: the data files of the mod %s could not be copied from the host"), id);
            else snprintf(m, sizeof m, "%s", TR("Could not join: the host's mod data files could not be copied"));
            mp_moddata_clear_refusal();
            int in_world = scene() != 1;
            end_session_c(MPM_END_REFUSED, m);
            if (in_world) quit_pending = 1;                    /* a later join point (reload) in a running world: back to the title */
        }
    }
    if (S && !rig_det_locked()) mp_frame(S, 0);              /* not locked yet (title / loading): only runs a pending
                                                                save load; steps wait for ready() */
    if (steam_join && !S) {
        uint16_t port = 0;
        int r = dsnet_steam_join_poll(steam_join, &port);
        if (r == 1) {
            mp_config c = cfg; snprintf(c.host_addr, sizeof c.host_addr, "127.0.0.1"); c.port = port;
            int why = 0;
            set_uid();
            S = mp_start(&c, &api, &why);                    /* waits for the WELCOME (connect_timeout_ms) */
            last_reject = S ? 0 : why; modset_unshown = last_reject == DSNET_REJ_MODSET;
            if (S) { S_gen++; ord_mp_attach(S); mp_bridge_attach(S); trn_set_role(0); rig_det_arm(); }
            else end_session_c(MPM_END_REFUSED, reject_text(why));
        } else if (r < 0) {
            char e[160], m[240]; snprintf(m, sizeof m, TR("Could not join: %s"), dsnet_steam_join_error_text(steam_join, e, sizeof e));
            end_session_c(MPM_END_REFUSED, m);
        }
    } else if (S && !cfg.host && ((steam_join && dsnet_steam_join_poll(steam_join, NULL) < 0) ||
                                   dsnet_is_disconnected(mp_client(S)))) {   /* host gone (Steam link or TCP) */
        /* ux_flow_v10 #2: only a BYE from the server means the host ended it; else our own link dropped and the
           host is waiting for us (auto pause + "Wait / Keep playing" on his side) */
        int sf = dsnet_save_failed(mp_client(S));
        int code = sf ? MPM_END_OTHER : dsnet_bye_reason(mp_client(S)) == DSNET_BYE_SPECTATORS_OFF ? MPM_END_SPECT_OFF
                 : dsnet_host_left(mp_client(S)) ? MPM_END_HOST_LEFT : MPM_END_LINK_LOST;
        if (code == MPM_END_LINK_LOST && ar_wanted()) ar_start();   /* owner 2026-10-20: rejoin by itself, no title */
        else { end_session_c(code, sf == DSNET_SAVE_FAIL_HOST ? TR("The host's game could not save the world for you. Try to join again")
                    : sf == DSNET_SAVE_FAIL_TIMEOUT ? TR("The host's world did not arrive. Try to join again")
                    : code == MPM_END_SPECT_OFF ? TR("The host turned spectators off")
                    : code == MPM_END_HOST_LEFT ? TR("The host left the game") : TR("Connection to the host lost"));
        quit_pending = 1; }
    }
    ar_frame();
    /* host gone: back to the title as soon as the game is not mid-load (a load in progress is finished first) */
    if (quit_pending) {
        int sc = scene();
        if (sc == 1) { quit_pending = 0; rig_log("mp: on the title after the host left"); }
        else if (sc == 2 && !busy()) {
            static double last_try;
            double now = mono_ms();
            if (now - last_try > 2000) { last_try = now; quit_to_title(); }   /* retried until the title shows */
        }
    }
    if (S) mpx_frame(MP_FRAME_SESSION);                /* Custom Modes (FE poll + mailbox) */
    steamcb_frame();
    if (!S && !steam_join && (steam_ready() || cb_test_join)) {
        uint64_t lobby = dsnet_steam_take_join_request();
        if (lobby) {
            mp_config c; mp_config_defaults(&c);
            if (cfg_ok) c = cfg;
            const char *n = dsnet_steam_my_name(); if (*n) snprintf(c.name, sizeof c.name, "%s", n);
            snprintf(c.host_addr, sizeof c.host_addr, "steam:%llu", (unsigned long long)lobby);
            char host[48] = "";
            uint64_t owner = dsnet_steam_lobby_owner(lobby);
            dsnet_steam_friend fr[128]; int nf = owner ? dsnet_steam_friends(fr, 128) : 0;
            for (int i = 0; i < nf; i++) if (fr[i].steamid == owner) snprintf(host, sizeof host, "%s", fr[i].name);
            invite_accepted(&c, host, "Steam");
        }
    }
    if (invite_open && (S || steam_join)) invite_open = 0;   /* joined some other way meanwhile */
}

/* ---------------------------------------------------------------- Steam menu API (mp_steam.h) */
int mp_steam_host(const char *save, const mp_config *lobby_cfg) {
    if (S || steam_join) return -1;
    if (!steam_ready()) return -3;
    if (save && *save) {
        char p[1400];
        if (strchr(save, '/')) snprintf(p, sizeof p, "%s", save);
        else snprintf(p, sizeof p, "%s/data/Saves/%s%s", rig_dir, save, strstr(save, ".json") ? "" : ".json");
        if (!rig_load_save_file(p)) { rig_log("mp: host save %s did not load", p); return -4; }
    }
    mp_config c; mp_config_defaults(&c);
    if (lobby_cfg) c = *lobby_cfg;
    const char *n = dsnet_steam_my_name(); if (*n && (!lobby_cfg || !lobby_cfg->name[0])) snprintf(c.name, sizeof c.name, "%s", n);
    /* Steam guests come through the bridge (loopback); the same server also takes direct TCP on cfg port
       (owner: "Direct: <ip>:<port>" backup), bound to 0.0.0.0. Port taken -> any free port (mp_server_port). */
    int r = mp_game_host(&c);
    if (r == -2 && c.port) { rig_log("mp: port %u busy, using any free port", c.port); c.port = 0; r = mp_game_host(&c); }
    if (r) return r;
    if (!steam_host) { end_session(TR("Steam lobby could not be created")); return -3; }
    return 0;
}
int mp_steam_invite(void) { return mp_game_steam_invite(); }
int mp_steam_test_friends(void) {
    static int t = -1;
    if (t < 0) { const char *e = getenv("DSRIG_TEST_STEAMFRIENDS"); t = e && *e == '1' && (getenv("DSRIG_BATCH") || getenv("DSRIG_HIDEWIN") || getenv("DSMP_TEST")); }
    return t;
}
/* fake friends for the test path: ids 1001.. (never real Steam ids), mixed states, unsorted */
static const struct { const char *name; int state, in_game; } test_fr[] = {
    { "Offline Olaf", 0, 0 }, { "Busy Bea", 2, 0 }, { "Playing Pia", 1, 1 }, { "Away Ana", 3, 0 }, { "zed online", 1, 0 },
    { "Offline Bob", 0, 0 }, { "Fails Fred", 1, 0 }, { "Offline Cy", 0, 0 }, { "Online Al", 1, 0 }, { "Snooze Sam", 4, 0 },
    { "Offline Dee", 0, 0 }, { "Offline Eve", 0, 0 }, { "Online Uli", 6, 0 }, { "Offline Gus", 0, 0 }, { "Offline Hal", 0, 0 },
    { "Offline Ivy", 0, 0 }, { "Offline Jo", 0, 0 }, { "Offline Kit", 0, 0 }, { "Offline Lu", 0, 0 },
    { "\xE5\xB1\xB1\xE7\x94\xB0 Long Name Friend Number Twenty", 1, 0 } };
int mp_steam_invite_friend(uint64_t id) {
    if (mp_steam_test_friends()) {                           /* test path: Steam is never called */
        int rc = id == 1007 ? -1 : 0;
        rig_log("mp: test invite to fake friend %llu: rc %d (Steam not called)", (unsigned long long)id, rc);
        return rc;
    }
    int rc = steam_host ? dsnet_steam_host_invite_friend(steam_host, id) : -1;
    rig_log("mp: Steam invite to a friend: rc %d%s", rc, steam_host ? "" : " (no Steam lobby)");
    return rc;
}
int mp_steam_friends(dsnet_steam_friend *out, int max) {
    if (mp_steam_test_friends()) {
        int n = 0;
        for (size_t i = 0; i < sizeof test_fr / sizeof *test_fr && n < max; i++, n++) {
            memset(&out[n], 0, sizeof out[n]); out[n].steamid = 1001 + i; out[n].state = test_fr[i].state; out[n].in_game = test_fr[i].in_game;
            snprintf(out[n].name, sizeof out[n].name, "%s", test_fr[i].name);
        }
        return n;
    }
    return steam_ready() ? dsnet_steam_friends(out, max) : 0;
}
int mp_steam_overlay_enabled(void) {
    if (mp_steam_test_friends()) return 0;
    return steam_ready() ? dsnet_steam_overlay_enabled() : -1;
}
int mp_steam_join(uint64_t lobby) {
    mp_config c; mp_config_defaults(&c);
    if (cfg_ok) c = cfg;
    if (!steam_ready()) return -3;
    const char *n = dsnet_steam_my_name(); if (*n) snprintf(c.name, sizeof c.name, "%s", n);
    snprintf(c.host_addr, sizeof c.host_addr, "steam:%llu", (unsigned long long)lobby);
    return mp_game_join(&c);
}
void mp_steam_leave(void) {
    int was = S || steam_join || steam_host;
    end_session(TR("You left the game"));
    if (was) ended = 0;                                      /* own choice: no message */
}
void mp_steam_ack(void) { ended = 0; ended_msg[0] = 0; ended_code = MPM_END_OTHER; }
int mp_steam_end_code(void) { return ended ? ended_code : MPM_END_OTHER; }
const char *mp_steam_end_text(void) { return ended ? ended_msg : ""; }
/* mpmenu (lan_v8 owner feedback): a guest's "Leave multiplayer" leaves the session and goes to the title at once (the
   world on screen is the host's); the same no-autosave quit as when the host leaves. */
__attribute__((visibility("default"))) void mp_game_leave_to_title(void) {
    int guest = S && !cfg.host;
    mp_steam_leave();
    if (guest) { quit_pending = 1; rig_log("mp: guest left: back to the title"); }
}
/* lobby Quit (owner 2026-10-20): leave the session (host: every guest gets "The host left the game"), then the title for
   the host too. The same no-autosave quit as above: the stock "Quit to title" asks no save question (SystemMenuView
   OnQuitToTitlePressed = a Yes/No box only), and the lobby runs before Start (the world is still the loaded save). */
__attribute__((visibility("default"))) void mp_game_quit_to_title(void) {
    mp_steam_leave();
    quit_pending = 1; rig_log("mp: Quit: left the session, back to the title");
}

void mp_steam_state(mp_steam_info *o) {
    memset(o, 0, sizeof *o);
    o->steam = steam_ok == 1 || (mp_steam_test_friends() && S && cfg.host); o->player = -1;   /* test path: a TCP host's lobby looks like Steam's */
    o->is_host = (S && cfg.host) || steam_host;
    o->lobby = steam_host ? dsnet_steam_host_lobby(steam_host) : join_lobby_id;
    if (o->lobby == ~0ull) o->lobby = 0;
    if (ended && !S && !steam_join) { o->state = MP_STEAM_ENDED; o->phase = MP_PH_FAILED; snprintf(o->msg, sizeof o->msg, "%s", ended_msg); dsi_utf8_fix_end(o->msg); return; }
    if (!S) { o->state = steam_join ? MP_STEAM_JOINING : MP_STEAM_IDLE; o->phase = steam_join ? MP_PH_CONNECTING : MP_PH_IDLE; return; }
    dsnet_client *dc = mp_client(S);
    o->player = dsnet_player_id(dc);
    uint32_t pm = dsnet_present_mask(dc);
    for (int i = 0; i < 32 && o->nplayers < 8; i++) if (pm >> i & 1) {
        const char *n = dsnet_player_name(dc, i);
        o->players[o->nplayers].id = i;
        snprintf(o->players[o->nplayers].name, sizeof o->players[o->nplayers].name, "%s", n ? n : "");
        o->nplayers++;
    }
    const char *hn = dsnet_player_name(dc, 0);
    snprintf(o->host_name, sizeof o->host_name, "%s", hn ? hn : "");
    if (cfg.host) {
        o->state = o->nplayers > 1 ? MP_STEAM_IN_GAME : MP_STEAM_HOSTING;
        o->phase = steam_host && !o->lobby ? MP_PH_CREATING_LOBBY : o->nplayers > 1 ? MP_PH_IN_GAME : MP_PH_LOBBY_READY;
    } else {
        int ready = o->player >= 0 && !dsnet_needs_state(dc) && rig_det_mp_ready();
        o->state = ready ? MP_STEAM_IN_GAME : MP_STEAM_JOINING;
        o->phase = ready ? MP_PH_IN_GAME : o->player < 0 ? MP_PH_CONNECTING : dsnet_needs_state(dc) ? MP_PH_WAITING_SAVE : MP_PH_LOADING;
        if (o->phase == MP_PH_WAITING_SAVE && dsnet_window_mask(dc) & 1u) o->phase = MP_PH_HOST_WINDOW;   /* the host must close a box first */
    }
}

int mp_game_active(void) { return cfg_ok || S || ar_on(); }

int mp_game_frame(void) {
    if (!cfg_ok) return 0;
    if (!S && !start_failed && !steam_join && !cfg.host) rj_note(&cfg);           /* mp.json guest: how to join again (hostmods) */
    if (!S && !start_failed && !steam_join && start_now(&cfg)) {                     /* mp.json session */
        start_failed = 1;
        if (last_reject == DSNET_REJ_MODSET) { end_session_c(MPM_END_REFUSED, reject_text(last_reject)); return 0; }   /* wrong mods: tell the player (mpmenu notice) */
    }
    if (!S) return 0;
    if (cfg.host && !owners_restored && rig_det_mp_ready() && !host_reload) owners_restore();   /* before the first tick */
    if (cfg.host && rig_det_mp_ready() && !host_reload) {   /* F17: tell the server which world runs (WELCOME of later joiners) */
        static Guid sent; static mp_session *sent_s;
        Obj c = cdc(); Obj clan = c ? AT(c, 0x50, Obj) : NULL;
        if (clan) {
            Guid g = AT(clan, 0x10, Guid);
            if ((g.lo || g.hi) && (memcmp(&g, &sent, 16) || sent_s != S)) {
                char nm[32] = ""; Obj s = AT(clan, 0x20, Obj); int k = 0;      /* ClanDataContainer.ClanName (UTF-16 -> UTF-8) */
                if (s) { int n = AT(s, 0x10, int32_t); const uint16_t *u = (const uint16_t *)((char *)s + 0x14);
                    for (int i = 0; i < n && k < 28; i++) { uint16_t ch = u[i];
                        if (ch < 0x80) nm[k++] = (char)ch;
                        else if (ch < 0x800) { nm[k++] = (char)(0xC0 | ch >> 6); nm[k++] = (char)(0x80 | (ch & 63)); }
                        else { nm[k++] = (char)(0xE0 | ch >> 12); nm[k++] = (char)(0x80 | (ch >> 6 & 63)); nm[k++] = (char)(0x80 | (ch & 63)); } }
                    nm[k] = 0; }
                dsnet_set_world(mp_client(S), (const uint8_t *)&g, nm);
                char gs[40]; guid_str(g, gs); rig_log("mp: hosting world %s (%s)", gs, nm);
                sent = g; sent_s = S;
            }
        }
    }
    mp_frame(S, 0);
    trn_flow_frame();                                        /* busy edges -> dsnet, 1x after a map change */
    /* Each time the game becomes ready again (first lock, host's own join-point reload, resync), put the session's
       speed / pause back into the local GameSpeedSetting. The load flow leaves it paused, and mp only re-shows it
       when the session speed changes, so the host kept a paused local speed: animations (Animator speed follows
       the game speed) froze and death animations never played, while the sim ran. */
    static int was_ready;
    int ready_now = rig_det_mp_ready() && !host_reload;
    if (ready_now && !was_ready) {
        mp_stats st; mp_get_stats(S, &st);
        g_show(NULL, st.speed ? st.speed : 1, st.paused);
        Obj gs = speed_setting();
        rig_log("mp: ready again: local speed set to %d%s (now %d)", st.speed ? st.speed : 1, st.paused ? " paused" : "", gs ? AT(gs, 0x10, int32_t) : -1);
    }
    was_ready = ready_now;
    if (host_reload && !trn_flow_busy()) {                   /* after the frame's steps: reload what was sent (never inside a map change) */
        char p[1400]; snprintf(p, sizeof p, "%s/data/Saves/%s.json", rig_dir, MP_SAVE_NAME);
        rig_det_state_set(host_det);
        int ok = rig_load_save_file(p);
        rig_log("mp: host reloads its join-point save: %s", ok ? "queued" : "FAILED");
        if (test_race[0]) {                                  /* reproduce the 2026-10-13 hang: something deletes mp_sync now */
            char p2[1400]; snprintf(p2, sizeof p2, "%s/data/Saves/%s.json", rig_dir, MP_SAVE_NAME);
            if (!strcmp(test_race, "autosave")) {           /* the game's own autosave + cleanup (CampaignSaveHelper.SaveAutoSaveFile) */
                Obj eh = mf ? AT(mf, 0x50, Obj) : NULL; Obj ce = eh ? AT(eh, 0x20, Obj) : NULL;
                Obj sh = ce ? ATF(ce, "Refactor.Main.Event", "CampaignEventHandler", "_campaignSaveHelper", 0xA8, Obj) : NULL;
                Obj ld = mf ? ATF(mf, "Refactor.Main", "MainFlow", "_campaignSaveLoader", 0x180, Obj) : NULL;
                Obj a = ld ? ATF(ld, "Refactor", "CampaignSaveLoader", "_campaignSettingContainer", 0x18, Obj) : NULL, cs = a ? AT(a, 0x20, Obj) : NULL;
                bool iron = cs ? AT(cs, 0x24, bool) : false;
                if (cs) AT(cs, 0x24, bool) = true;           /* as during the real map-change autosave (iron flag on) */
                if (sh) {
                    if (rig_is_ref_build()) F(0xFCB300, bool (*)(Obj, void *))(sh, NULL);
                    else F(0xFCB300, bool (*)(Obj, Obj, void *))(sh, NULL, NULL);
                }
                if (cs) AT(cs, 0x24, bool) = iron;
            } else if (!strcmp(test_race, "game")) F(VA_SAVE_DELETE, void (*)(Obj, Obj, void *))(ATF(mf, "Refactor.Main", "MainFlow", "_campaignSaveLoader", 0x180, Obj), F(0x6F9738, Obj (*)(const char *))(MP_SAVE_NAME), NULL);
            else unlink(p2);                                 /* "raw": the file is just gone */
            struct stat sb;
            rig_log("mp: test race '%s' after the reload was queued: mp_sync.json %s", test_race, stat(p2, &sb) == 0 ? "still there" : "GONE");
            test_race[0] = 0;
        }
        if (ok) sync_file_pending = 1; else sync_file_delete("reload failed");
        host_reload = 0;
    }
    return 1;
}

/* ---------------------------------------------------------------- socket commands */
static char *merr(const char *m) { Buf b = {0}; bput(&b, "{\"ok\":false,\"error\":"); bstr(&b, m); bput(&b, "}"); return b.p; }
static char *mok(int rc) { Buf b = {0}; bput(&b, "{\"ok\":%s,\"rc\":%d}", rc == 0 ? "true" : "false", rc); return b.p; }

void mp_game_status(Buf *b) {
    if (!cfg_ok && !ar_on() && !AR.done && !AR.failed) return;
    if (!S) { bput(b, ",\"mp\":{\"started\":false,\"failed\":%s,\"autorejoin\":%d,\"ar_tries\":%d,\"ar_done\":%d,\"ar_failed\":%d}",
                   start_failed ? "true" : "false", mp_game_autorejoin(), AR.tries, AR.done, AR.failed); return; }
    bput(b, ",\"ar\":{\"autorejoin\":%d,\"tries\":%d,\"done\":%d,\"failed\":%d}", mp_game_autorejoin(), AR.tries, AR.done, AR.failed);
    mp_stats st; mp_get_stats(S, &st);
    bput(b, ",\"mp\":{\"started\":true,\"host\":%s,\"player\":%d,\"timer\":%u,\"ticks\":%llu,\"speed\":\"%s\",\"paused\":%s,"
            "\"desynced\":%s,\"needs_state\":%s,\"loading\":%s,\"orders\":%u,\"orders_dropped_owner\":%u,\"orders_bad\":%u,"
            "\"loads\":%u,\"saves\":%u,\"desyncs\":%u,\"allow_pause\":%d,\"allow_speedup\":%d",
         cfg.host ? "true" : "false", st.player, st.timer, (unsigned long long)st.ticks, mp_speed_name(st.speed, 0), st.paused ? "true" : "false",
         st.desynced ? "true" : "false", st.needs_state ? "true" : "false", st.loading ? "true" : "false",
         st.orders_applied, st.orders_dropped_owner, st.orders_bad, st.loads, st.saves, st.desyncs,
         mp_allow_pause(S), mp_allow_speedup(S));
    bput(b, ",\"full_ok\":%u,\"full_fails\":%u,\"full_ms_max\":%.0f", st.full_ok, st.full_fails, st.full_ms_max);
    bput(b, ",\"deep_ok\":%u,\"deep_fails\":%u,\"deep_missing\":%u,\"deep_other\":%u", st.deep_ok, st.deep_fails, st.deep_missing, st.deep_other);
    bput(b, ",\"partials\":%u,\"partial_fails\":%u,\"reports_sent\":%u,\"reports_saved\":%u,\"patch_state\":%d,\"report_seq\":%u,\"report_path\":",
         st.partials, st.partial_fails, st.reports_sent, st.reports_saved, dsnet_patch_state(mp_client(S)), report_seq);
    bstr(b, report_path);
    bput(b, ",\"guest_world\":%s,\"saves_blocked\":%llu,\"hub_saves_blocked\":%llu,\"sync_files_deleted\":%llu,\"sync_file_pending\":%s,\"cache_refreshes\":%llu,\"game_deletes_blocked\":%llu,\"load_retries\":%d",
         guest_world ? "true" : "false", (unsigned long long)saves_blocked, (unsigned long long)hub_saves_blocked, (unsigned long long)sync_files_deleted, sync_file_pending ? "true" : "false", (unsigned long long)cache_refreshes, (unsigned long long)game_deletes_blocked, load_retries);
    bput(b, ",\"load_stab_skips\":%u,\"load_poll_frames\":%u,\"join_fast\":%d,\"load_fade_skips\":%u", stab_skips, poll_frames, fast_opt(), fade_skips);
    dsnet_client *dc = mp_client(S);
    {   /* owner tables (cross-play check: same on every peer) and why a desync was flagged (bit 1 game, 2 owners) */
        uint64_t hu = 0, hi = 0; int nu = 0, ni = 0;
        dsnet_owner_hashes(dc, &hu, &hi, &nu, &ni);
        bput(b, ",\"own_hash\":\"%016llx\",\"item_hash\":\"%016llx\",\"n_own\":%d,\"n_item\":%d,\"desync_reason\":%d",
             (unsigned long long)hu, (unsigned long long)hi, nu, ni, dsnet_desync_reason(dc));
    }
    uint32_t pm = dsnet_present_mask(dc);
    bput(b, ",\"present\":%u,\"story_pause_mask\":%u,\"busy_mask\":%u,\"votes\":[", pm, dsnet_story_pause_mask(dc), dsnet_busy_mask(dc));
    for (int i = 0, k = 0; i < 32; i++) if (pm & (1u << i)) { int sp = 0, pa = 0; dsnet_vote_of(dc, i, &sp, &pa); bput(b, "%s[%d,%d,%d]", k++ ? "," : "", i, sp, pa); }
    bput(b, "]");
    {   /* spectators (outside the sim): this copy's role, the server's list, the host's counters */
        dsnet_server_stats ss; int hs = mp_server_stats(S, &ss) == 0;
        bput(b, ",\"spectator\":%s,\"spectators\":%u,\"spectators_allowed\":%d,\"bye_reason\":%d",
             dsnet_is_spectator(dc) ? "true" : "false", dsnet_spectator_mask(dc), dsnet_spectators_allowed(dc), dsnet_bye_reason(dc));
        if (hs) bput(b, ",\"srv_spectators\":%u,\"srv_spect_saves\":%u,\"srv_spect_join_points\":%u,\"srv_held\":%u", ss.spectators, ss.spectator_saves, ss.spectator_join_points, ss.held_steps);
    }
    bput(b, "}");
}

char *mp_game_exec(const char *cmd, const char *line) {
    if (strncmp(cmd, "mp_", 3)) return NULL;
    if (!strncmp(cmd, "mp_steam_", 9)) {
        char sv[512] = ""; double v;
        if (!strcmp(cmd, "mp_steam_host")) { jstr(line, "save", sv, sizeof sv); return mok(mp_steam_host(sv, NULL)); }
        if (!strcmp(cmd, "mp_steam_join")) { if (!jstr(line, "lobby", sv, sizeof sv)) return merr("need lobby"); return mok(mp_steam_join(strtoull(sv, NULL, 10))); }
        if (!strcmp(cmd, "mp_steam_invite")) return mok(mp_steam_invite());
        if (!strcmp(cmd, "mp_steam_invite_friend")) { if (!jstr(line, "steamid", sv, sizeof sv)) return merr("need steamid"); return mok(mp_steam_invite_friend(strtoull(sv, NULL, 10))); }
        if (!strcmp(cmd, "mp_steam_leave")) { mp_steam_leave(); return mok(0); }
        if (!strcmp(cmd, "mp_steam_ack")) { mp_steam_ack(); return mok(0); }
        if (!strcmp(cmd, "mp_steam_state")) {
            mp_steam_info st; mp_steam_state(&st); (void)v;
            static const char *nm[] = { "idle", "hosting", "joining", "in_game", "ended" };
            Buf b = {0};
            bput(&b, "{\"ok\":true,\"state\":\"%s\",\"steam\":%d,\"host\":%d,\"player\":%d,\"lobby\":\"%llu\",\"msg\":",
                 nm[st.state], st.steam, st.is_host, st.player, (unsigned long long)st.lobby);
            bstr(&b, st.msg); bput(&b, ",\"players\":[");
            for (int i = 0; i < st.nplayers; i++) { bput(&b, "%s{\"id\":%d,\"name\":", i ? "," : "", st.players[i].id); bstr(&b, st.players[i].name); bput(&b, "}"); }
            bput(&b, "]}");
            return b.p;
        }
        return merr("unknown mp_steam cmd");
    }
    if (!strcmp(cmd, "mp_test_invite")) {                 /* test (F9): an accepted invite over TCP (the rig has no Steam) */
        char h[256] = "127.0.0.1", nm[48] = "Host"; double port = 0; jstr(line, "host", h, sizeof h); jnum(line, "port", &port); jstr(line, "from", nm, sizeof nm);
        mp_config c; mp_config_defaults(&c); c.host = 0; snprintf(c.host_addr, sizeof c.host_addr, "%s", h); c.port = (uint16_t)port; snprintf(c.name, sizeof c.name, "Guest");
        invite_accepted(&c, nm, "test");
        Buf b = {0}; bput(&b, "{\"ok\":true,\"pending\":%d,\"session\":%d}", invite_open, S != NULL); return b.p;
    }
    if (!strcmp(cmd, "mp_steamcb")) {                     /* test: the Steam callback slot (where, swapped, counts) */
        Buf b = {0};
        bput(&b, "{\"ok\":true,\"state\":%d,\"by\":\"%s\",\"slot_rva\":\"0x%lx\",\"wrapped\":%d,\"swaps\":%llu,\"total\":%llu,\"fed\":%llu}",
             cb_state, cb_by, cb_slot ? (unsigned long)((uintptr_t)cb_slot - ds_base) : 0UL, cb_slot && *cb_slot == (void *)cb_wrap,
             (unsigned long long)cb_swaps, (unsigned long long)cb_total, (unsigned long long)cb_fed);
        return b.p;
    }
    if (!strcmp(cmd, "mp_test_steamcb")) {                /* test (steamaccept): a synthetic GameLobbyJoinRequested through the REAL slot */
        char lb[32] = "109775241000000001"; jstr(line, "lobby", lb, sizeof lb);
        steamcb_frame();
        if (cb_state != 1) return merr("Steam callback slot not found");
        if (*cb_slot && *cb_slot != (void *)cb_wrap && cb_orig != test_getnext) return merr("the game's real Steam fills the slot: not in a test copy");
        if (!*cb_slot) *cb_slot = (void *)test_getnext;    /* the rig has no Steam: stands in for the game's lazy fill */
        steamcb_frame();                                  /* the same swap as every frame */
        test_lobby = strtoull(lb, NULL, 10); test_q = 0;
        uint64_t t0 = cb_total, f0 = cb_fed;
        Buf b = {0}; bput(&b, "{\"ok\":true,\"wrapped\":%d,\"in\":[", *cb_slot == (void *)cb_wrap);
        for (int i = 0; i < (int)(sizeof test_ids / sizeof test_ids[0]); i++) bput(&b, "%s%d", i ? "," : "", test_ids[i]);
        bput(&b, "],\"out\":[");
        steam_cbmsg m; int n = 0;                          /* RunFrame's loop: call what the slot holds until false */
        while (n < 16 && ((steam_getnext_fn)*cb_slot)(1, &m)) bput(&b, "%s[%d,%d,%d]", n++ ? "," : "", m.id, m.cub, m.param == test_param[test_q - 1]);
        cb_test_join = 1;
        bput(&b, "],\"through\":%llu,\"fed\":%llu,\"scene\":%d}", (unsigned long long)(cb_total - t0), (unsigned long long)(cb_fed - f0), scene());
        return b.p;
    }
    if (!strcmp(cmd, "mp_invite_answer")) { double v; if (!jnum(line, "choice", &v)) return merr("need choice 0|1|2"); return mok(mp_game_invite_answer((int)v)); }
    if (!strcmp(cmd, "mp_expect_world")) {                /* test (F17): the next join is for this campaign id */
        char id[64] = ""; jstr(line, "id", id, sizeof id); mp_game_expect_world(id);
        Buf b = {0}; bput(&b, "{\"ok\":true,\"last_reject\":%d,\"other_world\":", last_reject); bstr(&b, mp_last_other_world()); bput(&b, "}"); return b.p;
    }
    if (!strcmp(cmd, "mp_world")) {                       /* test (F17): this copy's campaign id + the host world it was told */
        char gs[40] = ""; Obj c = cdc(); Obj clan = c ? AT(c, 0x50, Obj) : NULL; if (clan) guid_str(AT(clan, 0x10, Guid), gs);
        Buf b = {0}; bput(&b, "{\"ok\":true,\"campaign\":"); bstr(&b, gs); bput(&b, ",\"last_reject\":%d,\"other_world\":", last_reject); bstr(&b, mp_last_other_world());
        bput(&b, ",\"invite_pending\":%d,\"session\":%d,\"guest_world\":%d,\"ended\":", invite_open, S != NULL, guest_world); bstr(&b, ended ? ended_msg : ""); bput(&b, "}"); return b.p;
    }
    if (!cfg_ok) return merr("mp off (no mp.json and no lobby session)");
    if (!strcmp(cmd, "mp_status")) { Buf b = {0}; bput(&b, "{\"ok\":true"); mp_game_status(&b); bput(&b, "}"); return b.p; }
    if (!S) return merr("mp session not started (it starts at the first locked frame)");
    char gs[64]; Guid g; double v, x, y;
    if (!strcmp(cmd, "mp_move")) {
        if (!jstr(line, "guid", gs, sizeof gs) || !guid_parse(gs, &g) || !jnum(line, "x", &x) || !jnum(line, "y", &y)) return merr("need guid, x, y");
        return mok(mp_order_move(S, (const uint8_t *)&g, (int32_t)x, (int32_t)y));
    }
    if (!strcmp(cmd, "mp_pause")) { if (!jnum(line, "on", &v)) return merr("need on 0|1"); return mok(mp_vote_pause(S, v != 0)); }
    if (!strcmp(cmd, "mp_speed")) { if (!jnum(line, "speed", &v)) return merr("need speed 1 (normal) or 2 (fast 3.5x)"); return mok(mp_vote_speed(S, (int)v)); }
    if (!strcmp(cmd, "mp_popup")) {
        if (!jnum(line, "reason", &v) || !jnum(line, "add", &x)) return merr("need reason, add");
        mp_popup_pause(S, (int)v, x != 0); return mok(0);
    }
    if (!strcmp(cmd, "mp_claim") || !strcmp(cmd, "mp_release")) {
        if (!jstr(line, "guid", gs, sizeof gs) || !guid_parse(gs, &g)) return merr("need guid");
        return mok(cmd[3] == 'c' ? mp_claim(S, (const uint8_t *)&g) : mp_release(S, (const uint8_t *)&g));
    }
    if (!strcmp(cmd, "mp_resync")) return mok(dsnet_request_resync(mp_client(S)));
    if (!strcmp(cmd, "mp_cut")) { dsnet_test_cut(mp_client(S)); return mok(0); }   /* test: our own link drops (no BYE) */
    if (!strcmp(cmd, "mp_colors")) {                      /* test: palette index + colour per slot (owner 2026-10-14) */
        extern const char *ui_player_color(int player);
        Buf b = {0}; bput(&b, "{\"ok\":true,\"me\":%d,\"slots\":[", dsnet_player_id(mp_client(S)));
        for (int i = 0; i < 8; i++) bput(&b, "%s{\"slot\":%d,\"index\":%d,\"color\":\"%s\"}", i ? "," : "", i, dsnet_player_color(mp_client(S), i), ui_player_color(i));
        bput(&b, "]}"); return b.p;
    }
    if (!strcmp(cmd, "mp_import_owners")) {               /* test, host: dsnet_import_owners from a hex blob */
        static char hx[8192]; if (!jstr(line, "hex", hx, sizeof hx)) return merr("need hex");
        size_t n = strlen(hx) / 2; uint8_t *bb = malloc(n ? n : 1);
        for (size_t i = 0; i < n; i++) { unsigned v = 0; sscanf(hx + 2 * i, "%2x", &v); bb[i] = (uint8_t)v; }
        int rc = dsnet_import_owners(mp_client(S), bb, n); free(bb); return mok(rc);
    }
    if (!strcmp(cmd, "mp_quit")) {                        /* test: the stock quit paths */
        char m[16] = "title"; jstr(line, "mode", m, sizeof m);
        if (!strcmp(m, "app")) { F(VA_APP_QUIT, void (*)(void *))(NULL); return mok(0); }   /* through the Application.Quit hook */
        if (!strcmp(m, "stock")) return mok(stock_quit_title());   /* the system menu's confirmed Quit to title */
        quit_to_title(); return mok(0);                   /* QuitToTitleSceneRequested event */
    }
    if (!strcmp(cmd, "mp_test_race")) { jstr(line, "mode", test_race, sizeof test_race); return mok(0); }
    if (!strcmp(cmd, "mp_owner")) {                       /* test: owner of a unit (slot, -1 free, -2 RESERVED) */
        if (!jstr(line, "guid", gs, sizeof gs) || !guid_parse(gs, &g)) return merr("need guid");
        uint8_t u[16]; char nm[32] = ""; int o = dsnet_owner_info(mp_client(S), (const uint8_t *)&g, u, nm);
        Buf b = {0}; bput(&b, "{\"ok\":true,\"owner\":%d,\"name\":", o); bstr(&b, nm); bput(&b, "}"); return b.p;
    }
    if (!strcmp(cmd, "mp_save")) {                        /* test: a normal host save of the world (owners go with it) */
        char nm[128] = "mp_owner_test"; jstr(line, "name", nm, sizeof nm);
        return mok(rig_save_campaign(nm) ? 0 : -1);
    }
    if (!strcmp(cmd, "mp_left")) {
        int ids[8]; char nm[8][32]; int n = mp_game_left_players(ids, nm, 8);
        Buf b = {0}; bput(&b, "{\"ok\":true,\"waiting\":%d,\"players\":[", mp_game_left_waiting());
        for (int i = 0; i < n; i++) { bput(&b, "%s{\"id\":%d,\"name\":", i ? "," : "", ids[i]); bstr(&b, nm[i]); bput(&b, "}"); }
        bput(&b, "]}"); return b.p;
    }
    if (!strcmp(cmd, "mp_left_choice")) { if (!jnum(line, "keep", &v)) return merr("need keep 0|1"); mp_game_left_choice(v != 0); return mok(0); }
    return merr("unknown mp cmd");
}
