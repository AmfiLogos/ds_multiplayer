/* Host-side sequencer (rwmt Common/MultiplayerServer.cs + CommandHandler.cs).
 * Runs on its own thread. Stamps commands with its timer, logs and broadcasts them in order,
 * sends time control at net_ms, holds/slows the timer for peers that fall behind. */
#include "dsnet_internal.h"
#include "../ds_i18n.h"
#include <arpa/inet.h>
#include <fcntl.h>
#include <fenv.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

#define MAX_CONNS 64
enum { ST_NEW = 0, ST_PLAYING, ST_LOADING, ST_CATCHUP, ST_DESYNCED };

typedef struct sconn {
    dsnet_link link;
    int local, id, status, is_host, closing, busy, resync, ping_ms;
    int desync_seen;     /* its P_DESYNC came before this resync (a real desync); FE start / PvP snapshot reloads: 0 */
    int spectator;                                  /* watches: outside the sim, never holds the timer, commands dropped */
    int patch_wanted, patching, auto_paused;
    double mark_t[DSNET_MARK_SPAM_N]; int mark_i;   /* times of this sender's last ping adds (spam limit) */   /* lan_v10 partial resync: asked / in the issued PATCH_POINT; desync pause sent */
    double last_rx, born;                          /* born: accepted at (HELLO deadline) */
    uint8_t uid[16];
    int ticks_behind; uint32_t behind_at;
    float frame_ms;
    char name[32];
    int rule; char modset[65], mods[200];         /* from the HELLO (proto 2); mods = "id@version, ..." for the words */
    char lines[DSNET_MODLINES_MAX];               /* the launcher's modset_lines, '\n'-joined */
    char opt[DSNET_MODOPT_MAX];                   /* lines of mods it runs but does not count now (custom difficulty), HELLO tail */
    int opt_used;                                 /* it joined with some of them counted (modset_refused) */
    uint8_t caps;                                 /* CAP_* from the HELLO's end (0 = older guest) */
    char release[16];                             /* loader release after the name's NUL ("" = older peer) */
    uint32_t peer_ip; uint16_t peer_port;         /* TCP peer (host order; 0 = local socket pair or unknown): dsnet_server_peer */
    dsnet_blob_rx rx;
} sconn;

struct dsnet_server {
    dsnet_cfg cfg;
    int listen_fd, wake[2];
    uint16_t port;
    pthread_t th;
    _Atomic int running;
    pthread_mutex_t mu;                      /* guards pending locals and stats */
    int pending_local[8], npending;
    dsnet_server_stats stats;

    sconn *conn[MAX_CONNS];
    struct { uint8_t via; uint32_t ip; uint16_t port; } peer[DSNET_MAX_PLAYERS];   /* by player id, under mu (dsnet_server_peer) */
    uint32_t timer, sent_snapshot, held;
    int started, jp_pending, max_behind_seen, patch_pending;
    uint32_t held_last[2]; int held_n;          /* last P_HELD masks sent to loading players, frames since */
    int has_world; uint8_t world[48];          /* host's world: id[16] + name[32] (P_WORLD), in every WELCOME */
    float tpt;
    double last_list, last_ping;
    char build_id[32];
    int round_mode;
    /* command log: serialized P_SCMD frames; log_off[seq - log_base]. log_n = next seq (absolute). Entries before
       log_base were dropped (log_trim): once started, a joiner only ever needs the log after the newest join-point save */
    uint8_t *log; size_t log_bytes, log_cap;
    size_t *log_off; uint32_t log_n, log_cap_n, log_base, jp_seq;
    /* latest join-point save */
    uint8_t *save; uint32_t save_len, save_tick, save_seq_after, blob_id;
    uint8_t *save_z; uint32_t save_z_len; int save_z_tried;   /* the same save packed, made for the first guest that reads it */
    uint32_t spect_saves, spect_jps;           /* spectator joins served from the cached save / that needed a join point */
};

static int ext_behind(dsnet_server *s, sconn *c) { return c->ticks_behind + (int)(s->timer - c->behind_at); }
static int live(sconn *c) { return c && c->id >= 0 && c->status != ST_LOADING && c->status != ST_NEW; }

/* clock ms, wrapping at 2^32 (a double past UINT32_MAX cast straight to uint32_t is undefined: uptime > 49.7 days) */
static uint32_t ms32(void) { return (uint32_t)(uint64_t)dsnet_now_ms(); }

static void send_all_live(dsnet_server *s, const uint8_t *b, uint32_t n, int except_id) {
    for (int i = 0; i < MAX_CONNS; i++)
        if (live(s->conn[i]) && s->conn[i]->id != except_id) dsnet_link_send(&s->conn[i]->link, b, n);
}

/* Drop the entries nobody can need again (review 2026-10-14: the log grew without limit). Before the start a joiner
   replays the whole log, so nothing goes. After it, every late joiner / resync gets a NEW join-point save and the log
   after its seq_after (send_save_to runs only when a save arrives): keep from the pending join point, else from the
   newest save's seq_after, else nothing. Compacts in chunks of >= dsnet_log_trim_min entries. */
uint32_t dsnet_log_trim_min = 4096;
static void log_trim(dsnet_server *s) {
    if (!s->started) return;
    uint32_t floor = s->jp_pending ? s->jp_seq : s->save ? s->save_seq_after : s->log_n;
    if (floor > s->log_n) floor = s->log_n;
    if (floor < s->log_base + dsnet_log_trim_min) return;
    uint32_t drop = floor - s->log_base, keep = s->log_n - floor;
    size_t cut = keep ? s->log_off[drop] : s->log_bytes;
    memmove(s->log, s->log + cut, s->log_bytes - cut);
    s->log_bytes -= cut;
    for (uint32_t i = 0; i < keep; i++) s->log_off[i] = s->log_off[drop + i] - cut;
    s->log_base = floor;
    dsnet_logf("server: command log: %u old entries dropped, %u kept (%zu bytes)", drop, keep, s->log_bytes);
}
static int log_append(dsnet_server *s, const uint8_t *b, uint32_t n) {
    log_trim(s);
    if (s->log_n - s->log_base == s->log_cap_n) {
        uint32_t nc = s->log_cap_n ? s->log_cap_n * 2 : 1024;
        size_t *no = realloc(s->log_off, nc * sizeof *s->log_off);
        if (!no) { dsnet_logf("server: out of memory growing command log index"); return -1; }
        s->log_off = no; s->log_cap_n = nc;
    }
    if (s->log_bytes + n + 4 > s->log_cap) {
        size_t nc = s->log_cap ? s->log_cap : 65536;
        while (s->log_bytes + n + 4 > nc) nc *= 2;
        uint8_t *nl = realloc(s->log, nc);
        if (!nl) { dsnet_logf("server: out of memory growing command log"); return -1; }
        s->log = nl; s->log_cap = nc;
    }
    s->log_off[s->log_n++ - s->log_base] = s->log_bytes;
    put32(s->log + s->log_bytes, n);
    memcpy(s->log + s->log_bytes + 4, b, n);
    s->log_bytes += n + 4;
    return 0;
}
static void send_log_from(dsnet_server *s, sconn *c, uint32_t seq) {
    if (seq < s->log_base) { dsnet_logf("server: BUG: log wanted from seq %u, dropped before %u", seq, s->log_base); seq = s->log_base; }
    for (uint32_t i = seq; i < s->log_n; i++) {
        const uint8_t *e = s->log + s->log_off[i - s->log_base];
        dsnet_link_send(&c->link, e + 4, get32(e));
    }
}

/* CommandHandler.Send: stamp tick + player, log, broadcast to everyone in game. */
static void issue(dsnet_server *s, uint8_t type, uint8_t player, uint8_t scope, const uint8_t *pl, uint16_t len) {
    uint8_t b[16 + DSNET_MAX_PAYLOAD], *p = b;
    if (len > DSNET_MAX_PAYLOAD) { dsnet_logf("server: BUG: command type %u with %u bytes refused (max %u)", type, len, DSNET_MAX_PAYLOAD); return; }
    p = put8(p, P_SCMD); p = put32(p, s->log_n); p = put8(p, type); p = put32(p, s->timer);
    p = put8(p, player); p = put8(p, scope); p = put16(p, len);
    if (len) memcpy(p, pl, len);
    p += len;
    if (log_append(s, b, p - b)) return;
    send_all_live(s, b, p - b, -1);
}

static sconn *host_conn(dsnet_server *s) {
    for (int i = 0; i < MAX_CONNS; i++) if (s->conn[i] && s->conn[i]->is_host) return s->conn[i];
    return NULL;
}

static void request_join_point(dsnet_server *s) {
    if (s->jp_pending) return;
    if (!host_conn(s)) { dsnet_logf("server: join point wanted but no host"); return; }
    s->jp_pending = 1; s->jp_seq = s->log_n;
    issue(s, DSNET_JOIN_POINT, DSNET_NO_PLAYER, 0, NULL, 0);
    dsnet_logf("server: join point at timer %u", s->timer);
}

/* Partial resync (lan_v10): one PATCH_POINT for every player that asked since the last one; the payload names them.
   The host uploads its state from inside that command; the server passes the patch to those players only. */
static void maybe_issue_patch(dsnet_server *s) {
    if (s->patch_pending) return;
    if (!host_conn(s)) return;
    uint32_t mask = 0;
    for (int i = 0; i < MAX_CONNS; i++) {
        sconn *c = s->conn[i];
        if (c && c->id >= 0 && c->id < 32 && c->patch_wanted) { mask |= 1u << c->id; c->patch_wanted = 0; c->patching = 1; }
    }
    if (!mask) return;
    uint8_t pl[4]; put32(pl, mask);
    s->patch_pending = 1;
    issue(s, DSNET_PATCH_POINT, DSNET_NO_PLAYER, 0, pl, 4);
    dsnet_logf("server: patch point at timer %u for players %08x", s->timer, mask);
}

/* nobody waits for the pending patch any more (failed / gave up / left): a later request gets a new PATCH_POINT */
static void patch_settle(dsnet_server *s) {
    for (int i = 0; i < MAX_CONNS; i++) if (s->conn[i] && s->conn[i]->patching) return;
    s->patch_pending = 0;
}

static void save_drop(dsnet_server *s) {
    free(s->save); s->save = NULL; s->save_len = 0;
    free(s->save_z); s->save_z = NULL; s->save_z_len = 0; s->save_z_tried = 0;
}

static void send_save_to(dsnet_server *s, sconn *c) {
    if ((c->caps & CAP_SAVE_Z) && !s->save_z_tried) {
        double t0 = dsnet_now_ms();
        s->save_z_tried = 1; s->save_z = dsnet_save_pack(s->save, s->save_len, &s->save_z_len);
        dsnet_logf("server: save %s (%u -> %u bytes, %.1f ms)", s->save_z ? "packed" : "not packed, it would not get smaller",
                   s->save_len, s->save_z ? s->save_z_len : s->save_len, dsnet_now_ms() - t0);
    }
    int z = (c->caps & CAP_SAVE_Z) && s->save_z;
    dsnet_link_send_blob(&c->link, ++s->blob_id, z ? BLOB_SAVE_Z : BLOB_SAVE, s->save_tick, s->save_seq_after,
                         z ? s->save_z : s->save, z ? s->save_z_len : s->save_len);
    send_log_from(s, c, s->save_seq_after);
    c->status = ST_CATCHUP;
    c->ticks_behind = 0; c->behind_at = s->timer;
    dsnet_logf("server: sent save (%u bytes, %u on the wire, tick %u) + %u cmds to player %d",
               s->save_len, z ? s->save_z_len : s->save_len, s->save_tick, s->log_n - s->save_seq_after, c->id);
}

/* Foreign Expedition mail (guest or host): stamp the sender, send to the addressee (to_uid, zero = the host) */
static void relay_mail(dsnet_server *s, sconn *c) {
    uint8_t *m = c->rx.buf; uint32_t ml = c->rx.total; c->rx.buf = NULL;
    if (ml >= 33 && ml <= DSNET_MAIL_MAX) {
        static const uint8_t zero[16];
        memcpy(m + 16, c->uid, 16);
        sconn *to = NULL;
        for (int i = 0; i < MAX_CONNS && !to; i++) {
            sconn *o = s->conn[i];
            if (!o || o->id < 0 || o->closing) continue;
            if (memcmp(m, zero, 16) ? !memcmp(o->uid, m, 16) : o->is_host) to = o;
        }
        if (to) dsnet_link_send_blob(&to->link, ++s->blob_id, BLOB_MAIL, 0, 0, m, ml);
        dsnet_logf("server: mail kind %u (%u bytes) from player %d -> %s", m[32], ml, c->id, to ? to->name : "nobody connected (dropped)");
    }
    free(m);
}

static void drop_conn(dsnet_server *s, int i) {
    sconn *c = s->conn[i];
    int id = c->id, spect = c->spectator;
    dsnet_logf("server: %s %d (%s) left", spect ? "spectator" : "player", id, c->name);
    free(c->rx.buf);
    dsnet_link_free(&c->link);
    free(c);
    s->conn[i] = NULL;
    if (id >= 0 && !spect) issue(s, DSNET_PLAYER_LEAVE, id, 0, NULL, 0);   /* spectators were never in the sim */
    patch_settle(s);
}

static int auto_pause(dsnet_server *s) { return s->cfg.pause_mode != DSNET_PAUSE_NONE && !s->cfg.no_auto_pause; }

static int spectator_count(dsnet_server *s) {
    int n = 0;
    for (int i = 0; i < MAX_CONNS; i++) if (s->conn[i] && s->conn[i]->id >= 0 && s->conn[i]->spectator && !s->conn[i]->closing) n++;
    return n;
}
/* A spectator needs the world (join, resync). The latest join-point save + the log after it: the host reloaded that save
   at its join point and every peer ran the same commands since, so the replay ends in the host's state. No new join
   point, no pause, no reload for the players. Without a save (none yet, the host changed world) or when it is older than
   spectator_replay_max steps: a join point WITHOUT pause (the players reload once). */
static void spectator_send_state(dsnet_server *s, sconn *c) {
    if (s->jp_pending) return;                 /* the coming save goes to every guest, this one too */
    if (s->save && s->timer - s->save_tick <= s->cfg.spectator_replay_max) {
        send_save_to(s, c);
        s->spect_saves++;
        return;
    }
    dsnet_logf("server: spectator %d needs a join point (%s)", c->id, s->save ? "the last save is too old" : "no save yet");
    s->spect_jps++;
    request_join_point(s);
}

/* HELLO mod fields after the build id: u8 rule, u8 len, modset, u16 len, lines. Returns the name's offset, 0 = malformed.
   c->mods gets "id@version, ..." (each line up to its first ':') for the refusal words; mod setting lines
   ("<mod>/<setting>@<value>", loader API 5) are left out of it (settings_diff names them). */
static uint32_t hello_mods(sconn *c, const uint8_t *p, uint32_t n, uint32_t o) {
    if (o + 2 > n) return 0;
    c->rule = p[o] == DSNET_MATCH_VANILLA; uint32_t ml = p[o + 1]; o += 2;
    if (ml > 64 || o + ml + 2 > n) return 0;
    snprintf(c->modset, sizeof c->modset, "%.*s", (int)ml, (const char *)p + o); o += ml;
    uint32_t dl = get16(p + o); o += 2;
    if (o + dl > n || dl >= DSNET_MODLINES_MAX) return 0;
    snprintf(c->lines, sizeof c->lines, "%.*s", (int)dl, (const char *)p + o);
    size_t k = 0; c->mods[0] = 0;
    for (const char *l = c->lines; *l; ) {
        const char *e = l; while (*e && *e != '\n' && *e != ':') e++;
        const char *sl = memchr(l, '/', (size_t)(e - l));
        if (!sl && k + (size_t)(e - l) + 3 < sizeof c->mods) k += (size_t)snprintf(c->mods + k, sizeof c->mods - k, "%s%.*s", k ? ", " : "", (int)(e - l), l);
        while (*e && *e != '\n') e++;
        l = *e ? e + 1 : e;
    }
    return o + dl;
}
/* "zetu/gold_mult: host 2, you 3, ..." for the host's setting lines whose value differs on the guest (no such line on
   the guest: "you -"). Returns how many. */
static int settings_diff(const char *hl, const char *gl, char *out, size_t n) {
    int c = 0; size_t o = 0; if (n) out[0] = 0;
    for (const char *l = hl; *l; ) {
        size_t len = strcspn(l, "\n");
        const char *at = memchr(l, '@', len), *sl = memchr(l, '/', len);
        if (sl && at && sl < at) {
            size_t kl = (size_t)(at - l) + 1;                                   /* "<mod>/<setting>@" */
            const char *gv = NULL; size_t gn = 0;
            for (const char *q = gl; *q; ) {
                size_t ql = strcspn(q, "\n");
                if (ql >= kl && !memcmp(q, l, kl)) { gv = q + kl; gn = ql - kl; break; }
                q += ql; if (*q) q++;
            }
            if (!gv || gn != len - kl || memcmp(gv, at + 1, gn)) {
                int w = snprintf(out + o, o < n ? n - o : 0, "%s%.*s: host %.*s, you %.*s", c ? ", " : "", (int)(at - l), l,
                                 (int)(len - kl), at + 1, gv ? (int)gn : 1, gv ? gv : "-");
                if (w > 0) o += (size_t)w;
                c++;
            }
        }
        l += len; if (*l) l++;
    }
    return c;
}
/* the line l (len bytes) is one of the '\n'-joined lines of set */
static int line_in(const char *set, const char *l, size_t len) {
    for (const char *q = set; *q; ) {
        size_t ql = strcspn(q, "\n");
        if (ql == len && !memcmp(q, l, len)) return 1;
        q += ql; if (*q) q++;
    }
    return 0;
}
/* A joiner whose set differs from the host's joins when its own lines plus some of its "run but not counted" lines (HELLO
   tail: custom difficulty mods, Hell at the title) are exactly the host's lines: the host's world is on that difficulty
   (the host's loader counts it only then) and the joiner runs the same files (the lines carry version + sha256s), so the
   simulation is the same (owner 2026-10-25: no refusal, no restart). Both sets are compared line by line (the HELLO hash
   is of the same sorted lines); a set that may be cut (full buffer) never matches. 1 = may join (used = the lines taken). */
static int opt_covers(const char *hl, const char *gl, const char *ol, char *used, size_t un) {
    size_t k = 0; int n = 0; if (un) used[0] = 0;
    if (!ol[0] || strlen(hl) >= DSNET_MODLINES_MAX - 1 || strlen(gl) >= DSNET_MODLINES_MAX - 1) return 0;
    for (const char *q = gl; *q; ) {                      /* nothing the host does not run */
        size_t ql = strcspn(q, "\n");
        if (ql && !line_in(hl, q, ql)) return 0;
        q += ql; if (*q) q++;
    }
    for (const char *q = hl; *q; ) {                      /* every host line: the joiner counts it or runs it */
        size_t ql = strcspn(q, "\n");
        if (ql && !line_in(gl, q, ql)) {
            if (!line_in(ol, q, ql)) return 0;
            const char *c = memchr(q, ':', ql); size_t idl = c ? (size_t)(c - q) : ql;      /* "id@version" for the log */
            int w = snprintf(used + k, k < un ? un - k : 0, "%s%.*s", n ? ", " : "", (int)idl, q); if (w > 0) k += (size_t)w;
            n++;
        }
        q += ql; if (*q) q++;
    }
    return n > 0;
}
static const char *eff_modset(const sconn *c) { return c->modset[0] ? c->modset : DSNET_MODSET_NONE; }
static const char *mods_or_none(const sconn *c) { return strcmp(eff_modset(c), DSNET_MODSET_NONE) ? (c->mods[0] ? c->mods : "unnamed mods") : "none"; }
/* The host's HELLO is the reference (launcher rule, PLAN.md 2026-10-14 ~20:00: Vanilla check / Allow mods).
   0 = may join, else the refusal words (in why). The host itself is never refused. */
static int modset_refused(dsnet_server *s, const sconn *c, char *why, size_t n) {
    const sconn *h = host_conn(s);
    if (!h) return 0;
    int vanilla_c = !strcmp(eff_modset(c), DSNET_MODSET_NONE), vanilla_h = !strcmp(eff_modset(h), DSNET_MODSET_NONE);
    if (h->rule == DSNET_MATCH_VANILLA) {
        if (!vanilla_h) { snprintf(why, n, "the host allows no gameplay mods but has some on (%s)", mods_or_none(h)); return 1; }
        if (!vanilla_c) { snprintf(why, n, "this game allows no gameplay mods: turn off %s in the Mods window", mods_or_none(c)); return 1; }
        return 0;
    }
    if (strcmp(eff_modset(c), eff_modset(h))) {
        char used[200];
        if (opt_covers(h->lines, c->lines, c->opt, used, sizeof used)) {
            ((sconn *)c)->opt_used = 1;
            dsnet_logf("server: a joiner's set counts its loaded custom difficulty mods for the host's world: %s", used);
            return 0;
        }
        char rel[96]; size_t k = 0;
        if (dsnet_release_text_en(h->release, c->release, rel, sizeof rel)) k = (size_t)snprintf(why, n, "%s ", rel);   /* wire words: English */
        if (k >= n) return 1;
        why += k; n -= k;
        char sd[200];                                  /* same mods, other setting values: name the settings */
        if (!strcmp(mods_or_none(h), mods_or_none(c)) && settings_diff(h->lines, c->lines, sd, sizeof sd))
            snprintf(why, n, "your mod settings are different from the host's (%s). Set the same values in the Mods window", sd);
        else snprintf(why, n, "your gameplay mods are different from the host's (host: %s; you: %s). Join from the launcher to get the host's mods",
                      mods_or_none(h), mods_or_none(c));
        return 1;
    }
    return 0;
}
static void on_hello(dsnet_server *s, sconn *c, const uint8_t *p, uint32_t n) {
    if (c->id >= 0) return;
    if (n < 29) {                                  /* shorter than the fixed part: nothing below may read it */
        uint8_t r[4] = { P_REJECT, DSNET_REJ_PROTO, 0, 0 };
        dsnet_link_send(&c->link, r, 4); c->closing = 1;
        dsnet_logf("server: rejected a client, reason %d: %u-byte HELLO", DSNET_REJ_PROTO, n);
        return;
    }
    /* join checks (rwmt ServerJoiningState): protocol, game build, mod version, float rounding mode, gameplay mods */
    int rej = 0, bl = n >= 29 ? p[28] : 0;
    uint32_t name_at = n >= 29 + (uint32_t)bl ? hello_mods(c, p, n, 29 + bl) : 0;
    char mwhy[400] = "";
    if (n < 29 + (uint32_t)bl || get16(p + 1) != DSNET_PROTO || !name_at || name_at >= n) rej = DSNET_REJ_PROTO;
    else if (bl != (int)strlen(s->build_id) || memcmp(p + 29, s->build_id, bl)) rej = DSNET_REJ_BUILD;
    else if (get32(p + 4) != s->cfg.mod_version) rej = DSNET_REJ_MOD;
    else if ((int)get32(p + 8) != s->round_mode) rej = DSNET_REJ_ROUNDING;
    else for (int i = 0; i < MAX_CONNS; i++)
        if (s->conn[i] && s->conn[i]->id >= 0 && !memcmp(s->conn[i]->uid, p + 12, 16)) rej = DSNET_REJ_DUP_ID;
    c->release[0] = 0; c->opt[0] = 0; c->opt_used = 0; c->caps = 0;
    if (!rej) {                                    /* name[] [NUL release [NUL optional lines [NUL caps]]] */
        const uint8_t *z = memchr(p + name_at + 1, 0, n - name_at - 1);
        if (z) {
            uint32_t ro = (uint32_t)(z - p) + 1, rl = n - ro; if (rl > DSNET_RELEASE_MAX) rl = DSNET_RELEASE_MAX;
            snprintf(c->release, sizeof c->release, "%.*s", (int)rl, (const char *)p + ro);
            const uint8_t *z2 = ro < n ? memchr(p + ro, 0, n - ro) : NULL;
            uint32_t oo = z2 ? (uint32_t)(z2 - p) + 1 : n, ol = n - oo;
            const uint8_t *z3 = ol ? memchr(p + oo, 0, ol) : NULL;
            if (z3) { if (z3 + 1 < p + n) c->caps = z3[1]; ol = (uint32_t)(z3 - p) - oo; }
            if (z2 && ol < sizeof c->opt) { memcpy(c->opt, p + oo, ol); c->opt[ol] = 0; }   /* too long (cut): none */
        }
    }
    int want_host = c->local && p[3] && !host_conn(s);
    if (!rej && !want_host && modset_refused(s, c, mwhy, sizeof mwhy)) rej = DSNET_REJ_MODSET;
    int spect = !rej && p[name_at] == DSNET_ROLE_SPECTATOR && !c->local;   /* the host's own client is always a player */
    if (spect && !s->cfg.allow_spectators) rej = DSNET_REJ_NO_SPECTATORS;
    else if (spect && spectator_count(s) >= s->cfg.max_spectators) rej = DSNET_REJ_SPECTATORS_FULL;
    if (rej) {                                     /* u8 reason, u16 words, words, [MODSET: u8 host rule, u16 len, host lines] */
        uint8_t r[32 + sizeof mwhy + DSNET_MODLINES_MAX]; size_t wl = strlen(mwhy), k = 0;
        r[k++] = P_REJECT; r[k++] = (uint8_t)rej; put16(r + k, (uint16_t)wl); k += 2; memcpy(r + k, mwhy, wl); k += wl;
        const sconn *h = host_conn(s);
        if (rej == DSNET_REJ_MODSET && h) { size_t hl = strlen(h->lines); r[k++] = (uint8_t)h->rule; put16(r + k, (uint16_t)hl); k += 2; memcpy(r + k, h->lines, hl); k += hl;
            size_t rl = strlen(h->release); r[k++] = (uint8_t)rl; memcpy(r + k, h->release, rl); k += rl; }
        dsnet_link_send(&c->link, r, (uint32_t)k);
        c->closing = 1;
        dsnet_logf("server: rejected a client, reason %d%s%s", rej, wl ? ": " : "", mwhy);
        return;
    }
    int used[DSNET_MAX_PLAYERS] = { 0 };
    for (int i = 0; i < MAX_CONNS; i++) if (s->conn[i] && s->conn[i]->id >= 0) used[s->conn[i]->id] = 1;
    int id = -1;
    for (int i = want_host ? 0 : 1; i < DSNET_MAX_PLAYERS; i++) if (!used[i]) { id = i; break; }
    if (id < 0) { uint8_t r[2] = { P_REJECT, DSNET_REJ_FULL }; dsnet_link_send(&c->link, r, 2); c->closing = 1; return; }
    c->id = id; c->is_host = want_host; c->spectator = spect;
    snprintf(c->name, sizeof c->name, "%.*s", (int)(n - name_at - 1), (const char *)p + name_at + 1);
    dsi_utf8_fix_end(c->name);                     /* a name cut inside a character would show blank (il2cpp_string_new) */
    memcpy(c->uid, p + 12, 16);
    int late = s->started;
    uint8_t b[96], *q = b;
    q = put8(q, P_WELCOME); q = put8(q, id); q = put8(q, c->is_host); q = put8(q, late);
    q = put32(q, s->timer); q = put32(q, 0); q = put32(q, s->cfg.fp_interval);
    q = put8(q, s->cfg.allow_speedup != 0); q = put8(q, s->cfg.pause_mode); q = put8(q, s->cfg.gear_mode); q = put8(q, s->cfg.units_per_player); q = put8(q, s->cfg.event_choice); q = put8(q, s->cfg.population);
    q = put8(q, (uint8_t)s->has_world); memcpy(q, s->world, 48); q += 48;
    q = put8(q, s->cfg.shared_fog != 0);
    q = put8(q, (uint8_t)spect); q = put8(q, s->cfg.allow_spectators != 0); q = put8(q, (uint8_t)s->cfg.max_spectators);
    dsnet_link_send(&c->link, b, q - b);
    c->ticks_behind = 0; c->behind_at = s->timer;
    if (!late) {                       /* before the start: replay the whole log (all at timer 0) */
        send_log_from(s, c, 0);
        c->status = ST_PLAYING;
    } else c->status = ST_LOADING;
    if (spect) {                       /* no PLAYER_JOIN, no auto pause: the players' sim never sees a spectator */
        dsnet_logf("server: spectator %d (%s) joined%s", id, c->name, late ? " late" : "");
        if (late) spectator_send_state(s, c);
        return;
    }
    dsnet_logf("server: player %d (%s) joined%s%s%s", id, c->name, c->is_host ? " as host" : "", late ? " late" : "",
               c->opt_used ? " (its loaded custom difficulty mods count for this world)" : "");
    uint8_t jp[16 + 32]; size_t nl = strlen(c->name);
    memcpy(jp, c->uid, 16); memcpy(jp + 16, c->name, nl);
    issue(s, DSNET_PLAYER_JOIN, id, 0, jp, 16 + nl);
    if (late) {
        uint8_t cause = id;
        if (auto_pause(s)) issue(s, DSNET_PAUSE_ALL, DSNET_NO_PLAYER, 0, &cause, 1);
        request_join_point(s);
    }
}

static void on_frame(dsnet_server *s, sconn *c, const uint8_t *p, uint32_t n) {
    if ((p[0] != P_HELLO && c->id < 0) || c->closing) return;
    switch (p[0]) {
    case P_HELLO: on_hello(s, c, p, n); break;
    case P_CMD: {
        if (n < 5 || 5 + (uint32_t)get16(p + 3) > n || c->spectator) return;   /* spectators change nothing */
        if (get16(p + 3) > DSNET_MAX_PAYLOAD) {    /* a frame may be 64 bytes longer than a command: never past issue()'s buffer */
            dsnet_logf("server: player %d sent a %u-byte command (max %u), dropped", c->id, get16(p + 3), DSNET_MAX_PAYLOAD);
            return;
        }
        uint8_t type = p[1];
        if (type != DSNET_GAME_ORDER && type != DSNET_SPEED_VOTE && type != DSNET_PAUSE_VOTE && type != DSNET_OWNERSHIP &&
            type != DSNET_STORY_PAUSE && type != DSNET_EXPEDITION_READY && type != DSNET_ITEM_OWNER &&
            type != DSNET_ADMIN_MODE && type != DSNET_OWNERS_LOAD && type != DSNET_HOLD && type != DSNET_TEMP_CONTROL && type != DSNET_RULES && type != DSNET_LEND &&
            type != DSNET_FE_START) return;
        if ((type == DSNET_ADMIN_MODE || type == DSNET_OWNERS_LOAD || type == DSNET_HOLD || type == DSNET_TEMP_CONTROL || type == DSNET_RULES ||
             type == DSNET_FE_START) && !c->is_host) return;
        if (type == DSNET_FE_START) {              /* the world becomes the hub: everyone else reloads from the next join point */
            issue(s, type, c->id, p[2], p + 5, get16(p + 3));
            for (int i = 0; i < MAX_CONNS; i++) {
                sconn *o = s->conn[i];
                if (o && o != c && o->id >= 0 && o->status != ST_NEW) { o->status = ST_LOADING; o->resync = 1; }
            }
            dsnet_logf("server: Foreign Expedition start: everyone reloads from the next join point");
            s->jp_pending = 0;                     /* a join point issued before FE_START would carry the old world */
            request_join_point(s);
            break;
        }
        if (c->status == ST_LOADING) return;      /* dropped: nothing of it may count (rules too, review #9) */
        if (type == DSNET_RULES) {                 /* host rules: checked, the server's own part applied now, then stamped */
            dsnet_rules r = { 0 };
            if (get16(p + 3) < 4) return;
            r.pause_mode = p[5]; r.allow_speedup = p[6]; r.gear_mode = p[7]; r.units_per_player = p[8];
            r.event_choice = get16(p + 3) >= 5 ? p[9] : s->cfg.event_choice;
            r.population = get16(p + 3) >= 6 ? p[10] : s->cfg.population;
            r.shared_fog = get16(p + 3) >= 7 ? p[11] : s->cfg.shared_fog;
            if (!dsnet_rules_valid(&r)) return;
            s->cfg.pause_mode = r.pause_mode; s->cfg.allow_pause = r.pause_mode != DSNET_PAUSE_NONE; s->cfg.allow_speedup = r.allow_speedup;
            s->cfg.gear_mode = r.gear_mode; s->cfg.units_per_player = r.units_per_player; s->cfg.event_choice = r.event_choice; s->cfg.population = r.population;
            s->cfg.shared_fog = r.shared_fog;
            dsnet_logf("server: rules pause %d speed-up %d gear %d units %d", r.pause_mode, r.allow_speedup, r.gear_mode, r.units_per_player);
            issue(s, type, c->id, p[2], p + 5, get16(p + 3));   /* applied and issued together (votes below do not apply) */
            break;
        }
        /* no votes until back in sync, so an auto pause holds until then */
        if (c->status == ST_DESYNCED && (type == DSNET_PAUSE_VOTE || type == DSNET_SPEED_VOTE)) return;
        /* lobby settings */
        if (type == DSNET_PAUSE_VOTE && s->cfg.pause_mode == DSNET_PAUSE_NONE) return;
        if (type == DSNET_SPEED_VOTE && !s->cfg.allow_speedup && (get16(p + 3) < 1 || p[5] > 1)) return;
        issue(s, type, c->id, p[2], p + 5, get16(p + 3));
        break;
    }
    case P_KEEPALIVE:
        if (n < 9) return;
        c->ticks_behind = (int)(get32(p + 5) - get32(p + 1));
        if (c->ticks_behind < 0) c->ticks_behind = 0;
        c->behind_at = s->timer;
        break;
    case P_FRAMETIME: if (n >= 5 && !c->spectator) c->frame_ms = get32(p + 1) / 1000.0f; break;
    case P_SPECT_RULE:                         /* host: spectators on / off; off drops every spectator now */
        if (!c->is_host || n < 2) return;
        s->cfg.allow_spectators = p[1] != 0;
        dsnet_logf("server: spectators %s", p[1] ? "allowed" : "not allowed");
        if (!p[1]) for (int i = 0; i < MAX_CONNS; i++) {
            sconn *o = s->conn[i];
            if (!o || o->id < 0 || !o->spectator || o->closing) continue;
            uint8_t bye[2] = { P_BYE, DSNET_BYE_SPECTATORS_OFF };
            dsnet_link_send(&o->link, bye, 2);
            o->closing = 1;
        }
        break;
    case P_FULL:      /* host's full-state list -> everyone else (outside the sim) */
        if (c->is_host && n >= 5) send_all_live(s, p, n, c->id);
        break;
    case P_FP:        /* host's opinion -> everyone else (ServerPlayingState.HandleSyncInfo) */
        if (c->is_host && n >= 21) send_all_live(s, p, n, c->id);
        break;
    case P_DESYNC: {
        if (n < 5) return;
        int partial = n >= 6 && p[5];             /* a partial resync comes first: no pause for it (~1 s, no reload) */
        if (c->status == ST_PLAYING || c->status == ST_CATCHUP) {
            c->status = ST_DESYNCED; c->desync_seen = 1;
            uint8_t cause = c->id;
            if (auto_pause(s) && !partial && !c->spectator) { issue(s, DSNET_PAUSE_ALL, DSNET_NO_PLAYER, 0, &cause, 1); c->auto_paused = 1; }
        }
        dsnet_logf("server: player %d desynced at tick %u%s", c->id, get32(p + 1), partial ? " (partial resync first)" : "");
        break;
    }
    case P_PATCH_REQ:                          /* spectators: never (no host work for them), the cached save instead */
        if (c->status != ST_DESYNCED || c->patching || c->spectator) return;
        c->patch_wanted = 1; c->resync = 1;
        dsnet_logf("server: player %d asks for a partial resync", c->id);
        maybe_issue_patch(s);
        break;
    case P_PATCHED:
        if (n < 2) return;
        c->patching = 0;
        if (p[1] && c->status == ST_DESYNCED) {   /* in sync again: catch up like after a load (P_READY ends it) */
            c->status = ST_CATCHUP; c->resync = 0; c->ticks_behind = 0; c->behind_at = s->timer;
        }
        dsnet_logf("server: player %d partial resync %s", c->id, p[1] ? "applied" : "failed");
        patch_settle(s);
        break;
    case P_SAVE_FAIL: {                        /* host: no save this time; the guests waiting for it leave (they are told) */
        if (!c->is_host) return;
        int told = 0;
        for (int i = 0; i < MAX_CONNS; i++) {
            sconn *o = s->conn[i];
            if (o && o != c && o->id >= 0 && !o->closing && o->status == ST_LOADING) { dsnet_link_send(&o->link, p, 1); told++; }
        }
        s->jp_pending = 0;
        dsnet_logf("server: the host's save failed, %d waiting guest(s) told", told);
        break;
    }
    case P_RESYNC_REQ:
        if (c->spectator) {                    /* resync or "no world yet": the cached save, never a pause */
            if (c->status == ST_LOADING && c->resync) return;
            c->status = ST_LOADING; c->resync = 1;
            dsnet_logf("server: spectator %d asks for the world", c->id);
            spectator_send_state(s, c);
            break;
        }
        if (c->status == ST_DESYNCED && !c->auto_paused && auto_pause(s)) {   /* the partial resync failed: pause now */
            uint8_t cause = c->id;
            issue(s, DSNET_PAUSE_ALL, DSNET_NO_PLAYER, 0, &cause, 1); c->auto_paused = 1;
        }
        c->status = ST_LOADING; c->resync = 1; c->patching = 0; c->patch_wanted = 0;
        patch_settle(s);
        dsnet_logf("server: player %d asks for resync", c->id);
        request_join_point(s);
        break;
    case P_CHAT: {                             /* relay: from, the sender's name, the text (cut to the limit) */
        if (n < 2) return;
        uint32_t tl = n - 1 > DSNET_CHAT_MAX ? DSNET_CHAT_MAX : n - 1;
        uint8_t b[2 + 32 + DSNET_CHAT_MAX + 1];
        b[0] = P_CHAT; b[1] = (uint8_t)c->id; memset(b + 2, 0, 32); memcpy(b + 2, c->name, utf8_len31(c->name));
        memcpy(b + 34, p + 1, tl); b[34 + tl] = 0;
        dsi_utf8_fix_end((char *)(b + 34));
        tl = (uint32_t)strlen((char *)(b + 34));
        for (int i = 0; i < MAX_CONNS; i++) if (s->conn[i] && s->conn[i]->id >= 0 && !s->conn[i]->closing) dsnet_link_send(&s->conn[i]->link, b, 34 + tl);
        break;
    }
    case P_WORLD:
        if (c->is_host && n >= 49) {
            if (s->has_world && memcmp(s->world, p + 1, 16) && s->save) {   /* another world: the cached save is not it */
                save_drop(s);
            }
            memcpy(s->world, p + 1, 48); s->world[47] = 0; s->has_world = 1;
        }
        break;
    case P_VIEW: {                             /* camera view: to the others that are not loading (dropped, not queued) */
        if (n < 21 || c->spectator) return;     /* a spectator's view is nobody's business */
        uint8_t b[22]; b[0] = P_VIEW; b[1] = (uint8_t)c->id; memcpy(b + 2, p + 1, 20);
        for (int i = 0; i < MAX_CONNS; i++) {
            sconn *o = s->conn[i];
            if (o && o != c && o->id >= 0 && !o->closing && o->status != ST_LOADING && o->status != ST_NEW) dsnet_link_send(&o->link, b, 22);
        }
        break;
    }
    case P_SEL: {                              /* unitsel B1: selected units, to the others that are not loading */
        if (n < 6 || c->spectator) return;
        uint32_t k = p[5]; if (k > DSNET_SEL_MAX || 6 + 16 * k > n) return;
        uint8_t b[7 + 16 * DSNET_SEL_MAX]; b[0] = P_SEL; b[1] = (uint8_t)c->id; memcpy(b + 2, p + 1, 5 + 16 * k);
        for (int i = 0; i < MAX_CONNS; i++) {
            sconn *o = s->conn[i];
            if (o && o != c && o->id >= 0 && !o->closing && o->status != ST_LOADING && o->status != ST_NEW) dsnet_link_send(&o->link, b, 7 + 16 * k);
        }
        break;
    }
    case P_MARK: {                             /* ping add / delete: to the others; adds limited per sender */
        if (n < 12 || (p[1] != DSNET_MARK_ADD && p[1] != DSNET_MARK_DEL)) return;
        if (p[1] == DSNET_MARK_ADD) {
            double now = dsnet_now_ms(), oldest = c->mark_t[c->mark_i];   /* ring of the last N add times */
            if (oldest > 0 && now - oldest < DSNET_MARK_SPAM_MS) return;
            c->mark_t[c->mark_i] = now; c->mark_i = (c->mark_i + 1) % DSNET_MARK_SPAM_N;
        }
        uint8_t b[13]; b[0] = P_MARK; b[1] = (uint8_t)c->id; memcpy(b + 2, p + 1, 11);
        if (p[1] == DSNET_MARK_ADD) b[3] = (uint8_t)c->id;
        for (int i = 0; i < MAX_CONNS; i++) {
            sconn *o = s->conn[i];
            if (o && o != c && o->id >= 0 && !o->closing) dsnet_link_send(&o->link, b, 13);
        }
        break;
    }
    case P_TYPING: {                           /* relay to the others: from, on */
        if (n < 2) return;
        uint8_t b[3] = { P_TYPING, (uint8_t)c->id, (uint8_t)(p[1] != 0) };
        for (int i = 0; i < MAX_CONNS; i++) if (s->conn[i] && s->conn[i] != c && s->conn[i]->id >= 0 && !s->conn[i]->closing) dsnet_link_send(&s->conn[i]->link, b, 3);
        break;
    }
    case P_PONG:
        if (n >= 5) c->ping_ms = (int)(ms32() - get32(p + 1));
        break;
    case P_BUSY:
        if (n >= 2 && !c->spectator) c->busy = p[1] == 2 ? 2 : p[1] != 0;   /* 2 = held by a window */
        break;
    case P_READY:
        if (c->status == ST_CATCHUP) {
            c->status = ST_PLAYING; c->ticks_behind = 0; c->behind_at = s->timer; c->resync = 0; c->auto_paused = 0; c->desync_seen = 0;
            dsnet_logf("server: player %d caught up at timer %u", c->id, s->timer);
        }
        break;
    case P_BLOB: {
        if (!c->is_host && n >= 6 && p[5] == BLOB_MAIL) {   /* Foreign Expedition mail from a guest (spectators send none) */
            if (c->spectator || n < 1 + BLOB_HDR || get32(p + 6) > DSNET_MAIL_MAX) return;
            int r = dsnet_blob_feed(&c->rx, p + 1, n - 1);
            if (r < 0) { dsnet_logf("server: bad mail fragment from player %d", c->id); return; }
            if (r == 1 && c->rx.kind == BLOB_MAIL) {   /* relay: stamp the sender, find the addressee */
                relay_mail(s, c);
                return;
            }
            return;
        }
        if (!c->is_host) {                         /* a guest's desync report part: relay it whole to the host */
            if (c->spectator) return;              /* a spectator's desync is his own: players see nothing */
            if (n < 1 + BLOB_HDR || p[5] != BLOB_REPORT || get32(p + 6) > DSNET_MAX_REPORT) return;
            int r = dsnet_blob_feed(&c->rx, p + 1, n - 1);
            if (r < 0) { dsnet_logf("server: bad report fragment from player %d", c->id); return; }
            if (r == 0) return;
            sconn *h = host_conn(s);
            if (h) dsnet_link_send_blob(&h->link, ++s->blob_id, BLOB_REPORT, 0, (uint32_t)c->id, c->rx.buf, c->rx.total);
            dsnet_logf("server: desync report part from player %d (%u bytes) %s", c->id, c->rx.total, h ? "sent to the host" : "dropped (no host)");
            free(c->rx.buf); c->rx.buf = NULL;
            return;
        }
        int r = dsnet_blob_feed(&c->rx, p + 1, n - 1);
        if (r < 0) { dsnet_logf("server: bad blob fragment from host"); return; }
        if (r == 0) return;
        if (c->rx.kind == BLOB_MAIL) {   /* relay: stamp the sender, find the addressee */
            relay_mail(s, c);
            return;
        }
        if (c->rx.kind == BLOB_FULL) {             /* host's full-state list -> everyone else in game (outside the sim) */
            if (c->rx.total <= DSNET_FULL_MAX)
                for (int i = 0; i < MAX_CONNS; i++)
                    if (live(s->conn[i]) && s->conn[i] != c)
                        dsnet_link_send_blob(&s->conn[i]->link, ++s->blob_id, BLOB_FULL, c->rx.tick, 0, c->rx.buf, c->rx.total);
            free(c->rx.buf); c->rx.buf = NULL;
            return;
        }
        if (c->rx.kind == BLOB_PATCH) {            /* host's state at the PATCH_POINT -> the players in it */
            int sent = 0;
            for (int i = 0; i < MAX_CONNS; i++) {
                sconn *o = s->conn[i];
                if (o && o->id >= 0 && o->patching && !o->is_host) {
                    dsnet_link_send_blob(&o->link, ++s->blob_id, BLOB_PATCH, c->rx.tick, c->rx.seq_after, c->rx.buf, c->rx.total);
                    sent++;
                }
            }
            dsnet_logf("server: patch (%u bytes, tick %u) sent to %d player(s)", c->rx.total, c->rx.tick, sent);
            free(c->rx.buf); c->rx.buf = NULL;
            s->patch_pending = 0;
            maybe_issue_patch(s);                  /* players that asked meanwhile get the next one */
            return;
        }
        if (c->rx.kind != BLOB_SAVE) { free(c->rx.buf); c->rx.buf = NULL; return; }
        if (!s->jp_pending || c->rx.seq_after != s->jp_seq + 1) {   /* not the pending join point's (one issued before
                                                                    FE_START, or a repeat): the old world, never sent on */
            dsnet_logf("server: stale save (seq_after %u, pending join point %s %u) dropped", c->rx.seq_after, s->jp_pending ? "at" : "none, last", s->jp_seq);
            free(c->rx.buf); c->rx.buf = NULL;
            return;
        }
        save_drop(s);
        s->save = c->rx.buf; s->save_len = c->rx.total;
        s->save_tick = c->rx.tick; s->save_seq_after = c->rx.seq_after;
        c->rx.buf = NULL;
        s->jp_pending = 0;
        for (int i = 0; i < MAX_CONNS; i++)
            /* every guest loads it, not only the joiner / resyncing one: the host reloads its own save at the join point
               (a save drops in-progress tasks, mp_game.c), so a guest that kept its memory state would differ from then on
               (3+ players, lan_v10 bug 2026-10-14: the 2nd guest's join desynced the 1st one again and again) */
            if (s->conn[i] && s->conn[i]->id >= 0 && !s->conn[i]->is_host && s->conn[i]->status != ST_NEW) send_save_to(s, s->conn[i]);
        break;
    }
    }
}

static void add_conn(dsnet_server *s, int fd, int local) {
    for (int i = 0; i < MAX_CONNS; i++) if (!s->conn[i]) {
        sconn *c = calloc(1, sizeof *c);
        if (!c) { close(fd); return; }
        dsnet_link_init(&c->link, dsnet_fd_transport(fd));
        c->local = local; c->id = -1; c->last_rx = c->born = dsnet_now_ms();
        if (!local) { struct sockaddr_in a; socklen_t al = sizeof a; memset(&a, 0, sizeof a);
                      if (!getpeername(fd, (struct sockaddr *)&a, &al) && a.sin_family == AF_INET) { c->peer_ip = ntohl(a.sin_addr.s_addr); c->peer_port = ntohs(a.sin_port); } }
        s->conn[i] = c;
        return;
    }
    close(fd);
}

/* MultiplayerServer.Run timer step + TickNet */
static void advance_timer(dsnet_server *s, double *real) {
    for (int ticked = 0; *real > 0 && ticked < 2; ticked++) {
        int any_ok = 0, n_joined = 0, behind = 0, maxb = 0, worst = -1, busy = 0;
        for (int i = 0; i < MAX_CONNS; i++) {
            sconn *c = s->conn[i];
            if (c && c->spectator) continue;      /* spectators never hold, slow or start the timer */
            if (c && c->id >= 0) n_joined++;      /* loading players count for min_players (they need the timer to get a save) */
            if (!c || c->status != ST_PLAYING) continue;
            if (c->busy) busy = 1;
            int e = ext_behind(s, c);
            if (e < s->cfg.ok_behind) any_ok = 1;
            if (e > s->cfg.max_behind) { behind = 1; worst = c->id; }
            if (c->ticks_behind > maxb) maxb = c->ticks_behind;
        }
        if (maxb > s->max_behind_seen) s->max_behind_seen = maxb;
        int can_start = s->started || n_joined >= s->cfg.min_players;
        if (can_start && any_ok && !behind && !busy) {
            s->started = 1;
            s->timer++;
            s->sent_snapshot = s->log_n;
        } else if (s->started) {
            if (behind && s->held % 30 == 0) dsnet_logf("server: timer held at %u, player %d too far behind", s->timer, worst);
            s->held++;
        }
        /* up to 3x slower; a low-fps peer is normally up to a frame's worth of steps behind, so
         * only the backlog above ok_behind counts (rwmt uses maxb/60 with one step per frame) */
        int over = maxb - s->cfg.ok_behind; if (over < 0) over = 0;
        float slow = over / 60.0f; if (slow > 2) slow = 2;
        *real -= s->tpt * (1 + slow);
    }
    if (*real > 0) *real = 0;
}

/* player list for the UI: state, ping, ticks behind; pings once a second */
/* enum dsnet_via: the host's own socket pair, a Steam bridge (loopback from a marked port) or direct TCP */
static int conn_via(const sconn *c) {
    if (c->local) return DSNET_VIA_HOST;
    if (!c->peer_port) return DSNET_VIA_UNKNOWN;
    return (c->peer_ip >> 24) == 127 && dsnet_relay_port_is(c->peer_port) ? DSNET_VIA_STEAM : DSNET_VIA_DIRECT;
}

static void send_players(dsnet_server *s, int ping) {
    uint8_t b[2 + MAX_CONNS * 7], *p = b + 2; int cnt = 0;
    uint8_t via[MAX_CONNS];                                         /* appended after the 6-byte entries (older clients stop at 2 + 6 n) */
    uint8_t sb[4 + MAX_CONNS * 36], *q = sb + 4; int scnt = 0;      /* spectators: their own list (never "players") */
    uint8_t pg[5]; put8(pg, P_PING); put32(pg + 1, ms32());
    for (int i = 0; i < MAX_CONNS; i++) {
        sconn *c = s->conn[i];
        if (!c || c->id < 0) continue;
        if (ping) dsnet_link_send(&c->link, pg, 5);
        if (c->spectator) {
            if (c->closing) continue;
            int st = c->status == ST_PLAYING ? DSNET_NET_IN_SYNC : c->status == ST_DESYNCED || (c->resync && c->desync_seen) ? DSNET_NET_RESYNCING : DSNET_NET_LOADING;
            q = put8(q, c->id); q = put8(q, st); q = put16(q, c->ping_ms > 65535 ? 65535 : c->ping_ms);
            memset(q, 0, 32); memcpy(q, c->name, utf8_len31(c->name)); q += 32;
            scnt++;
            continue;
        }
        int st = c->status == ST_PLAYING ? DSNET_NET_IN_SYNC
               : c->status == ST_DESYNCED || (c->resync && c->desync_seen) ? DSNET_NET_RESYNCING   /* a real desync */
               : DSNET_NET_LOADING;                                     /* loading, also a planned reload (FE start, PvP snapshot) */
        int tb = c->status == ST_PLAYING ? ext_behind(s, c) : 0;
        if (tb < 0) tb = 0;
        if (tb > 65535) tb = 65535;
        p = put8(p, c->id); p = put8(p, st); p = put16(p, c->ping_ms > 65535 ? 65535 : c->ping_ms); p = put16(p, tb);
        via[cnt] = (uint8_t)conn_via(c);
        cnt++;
    }
    memcpy(p, via, (size_t)cnt); p += cnt;
    b[0] = P_PLAYERS; b[1] = cnt;
    send_all_live(s, b, p - b, -1);
    sb[0] = P_SPECT; sb[1] = s->cfg.allow_spectators != 0; sb[2] = (uint8_t)s->cfg.max_spectators; sb[3] = (uint8_t)scnt;
    send_all_live(s, sb, q - sb, -1);
}

static void net_tick(dsnet_server *s) {
    uint32_t busy = 0, window = 0;
    for (int i = 0; i < MAX_CONNS; i++) {
        sconn *c = s->conn[i];
        if (c && c->id >= 0 && !c->spectator && (c->busy || c->status == ST_LOADING || c->status == ST_CATCHUP || c->status == ST_DESYNCED))
            busy |= 1u << c->id;
        if (c && c->id >= 0 && c->id < 32 && !c->spectator && c->busy == 2) window |= 1u << c->id;
    }
    uint8_t b[24], *p = b;
    p = put8(p, P_TIMECTL); p = put32(p, s->timer); p = put32(p, s->sent_snapshot); p = put32(p, (uint32_t)(s->tpt * 1000));
    p = put32(p, busy); p = put32(p, window);
    send_all_live(s, b, p - b, -1);
    /* players still loading get no TIMECTL: tell them who holds the game (a guest waiting for the join save must
       not time out while the host has a Yes/No box open) */
    if (busy != s->held_last[0] || window != s->held_last[1] || ++s->held_n >= 15) {
        uint8_t h[9], *q = h; q = put8(q, P_HELD); q = put32(q, busy); q = put32(q, window);
        for (int i = 0; i < MAX_CONNS; i++) {
            sconn *c = s->conn[i];
            if (c && c->id >= 0 && c->status == ST_LOADING && !c->closing) dsnet_link_send(&c->link, h, q - h);
        }
        s->held_last[0] = busy; s->held_last[1] = window; s->held_n = 0;
    }
    float m = 0;
    for (int i = 0; s->cfg.slow_to_frame_time && i < MAX_CONNS; i++)
        if (s->conn[i] && s->conn[i]->status == ST_PLAYING && !s->conn[i]->spectator && s->conn[i]->frame_ms > m) m = s->conn[i]->frame_ms;
    if (m < s->cfg.tick_ms) m = s->cfg.tick_ms;
    if (m > s->cfg.tick_ms * 4) m = s->cfg.tick_ms * 4;
    s->tpt = m;
}

static void *server_main(void *arg) {
    dsnet_server *s = arg;
    double last = dsnet_now_ms(), real = 0, next_net = last;
    struct pollfd pf[MAX_CONNS + 2];
    int idx[MAX_CONNS + 2];
    while (s->running) {
        int np = 0;
        pf[np] = (struct pollfd){ s->listen_fd, POLLIN, 0 }; idx[np++] = -1;
        pf[np] = (struct pollfd){ s->wake[0], POLLIN, 0 };   idx[np++] = -2;
        for (int i = 0; i < MAX_CONNS; i++) if (s->conn[i]) {
            short ev = POLLIN | (dsnet_link_has_out(&s->conn[i]->link) ? POLLOUT : 0);
            pf[np] = (struct pollfd){ s->conn[i]->link.tr.poll_fd(s->conn[i]->link.tr.t), ev, 0 }; idx[np++] = i;
        }
        double now = dsnet_now_ms();
        double wait = next_net - now;
        if (-real < wait) wait = -real;
        if (wait < 0) wait = 0;
        if (wait > 10) wait = 10;
        poll(pf, np, (int)wait);

        for (int k = 0; k < np; k++) {
            if (!pf[k].revents) continue;
            if (idx[k] == -1) {
                int fd = accept(s->listen_fd, NULL, NULL);
                if (fd >= 0) { int one = 1; setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one); add_conn(s, fd, 0); }
            } else if (idx[k] == -2) {
                char junk[64]; while (read(s->wake[0], junk, sizeof junk) > 0) {}
            }
        }
        pthread_mutex_lock(&s->mu);
        for (int i = 0; i < s->npending; i++) add_conn(s, s->pending_local[i], 1);
        s->npending = 0;
        pthread_mutex_unlock(&s->mu);

        for (int i = 0; i < MAX_CONNS; i++) {
            sconn *c = s->conn[i];
            if (!c) continue;
            dsnet_link_fill(&c->link);
            const uint8_t *body; uint32_t n;
            double t = dsnet_now_ms();
            while (dsnet_link_next(&c->link, &body, &n)) { on_frame(s, c, body, n); c->last_rx = t; }
            /* silent guest (keep-alive every 100 ms): drop it so it leaves instead of holding the timer */
            int tmo = dsnet_rx_timeout_ms();
            if (c->id >= 0 && !c->local && tmo && t - c->last_rx > tmo && !c->link.dead) {   /* never the host's own link (a stalled host) */
                dsnet_logf("server: player %d silent for %d ms, dropped", c->id, (int)(t - c->last_rx));
                c->link.dead = 1;
            }
            /* no accepted HELLO in time (silent socket, or a refused one that never reads its REJECT): free the slot */
            int hto = dsnet_hello_timeout_ms();
            if (c->id < 0 && !c->local && hto && t - c->born > hto && !c->link.dead) {
                dsnet_logf("server: connection without a HELLO for %d ms, closed", (int)(t - c->born));
                c->link.dead = 1;
            }
        }
        now = dsnet_now_ms();
        real += now - last; last = now;
        advance_timer(s, &real);
        if (now >= next_net) {
            net_tick(s);
            next_net += s->cfg.net_ms;
            if (now - s->last_list >= 200) {
                int pg = now - s->last_ping >= 1000;
                send_players(s, pg);
                s->last_list = now; if (pg) s->last_ping = now;
            }
            if (next_net < now) next_net = now + s->cfg.net_ms;
        }
        for (int i = 0; i < MAX_CONNS; i++) {
            if (!s->conn[i]) continue;
            dsnet_link_flush(&s->conn[i]->link);
            if (s->conn[i]->link.dead || (s->conn[i]->closing && !dsnet_link_has_out(&s->conn[i]->link))) drop_conn(s, i);
        }
        pthread_mutex_lock(&s->mu);
        int np2 = 0, ns2 = 0;
        for (int i = 0; i < MAX_CONNS; i++) if (s->conn[i] && s->conn[i]->id >= 0) { if (s->conn[i]->spectator) ns2++; else np2++; }
        memset(s->peer, 0, sizeof s->peer);
        for (int i = 0; i < MAX_CONNS; i++) { sconn *c = s->conn[i];
            if (c && c->id >= 0 && c->id < DSNET_MAX_PLAYERS && !c->spectator) { s->peer[c->id].via = (uint8_t)conn_via(c); s->peer[c->id].ip = c->peer_ip; s->peer[c->id].port = c->peer_port; } }
        s->stats = (dsnet_server_stats){ s->timer, s->log_n, np2, s->held, s->tpt, s->max_behind_seen, s->log_base, ns2, s->spect_saves, s->spect_jps };
        pthread_mutex_unlock(&s->mu);
    }
    /* stopping: tell every player the host ended the session (P_BYE), flushed for at most 300 ms */
    uint8_t bye[2] = { P_BYE, 1 };
    for (int i = 0; i < MAX_CONNS; i++) if (s->conn[i] && s->conn[i]->id >= 0 && !s->conn[i]->link.dead) dsnet_link_send(&s->conn[i]->link, bye, 2);
    for (double t0 = dsnet_now_ms(); dsnet_now_ms() - t0 < 300; ) {
        int left = 0;
        for (int i = 0; i < MAX_CONNS; i++) if (s->conn[i] && !s->conn[i]->link.dead) { dsnet_link_flush(&s->conn[i]->link); left |= dsnet_link_has_out(&s->conn[i]->link); }
        if (!left) break;
        usleep(5000);
    }
    return NULL;
}

dsnet_cfg dsnet_cfg_defaults(void) { return (dsnet_cfg){ .allow_speedup = 1, .allow_pause = 1, .pause_mode = DSNET_PAUSE_ANYONE, .allow_spectators = 1 }; }

dsnet_server *dsnet_server_start(const dsnet_cfg *cfg) {
    dsnet_server *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->cfg = cfg ? *cfg : dsnet_cfg_defaults();
    if (s->cfg.gear_mode < 0 || s->cfg.gear_mode > DSNET_GEAR_OWN_STORAGE) s->cfg.gear_mode = DSNET_GEAR_SHARED_OWN;
    if (!s->cfg.allow_pause || s->cfg.pause_mode < 0 || s->cfg.pause_mode > DSNET_PAUSE_ALL_VOTE) s->cfg.pause_mode = DSNET_PAUSE_NONE;
    if (s->cfg.event_choice < 0 || s->cfg.event_choice > DSNET_EVENT_MAJORITY) s->cfg.event_choice = DSNET_EVENT_OWNER;
    if (s->cfg.population < 0 || s->cfg.population > DSNET_POP_MULTIPLIED) s->cfg.population = DSNET_POP_SHARED;
    s->cfg.shared_fog = s->cfg.shared_fog == 1;
    { dsnet_rules r = { s->cfg.pause_mode, s->cfg.allow_speedup != 0, s->cfg.gear_mode, s->cfg.units_per_player, s->cfg.event_choice, s->cfg.population, s->cfg.shared_fog };
      if (!dsnet_rules_valid(&r)) s->cfg.units_per_player = DSNET_UNITS_DEFAULT; }
    if (s->cfg.min_players <= 0) s->cfg.min_players = 1;
    if (s->cfg.max_behind <= 0) s->cfg.max_behind = 90;
    if (s->cfg.ok_behind <= 0) s->cfg.ok_behind = 40;
    if (s->cfg.tick_ms <= 0) s->cfg.tick_ms = 1000.0f / 60;
    if (s->cfg.net_ms <= 0) s->cfg.net_ms = 1000.0f / 30;
    if (s->cfg.fp_interval <= 0) s->cfg.fp_interval = 30;
    if (s->cfg.max_spectators <= 0 || s->cfg.max_spectators > DSNET_MAX_PLAYERS - 2) s->cfg.max_spectators = DSNET_SPECTATORS_MAX;
    if (!s->cfg.spectator_replay_max) s->cfg.spectator_replay_max = DSNET_SPECTATOR_REPLAY_MAX;
    s->tpt = s->cfg.tick_ms;
    snprintf(s->build_id, sizeof s->build_id, "%s", s->cfg.build_id ? s->cfg.build_id : dsnet_build_id);
    if (!s->cfg.build_id) s->cfg.mod_version = dsnet_mod_version;
    s->round_mode = fegetround();
    pthread_mutex_init(&s->mu, NULL);

    s->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (s->listen_fd < 0) {
        dsnet_logf("server: socket() failed");
        pthread_mutex_destroy(&s->mu); free(s); return NULL;
    }
    int one = 1; setsockopt(s->listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(s->cfg.port) };
    a.sin_addr.s_addr = s->cfg.bind_addr ? inet_addr(s->cfg.bind_addr) : INADDR_ANY;
    if (bind(s->listen_fd, (struct sockaddr *)&a, sizeof a) || listen(s->listen_fd, 16)) {
        dsnet_logf("server: bind/listen on port %u failed", s->cfg.port);
        close(s->listen_fd); pthread_mutex_destroy(&s->mu); free(s); return NULL;
    }
    socklen_t al = sizeof a; getsockname(s->listen_fd, (struct sockaddr *)&a, &al);
    s->port = ntohs(a.sin_port);
    if (pipe(s->wake) != 0) {
        dsnet_logf("server: pipe() failed");
        close(s->listen_fd); pthread_mutex_destroy(&s->mu); free(s); return NULL;
    }
    for (int i = 0; i < 2; i++) fcntl(s->wake[i], F_SETFL, O_NONBLOCK);
    fcntl(s->listen_fd, F_SETFL, O_NONBLOCK);
    s->running = 1;
    if (pthread_create(&s->th, NULL, server_main, s) != 0) {
        dsnet_logf("server: pthread_create() failed");
        s->running = 0;
        close(s->listen_fd); close(s->wake[0]); close(s->wake[1]);
        pthread_mutex_destroy(&s->mu); free(s); return NULL;
    }
    dsnet_logf("server: listening on port %u", s->port);
    return s;
}

uint16_t dsnet_server_port(dsnet_server *s) { return s->port; }

void dsnet_server_get_stats(dsnet_server *s, dsnet_server_stats *out) {
    pthread_mutex_lock(&s->mu); *out = s->stats; pthread_mutex_unlock(&s->mu);
}

int dsnet_server_peer(dsnet_server *s, int player, char *out, size_t n) {
    if (out && n) out[0] = 0;
    if (!s || player < 0 || player >= DSNET_MAX_PLAYERS) return DSNET_VIA_UNKNOWN;
    pthread_mutex_lock(&s->mu);
    int via = s->peer[player].via; uint32_t ip = s->peer[player].ip; uint16_t port = s->peer[player].port;
    pthread_mutex_unlock(&s->mu);
    if (out && n && port && (via == DSNET_VIA_DIRECT || via == DSNET_VIA_STEAM))
        snprintf(out, n, "%u.%u.%u.%u:%u", ip >> 24, ip >> 16 & 255, ip >> 8 & 255, ip & 255, port);
    return via;
}

/* used by dsnet_client_connect_local */
int dsnet_server_add_local(dsnet_server *s, int fd) {
    pthread_mutex_lock(&s->mu);
    int ok = s->npending < 8;
    if (ok) s->pending_local[s->npending++] = fd;
    pthread_mutex_unlock(&s->mu);
    if (ok) write(s->wake[1], "x", 1);
    return ok ? 0 : -1;
}

void dsnet_server_stop(dsnet_server *s) {
    if (!s) return;
    s->running = 0;
    write(s->wake[1], "x", 1);
    pthread_join(s->th, NULL);
    for (int i = 0; i < MAX_CONNS; i++) if (s->conn[i]) {
        free(s->conn[i]->rx.buf); dsnet_link_free(&s->conn[i]->link); free(s->conn[i]);
    }
    for (int i = 0; i < s->npending; i++) close(s->pending_local[i]);
    close(s->listen_fd); close(s->wake[0]); close(s->wake[1]);
    save_drop(s);
    free(s->log); free(s->log_off);
    pthread_mutex_destroy(&s->mu);
    free(s);
}
