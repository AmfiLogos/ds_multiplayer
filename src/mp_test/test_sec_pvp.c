/* Host security & session-reset test for src/pvp_units.c:
 *  - Host NULL crashes: malformed PVP_M_UNITS mail ({}, missing manifest/unit_guid/closure) never crashes host_take or cmd_start
 *  - Session reset: changing session clears recv_entries, n_received, owners_kept, roster cleanly
 */
#include <sys/wait.h>
#include "../pvp_units.c"

uintptr_t ds_base;
char rig_dir[1024];
volatile int64_t rig_frames;
void (*fe_log_hook)(const char *fmt, ...);
void rig_log(const char *fmt, ...) { (void)fmt; }

static mp_session *g_sess = (mp_session *)0x1;
static unsigned g_sgen = 1;
static int g_is_host = 1;
static uint8_t g_my_uid[16] = { 0xaa,0xbb,0xcc,0xdd,0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88,0x99,0x00,0xee,0xff };

mp_session *mp_game_session(void) { return g_sess; }
unsigned mp_game_session_gen(void) { return g_sgen; }
dsnet_client *mp_client(mp_session *s) { return (dsnet_client *)s; }
int dsnet_is_host(dsnet_client *c) { (void)c; return g_is_host; }
int dsnet_my_uid(dsnet_client *c, uint8_t out[16]) { (void)c; memcpy(out, g_my_uid, 16); return 0; }
int dsnet_player_uid(dsnet_client *c, int p, uint8_t out[16]) { (void)c; (void)p; memcpy(out, g_my_uid, 16); return 0; }
uint32_t dsnet_present_mask(dsnet_client *c) { (void)c; return 0; }
int dsnet_mail_send(dsnet_client *c, const uint8_t *to, uint8_t kind, const void *data, size_t len) { (void)c; (void)to; (void)kind; (void)data; (void)len; return 0; }
int dsnet_mail_poll(dsnet_client *c, uint8_t from[16], uint8_t *kind, uint8_t **data, size_t *len) { (void)c; (void)from; (void)kind; (void)data; (void)len; return 0; }
size_t dsnet_export_owners(dsnet_client *c, uint8_t *buf, size_t cap) {
    (void)c;
    if (buf && cap >= 8) memset(buf, 0x42, 8);
    return 8;
}
int dsnet_import_owners(dsnet_client *c, const uint8_t *buf, size_t len) { (void)c; (void)buf; (void)len; return 0; }
int dsnet_submit(dsnet_client *c, uint8_t type, uint8_t scope, const void *p, uint16_t len) { (void)c; (void)type; (void)scope; (void)p; (void)len; return 0; }
int cur_map(void) { return 0; }
int busy(void) { return 0; }
int guid_parse(const char *s, Guid *out) {
    if (!s || strlen(s) != 36 || s[8] != '-' || s[13] != '-' || s[18] != '-' || s[23] != '-') return 0;
    memset(out, 0x33, sizeof *out); return 1;
}
int pvp_mods_mail(dsnet_client *c, const uint8_t from[16], uint8_t kind, const uint8_t *data, size_t len) { (void)c; (void)from; (void)kind; (void)data; (void)len; return 0; }
void pvp_mods_frame(void) {}
int pvp_snap_world_lock(void) { return 0; }
void pvp_set_hold(int on) { (void)on; }
int pvp_rules_view_mail(dsnet_client *c, const uint8_t from[16], uint8_t kind, const uint8_t *data, size_t len) { (void)c; (void)from; (void)kind; (void)data; (void)len; return 0; }
void fe_poll(void) {}

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static int run_no_crash(void (*fn)(void)) {
    fflush(stdout);
    pid_t p = fork();
    if (p == 0) { fn(); _exit(0); }
    int st = 0; waitpid(p, &st, 0);
    return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

static void crash_test_bad_pvp_mail(void) {
    uint8_t from[16] = { 7 };
    const char *bad = "{\"entries\":[{},{\"manifest\":{}},{\"manifest\":{\"unit_guid\":\"11111111-2222-3333-4444-555555555555\"},\"closure\":{}}]}";
    pvp_mail_take((dsnet_client *)g_sess, from, PVP_M_UNITS, (const uint8_t *)bad, strlen(bad));
    char *r = cmd_start();
    free(r);
}

int main(void) {
    /* 1. Malformed guest PVP_M_UNITS must never crash host_take or cmd_start */
    CHECK(run_no_crash(crash_test_bad_pvp_mail));

    /* 2. Valid entry brought -> cmd_start populates owners_kept & recv_entries & roster -> session change MUST clear all */
    uint8_t guest[16] = { 5 };
    const char *good =
        "{\"entries\":[{\"manifest\":{\"export_id\":\"0123456789abcdef0123456789abcdef\","
        "\"unit_guid\":\"11111111-2222-3333-4444-555555555555\",\"name_key\":\"Hero\"},"
        "\"closure\":{\"fe_closure\":1,\"unit\":{\"guid\":\"11111111-2222-3333-4444-555555555555\","
        "\"components\":[]},\"items\":{}}}]}";
    pvp_mail_take((dsnet_client *)g_sess, guest, PVP_M_UNITS, (const uint8_t *)good, strlen(good));
    CHECK(n_received == 1 && nroster == 1);
    char *r = cmd_start();
    CHECK(r && strstr(r, "\"ok\":true") && owners_kept != NULL && owners_len == 8);
    free(r);

    /* Switch to a new session (even reusing same pointer with bumped session gen!) */
    g_sgen = 2;
    pvp_units_frame();
    CHECK(n_received == 0 && recv_entries == NULL && owners_kept == NULL && owners_len == 0 && nroster == 0 && armed == 0 && pending == NULL);

    printf(fails ? "test_sec_pvp: %d FAIL\n" : "test_sec_pvp: all PASS\n", fails);
    return fails != 0;
}
