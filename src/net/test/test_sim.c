/* dsnet's save header (simstate) on bad input: dsnet_client.c is compiled in here so sim_deserialize can be fed
 * exact bytes. A failed parse must leave the state as it was; owners must index known players. Code review #2, #5.
 * Also the packed save (dsnet_save_pack / dsnet_save_unpack): back byte for byte; a damaged one ends the session, never a
 * game that plays on without the host's world. */
#include "../dsnet_client.c"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { printf("  FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); failures++; ok = 0; } } while (0)

static void feed_save(dsnet_client *c, uint8_t kind, const uint8_t *w, uint32_t wl) {   /* the frames a guest gets */
    for (uint32_t off = 0; off < wl; off += DSNET_FRAG) {
        uint8_t f[1 + BLOB_HDR + DSNET_FRAG] = { 0 }, *p = f; uint32_t m = wl - off < DSNET_FRAG ? wl - off : DSNET_FRAG;
        p = put8(p, P_BLOB); p = put32(p, 1); p = put8(p, kind); p = put32(p, wl); p = put32(p, off); p = put32(p, 90); p = put32(p, 5);
        memcpy(f + 1 + BLOB_HDR, w + off, m); on_frame(c, f, 1 + BLOB_HDR + m);
    }
}
static dsnet_client *waiting_guest(void) {
    dsnet_client *c = calloc(1, sizeof *c); c->player = 1; c->welcomed = 1; c->needs_state = 1;
    return c;
}

/* breaks: a join loads other bytes than the host sent, or a damaged save leaves the guest playing out of step */
static void test_save_packed(void) {
    int ok = 1;
    enum { N = 300000 };
    static uint8_t text[N + 64], noise[N];
    size_t k = 0; for (int i = 0; k < N; i++) k += (size_t)snprintf((char *)text + k, 64, "{\"id\":%d,\"hp\":%d},", i, i * 7919 % 1000);
    uint32_t x = 1; for (int i = 0; i < N; i++) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; noise[i] = (uint8_t)x; }
    uint32_t wl = 0, n;
    CHECK(!dsnet_save_pack(noise, N, &wl), "bytes that do not get smaller were packed (%u)", wl);
    uint8_t *w = dsnet_save_pack(text, N, &wl);
    CHECK(w && wl < N / 3, "text: %u bytes packed", wl);
    if (!w) return;
    dsnet_client *c = waiting_guest();
    feed_save(c, BLOB_SAVE_Z, w, wl);
    CHECK(c->has_pending && c->pending_len == N && !memcmp(c->pending, text, N) && c->pending_tick == 90 && !c->link.dead, "packed save not taken whole");
    free(c->pending); free(c);
    c = waiting_guest();                                       /* from a 0.1.36 host: plain */
    feed_save(c, BLOB_SAVE, text, N);
    CHECK(c->has_pending && c->pending_len == N && !memcmp(c->pending, text, N), "plain save not taken whole");
    free(c->pending); free(c);
    CHECK(!dsnet_save_unpack(w, wl - 1, &n) && !dsnet_save_unpack(w, 4, &n) && !dsnet_save_unpack(w, 3, &n), "a cut save was taken");
    uint32_t lens[5] = { 0, N - 1, N + 1, DSNET_MAX_BLOB + 1, 0xffffffffu };   /* N - 1: the stream holds more than it says */
    for (int i = 0; i < 5; i++) { put32(w, lens[i]); CHECK(!dsnet_save_unpack(w, wl, &n), "wrong length %u was taken", lens[i]); }
    put32(w, N); w[wl / 2] ^= 0x10;
    CHECK(!dsnet_save_unpack(w, wl, &n), "a changed byte was taken");
    c = waiting_guest();
    feed_save(c, BLOB_SAVE_Z, w, wl);
    CHECK(c->link.dead && c->save_fail == DSNET_SAVE_FAIL_HOST && c->needs_state && !c->has_pending, "a guest played on after a damaged save");
    free(c); free(w);
    printf("%s save_packed: %d bytes of text sent as %u, back byte for byte, plain one too; cut, changed and wrong-length saves refused, the guest leaves\n",
           ok ? "PASS" : "FAIL", N, wl);
}

int main(void) {
    int ok = 1;
    static simstate src, dst, keep;
    src.present = 3; src.nknown = 2;
    memset(src.known[0].uid, 0x11, 16); memset(src.known[1].uid, 0x22, 16);
    src.nown = 1; memset(src.own[0].guid, 0xEE, 16); src.own[0].owner = 1;
    src.nitem = 1; memset(src.item[0].guid, 0xDD, 16); src.item[0].owner = 0;
    static uint8_t buf[SIM_BYTES];
    size_t n = sim_serialize(&src, buf);
    size_t own_at = 0;
    for (size_t i = 0; i + 17 <= n; i++) if (!memcmp(buf + i, src.own[0].guid, 16)) { own_at = i; break; }

    dst.present = 0x80; dst.nknown = 0; dst.lend_seq = 42; keep = dst;
    CHECK(own_at && sim_deserialize(&dst, buf, own_at + 17) < 0 && !memcmp(&dst, &keep, sizeof dst),
          "cut after the units: state changed (nknown %d, nown %d)", dst.nknown, dst.nown);
    dst = keep;
    buf[own_at + 16] = 2;                       /* owner 2 of 2 known players */
    CHECK(sim_deserialize(&dst, buf, n) < 0 && !memcmp(&dst, &keep, sizeof dst), "owner past known[] accepted");
    buf[own_at + 16] = 1;
    long u = sim_deserialize(&dst, buf, n);
    CHECK(u == (long)n && dst.nknown == 2 && dst.nown == 1 && dst.own[0].owner == 1 && dst.lend_seq == 42,
          "good header: used %ld, nknown %d, nown %d, lend_seq %u", u, dst.nknown, dst.nown, dst.lend_seq);
    printf("%s sim_header: cut header and owner past known[] refused with the state unchanged; good one loaded (local fields kept)\n",
           ok ? "PASS" : "FAIL");
    test_save_packed();
    printf("%d failure(s)\n", failures);
    return failures != 0;
}
