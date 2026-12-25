/* Host security & regression test for src/fe_game.c:
 *  - Security hole B1: on_result rejects traversal / non-32-hex run_id (never overwrites Saves)
 *  - Security hole B2: on_result rejects missing run_id and missing/bad export_id without crashing
 *  - Security hole B3: FE_M_RESULT_ACK rejects traversal / non-32-hex run_id (never renames outside runs)
 *  - Host NULL crashes: FE_M_UNITS with malformed entries ({}, missing manifest/closure/unit_guid) never crashes mode_json / cmd_start
 *  - Windows backslash path bug: fe_bring_units and fe_apply_run escape backslashes in JSON so jstr preserves the path
 */
#include <sys/wait.h>
#include "../fe_game.c"

/* ---- minimal stubs for fe_game.c ---- */
uintptr_t ds_base;
char rig_dir[1024];
volatile int64_t rig_frames;
int rig_rv_on;
void (*fe_log_hook)(const char *fmt, ...);
uintptr_t rig_rv_slow(uintptr_t a) { return a; }
void rig_log(const char *fmt, ...) { (void)fmt; }
const char *cmt_msg(const char *s, char *out, size_t n) { snprintf(out, n, "%s", s ? s : ""); return out; }

static int g_is_host = 1;
static int g_in_session = 1;
static uint8_t g_my_uid[16] = { 0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88,0x99,0xaa,0xbb,0xcc,0xdd,0xee,0xff,0x01 };
static int g_mail_sent_cnt;
static uint8_t g_last_mail_kind;
static char g_last_mail_body[512];

typedef struct { uint8_t from[16]; uint8_t kind; uint8_t *data; size_t len; } MockMail;
static MockMail g_inbox[8];
static int g_inbox_r, g_inbox_w;
static void inbox_push(const uint8_t from[16], uint8_t kind, const void *d, size_t n) {
    MockMail *m = &g_inbox[g_inbox_w++];
    memcpy(m->from, from, 16); m->kind = kind;
    m->data = malloc(n + 1); memcpy(m->data, d, n); m->data[n] = 0; m->len = n;
}

mp_session *mp_game_session(void) { return g_in_session ? (mp_session *)0x1 : NULL; }
dsnet_client *mp_client(mp_session *s) { return (dsnet_client *)s; }
int dsnet_is_host(dsnet_client *c) { (void)c; return g_is_host; }
int dsnet_my_uid(dsnet_client *c, uint8_t out[16]) { (void)c; memcpy(out, g_my_uid, 16); return 0; }
int dsnet_player_uid(dsnet_client *c, int slot, uint8_t out[16]) { (void)c; (void)slot; memcpy(out, g_my_uid, 16); return 0; }
uint32_t dsnet_present_mask(dsnet_client *c) { (void)c; return 0; }
int dsnet_mail_send(dsnet_client *c, const uint8_t *to, uint8_t kind, const void *data, size_t len) {
    (void)c; (void)to;
    g_mail_sent_cnt++; g_last_mail_kind = kind;
    size_t k = len < sizeof g_last_mail_body - 1 ? len : sizeof g_last_mail_body - 1;
    memcpy(g_last_mail_body, data, k); g_last_mail_body[k] = 0;
    return 0;
}
int dsnet_mail_poll(dsnet_client *c, uint8_t from[16], uint8_t *kind, uint8_t **data, size_t *len) {
    (void)c;
    if (g_inbox_r >= g_inbox_w) return 0;
    MockMail *m = &g_inbox[g_inbox_r++];
    memcpy(from, m->from, 16); *kind = m->kind; *data = m->data; *len = m->len;
    return 1;
}
void dsnet_rules_get(dsnet_client *c, dsnet_rules *r) { (void)c; memset(r, 0, sizeof *r); }
int dsnet_set_rules(dsnet_client *c, const dsnet_rules *r) { (void)c; (void)r; return 0; }
int dsnet_submit(dsnet_client *c, uint8_t type, uint8_t scope, const void *p, uint16_t len) { (void)c; (void)type; (void)scope; (void)p; (void)len; return 0; }
int dsnet_hold(dsnet_client *c, int on, int reason, const uint8_t uid[16]) { (void)c; (void)on; (void)reason; (void)uid; return 0; }

Obj cdc(void) { return NULL; }
int cur_map(void) { return 0; }
Obj find_unit(int map, Guid g) { (void)map; (void)g; return NULL; }
bool unit_dead(Obj u) { (void)u; return false; }
float unit_stat(Obj u, int s) { (void)u; (void)s; return 0.f; }
Obj dict_int_get(Obj d, int k) { (void)d; (void)k; return NULL; }
void guid_str(Guid g, char out[40]) { (void)g; snprintf(out, 40, "00000000-0000-0000-0000-000000000000"); }
int guid_parse(const char *s, Guid *out) {
    if (!s || strlen(s) != 36 || s[8] != '-' || s[13] != '-' || s[18] != '-' || s[23] != '-') return 0;
    memset(out, 0x5a, sizeof *out); return 1;
}
int mp_game_save_temp(const char *name) { (void)name; return 0; }
int ord_last_pickup(const uint8_t g[16], char *k, size_t kn, int *am) { (void)g; (void)k; (void)kn; (void)am; return -1; }
int fe_hub_template_save(const jv *save) { (void)save; return 0; }
int fe_hub_stock_json(jv *hub) { (void)hub; return 0; }
void fe_hub_use_hints(void) {}
char *mu_ul_entry_json(const char *id, const char *u, char *e, size_t en) { (void)id; (void)u; (void)e; (void)en; return NULL; }
void mu_ul_free(char *s) { free(s); }
int pvp_units_send_entries(jv *entries, char *err, size_t errn) { (void)err; (void)errn; jfree(entries); return 0; }
int pvp_mail_take(dsnet_client *c, const uint8_t from[16], uint8_t kind, const uint8_t *data, size_t len) { (void)c; (void)from; (void)kind; (void)data; (void)len; return 0; }

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static void write_file_str(const char *path, const char *s) {
    FILE *f = fopen(path, "wb"); if (f) { fwrite(s, 1, strlen(s), f); fclose(f); }
}
static int read_file_str(const char *path, char *buf, size_t n) {
    FILE *f = fopen(path, "rb"); if (!f) return -1;
    size_t r = fread(buf, 1, n - 1, f); fclose(f); buf[r] = 0; return 0;
}

static char *make_signed_result(const char *run_id, int with_run_id, const char *units_json) {
    char raw[1024];
    if (with_run_id)
        snprintf(raw, sizeof raw, "{\"fe_result\":1,\"run_id\":\"%s\",\"units\":%s,\"items\":{}}", run_id, units_json);
    else
        snprintf(raw, sizeof raw, "{\"fe_result\":1,\"units\":%s,\"items\":{}}", units_json);
    char err[128];
    jv *v = jparse(raw, strlen(raw), err, sizeof err);
    if (!v) return NULL;
    char h[17];
    jv *c = jcopy(v); jdel(c, "result_hash"); snprintf(h, sizeof h, "%016llx", (unsigned long long)jhash(c)); jfree(c);
    jset(v, "result_hash", jstrv(h));
    size_t n = 0; char *out = jdump(v, 0, &n); jfree(v);
    return out;
}

static int run_no_crash(void (*fn)(void)) {
    fflush(stdout);
    pid_t p = fork();
    if (p == 0) { fn(); _exit(0); }
    int st = 0; waitpid(p, &st, 0);
    return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

static void crash_test_missing_run_id(void) {
    uint8_t from[16] = { 2 };
    char *msg = make_signed_result(NULL, 0, "[]");
    on_result(from, (const uint8_t *)msg, strlen(msg));
    free(msg);
}

static void crash_test_missing_export_id(void) {
    uint8_t from[16] = { 2 };
    char *msg = make_signed_result("0123456789abcdef0123456789abcdef", 1, "[{}]");
    on_result(from, (const uint8_t *)msg, strlen(msg));
    free(msg);
}

static void crash_test_malformed_units_mail(void) {
    uint8_t from[16] = { 3 };
    const char *bad_mail = "{\"entries\":[{},{\"manifest\":{}},{\"manifest\":{\"unit_guid\":\"not-a-guid\"},\"closure\":{}}]}";
    g_is_host = 1; g_inbox_r = g_inbox_w = 0;
    inbox_push(from, FE_M_UNITS, bad_mail, strlen(bad_mail));
    fe_poll();
    (void)mode_json();
    char *r = cmd_start("{}");
    free(r);
}

int main(void) {
    char tmp[] = "/tmp/fe_sec_test.XXXXXX";
    if (!mkdtemp(tmp)) { perror("mkdtemp"); return 1; }
    snprintf(rig_dir, sizeof rig_dir, "%s", tmp);

    char saves_dir[1200], victim[1300];
    snprintf(saves_dir, sizeof saves_dir, "%s/data/Saves", rig_dir);
    mkdirs(saves_dir);
    snprintf(victim, sizeof victim, "%s/victim.json", saves_dir);
    write_file_str(victim, "{\"intact\":true}");

    /* B1: path traversal in on_result with empty units must NOT overwrite Saves/victim.json */
    uint8_t attacker[16] = { 9 };
    char *trav = make_signed_result("../../Saves/victim", 1, "[]");
    g_mail_sent_cnt = 0;
    on_result(attacker, (const uint8_t *)trav, strlen(trav));
    free(trav);
    char got[256] = "";
    CHECK(read_file_str(victim, got, sizeof got) == 0 && strcmp(got, "{\"intact\":true}") == 0);
    CHECK(g_mail_sent_cnt == 0);

    /* B2: missing run_id and missing export_id must NOT crash */
    CHECK(run_no_crash(crash_test_missing_run_id));
    CHECK(run_no_crash(crash_test_missing_export_id));

    /* B3: FE_M_RESULT_ACK with traversal run_id must NOT rename a file outside runs/<32hex>/results/ */
    char uh[33]; hex_of(attacker, uh);
    char runs_dir[1300], trap_dir[1300], trap_file[1400], trap_deliv[1450];
    fe_path(runs_dir, sizeof runs_dir, "runs"); mkdirs(runs_dir);
    snprintf(trap_dir, sizeof trap_dir, "%s/data/trap/results", rig_dir);
    mkdirs(trap_dir);
    snprintf(trap_file, sizeof trap_file, "%s/%s.json", trap_dir, uh);
    snprintf(trap_deliv, sizeof trap_deliv, "%s.delivered", trap_file);
    write_file_str(trap_file, "{}");
    run_m = jobj(); jset(run_m, "run_id", jstrv("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"));
    g_is_host = 1; g_inbox_r = g_inbox_w = 0;
    const char *bad_ack = "../../trap";
    inbox_push(attacker, FE_M_RESULT_ACK, bad_ack, strlen(bad_ack));
    fe_poll();
    CHECK(access(trap_file, F_OK) == 0 && access(trap_deliv, F_OK) != 0);
    jfree(run_m); run_m = NULL;

    /* B4: Host NULL crash on malformed FE_M_UNITS entries */
    CHECK(run_no_crash(crash_test_malformed_units_mail));

    /* B5: Windows backslash path in fe_apply_run survives JSON encoding -> jstr (backup does not fail!) */
    char exp_dir[1300], res_dir[1300], exp_path[1400], res_path[1400];
    fe_path(exp_dir, sizeof exp_dir, "exports"); mkdirs(exp_dir);
    fe_path(res_dir, sizeof res_dir, "results"); mkdirs(res_dir);
    const char *rid = "0123456789abcdef0123456789abcdef";
    const char *eid = "fedcba9876543210fedcba9876543210";
    snprintf(exp_path, sizeof exp_path, "%s/%s.json", exp_dir, eid);
    write_file_str(exp_path, "{\"manifest\":{\"export_id\":\"fedcba9876543210fedcba9876543210\",\"home_campaign_guid\":\"11111111-2222-3333-4444-555555555555\"}}");
    char *good_res = make_signed_result(rid, 1, "[{\"export_id\":\"fedcba9876543210fedcba9876543210\"}]");
    snprintf(res_path, sizeof res_path, "%s/%s.json", res_dir, rid);
    write_file_str(res_path, good_res); free(good_res);
    char bs_dir[1300], bs_home[1400];
    snprintf(bs_dir, sizeof bs_dir, "%s/data/win\\dir", rig_dir);
    mkdirs(bs_dir);
    snprintf(bs_home, sizeof bs_home, "%s/home.json", bs_dir);
    write_file_str(bs_home, "{\"not_a_full_save\":1}");
    char out_f[256] = "", err[256] = "";
    fe_apply_run(rid, bs_home, 0, out_f, sizeof out_f, err, sizeof err);
    printf("  fe_apply_run backslash err: %s\n", err);
    CHECK(strstr(err, "backup failed") == NULL);

    /* B6: Windows backslash path in fe_bring_units survives JSON encoding -> jstr */
    char bs_save[1400];
    snprintf(bs_save, sizeof bs_save, "%s/bring.json", bs_dir);
    const char *ug = "11111111-2222-3333-4444-555555555555";
    write_file_str(bs_save,
        "{\"CampaignSaveHeader\":{\"CampaignGuid\":\"22222222-2222-3333-4444-555555555555\",\"SaveName\":\"BS\",\"Version\":\"DS_1\"},"
        "\"EntityContainerSaveData\":{\"UnitContainerSaveData\":{\"Base\":{\"PlayerGuidList\":[\"11111111-2222-3333-4444-555555555555\"],\"UnitSaveDataDictionary\":{}}},\"EntityPositions\":{\"Base\":{}},\"ItemContainerSaveData\":{\"Base\":{}}},"
        "\"EntityComponentSaveData\":{\"EntityComponents\":{\"11111111-2222-3333-4444-555555555555\":[]}}}");
    char guids[1][40]; snprintf(guids[0], sizeof guids[0], "%s", ug);
    char berr[256] = "";
    int brc = fe_bring_units(bs_save, (const char (*)[40])guids, 1, berr, sizeof berr);
    printf("  fe_bring_units backslash rc=%d err=%s\n", brc, berr);
    CHECK(brc == 0);

    printf(fails ? "test_sec_fe: %d FAIL\n" : "test_sec_fe: all PASS\n", fails);
    return fails != 0;
}
