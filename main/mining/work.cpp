#include "work.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mbedtls/sha256.h"
#include "mining/payout.h"
#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
static void *cb_alloc(size_t n)
{
    void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : malloc(n);
}
#else
static void *cb_alloc(size_t n) { return malloc(n); }
#endif

static char *cb_strdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *p = (char *) cb_alloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

// 0x00000000FFFF0000...0000 as a double
static const double TRUEDIFFONE = 26959535291011309493156476344723991336010898738574164086137773096960.0;

static uint8_t hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return 0;
}

static void swap_words(const uint8_t *in, uint8_t *out, size_t len)
{
    for (size_t i = 0; i < len; i += 4) {
        out[i + 0] = in[i + 3];
        out[i + 1] = in[i + 2];
        out[i + 2] = in[i + 1];
        out[i + 3] = in[i + 0];
    }
}

static void reverse(uint8_t *d, size_t len)
{
    for (size_t i = 0; i < len / 2; i++) {
        uint8_t t = d[i];
        d[i] = d[len - 1 - i];
        d[len - 1 - i] = t;
    }
}

static double le256_to_double(const uint8_t *h)
{
    double r = 0;
    for (int i = 31; i >= 0; i--) r = r * 256.0 + h[i];
    return r;
}

namespace work {

void dsha256(const uint8_t *data, size_t len, uint8_t out[32])
{
    uint8_t tmp[32];
    mbedtls_sha256(data, len, tmp, 0);
    mbedtls_sha256(tmp, 32, out, 0);
}

size_t hex2bin(const char *hex, uint8_t *bin, size_t bin_len)
{
    size_t n = 0;
    while (hex[0] && hex[1] && n < bin_len) {
        bin[n++] = (hexval(hex[0]) << 4) | hexval(hex[1]);
        hex += 2;
    }
    return n;
}

void bin2hex(const uint8_t *bin, size_t len, char *hex)
{
    static const char *digits = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        hex[2 * i] = digits[bin[i] >> 4];
        hex[2 * i + 1] = digits[bin[i] & 0xf];
    }
    hex[2 * len] = 0;
}

#if AF_ASIC_BM1397
// SHA-256 of one 64-byte block from the standard initial state: the midstate the
// BM1397 continues from. Big-endian state words.
static void sha256_midstate(const uint8_t block[64], uint8_t out[32])
{
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts(&ctx, 0);
    mbedtls_internal_sha256_process(&ctx, block);
    for (int i = 0; i < 8; i++) {
        uint32_t v = ctx.state[i];
        out[4 * i] = v >> 24;
        out[4 * i + 1] = v >> 16;
        out[4 * i + 2] = v >> 8;
        out[4 * i + 3] = v;
    }
    mbedtls_sha256_free(&ctx);
}

// Up to four midstates, the version stepped through the pool's mask for each
// (one if the pool allows no rolling), as the reference firmware sends them.
static void build_midstates(const Work &w, AsicJob &cj)
{
    uint8_t hdr[64], mid[32];
    uint32_t version = w.version;
    cj.num_midstates = 0;
    memset(cj.midstate, 0, sizeof(cj.midstate));
    for (int i = 0; i < 4; i++) {
        if (i > 0) {
            if (!w.version_mask) break;
            version = work::next_version(version, w.version_mask);
        }
        memcpy(hdr, &version, 4);
        memcpy(hdr + 4, w.prev_hash, 32);
        memcpy(hdr + 36, w.merkle_root, 28);
        sha256_midstate(hdr, mid);
        for (int k = 0; k < 8; k++) memcpy(cj.midstate[i] + 4 * k, mid + 4 * (7 - k), 4);  // word order reversed
        cj.num_midstates++;
    }
}
#endif

// The rest of a unit of work, once w.merkle_root is known.
static void finish(const StratumJob &sj, uint32_t version, uint32_t ntime, uint32_t version_mask, double pool_diff, Work &w,
                   AsicJob &cj)
{
    strncpy(w.job_id, sj.job_id, sizeof(w.job_id) - 1);
    w.job_id[sizeof(w.job_id) - 1] = 0;
    w.version = version;
    w.version_mask = version_mask;
    w.ntime = ntime;
    w.nbits = sj.nbits;
    w.pool_diff = pool_diff;
    swap_words(sj.prev_hash_raw, w.prev_hash, 32);
    w.valid = true;

#if AF_ASIC_BM1397
    memcpy(cj.merkle4, w.merkle_root + 28, 4);
    memset(cj.starting_nonce, 0, 4);
    memcpy(cj.nbits, &sj.nbits, 4);
    memcpy(cj.ntime, &w.ntime, 4);
    build_midstates(w, cj);
#else
    // chip job: merkle/prevhash word-swapped and fully reversed
    uint8_t tmp[32];
    swap_words(w.merkle_root, tmp, 32);
    reverse(tmp, 32);
    memcpy(cj.merkle_root, tmp, 32);
    memcpy(tmp, sj.prev_hash_raw, 32);
    reverse(tmp, 32);
    memcpy(cj.prev_block_hash, tmp, 32);
    memset(cj.starting_nonce, 0, 4);
    memcpy(cj.nbits, &sj.nbits, 4);
    memcpy(cj.ntime, &w.ntime, 4);
    memcpy(cj.version, &w.version, 4);
#endif
}

void build(const StratumJob &sj, const char *extranonce1, uint32_t en2, int en2_len, uint32_t version_mask,
           double pool_diff, Work &w, AsicJob &cj)
{
    // extranonce2: big-endian hex of the counter, padded to en2_len bytes
    // (pools.cpp only accepts 1..16; never index the buffer with anything else)
    if (en2_len > 16) en2_len = 16;
    if (en2_len < 1) en2_len = 1;
    uint32_t m_en2 = en2_len < 4 ? (en2 & ((1u << (en2_len * 8)) - 1)) : en2;
    snprintf(w.extranonce2, sizeof(w.extranonce2), "%0*lx", en2_len * 2, (unsigned long) m_en2);
    w.extranonce2[en2_len * 2] = 0;

    // coinbase = coinb1 + en1 + en2 + coinb2
    // 4-slot LRU cache in PSRAM: pre-hashes (coinb1 + en1) once per template into pre_ctx
    // so every job only clones the SHA-256 midstate and hashes (en2 + coinb2).
    struct CbCache {
        char *cb1 = nullptr, *cb2 = nullptr, *en1 = nullptr;
        uint8_t *post = nullptr;
        size_t post_len = 0;
        mbedtls_sha256_context pre_ctx;
        bool pre_ctx_valid = false;
        uint32_t seq = 0;
        void clear()
        {
            free(cb1); free(cb2); free(en1);
            free(post);
            cb1 = cb2 = en1 = nullptr;
            post = nullptr;
            post_len = 0;
            if (pre_ctx_valid) {
                mbedtls_sha256_free(&pre_ctx);
                pre_ctx_valid = false;
            }
            seq = 0;
        }
    };
    static CbCache s_cb[4];
    static uint32_t s_cb_seq = 0;
    CbCache *ce = nullptr;
    for (auto &c : s_cb) {
        if (c.pre_ctx_valid && c.cb1 && c.cb2 && c.en1 &&
            strcmp(c.cb1, sj.coinb1) == 0 && strcmp(c.cb2, sj.coinb2) == 0 && strcmp(c.en1, extranonce1) == 0) {
            ce = &c;
            break;
        }
    }
    if (!ce) {
        ce = &s_cb[0];
        for (auto &c : s_cb)
            if (c.seq < ce->seq) ce = &c;
        ce->clear();
        size_t l1 = strlen(sj.coinb1), le1 = strlen(extranonce1), l2 = strlen(sj.coinb2);
        size_t pre_len = (l1 + le1) / 2;
        size_t post_len = l2 / 2;
        ce->cb1 = cb_strdup(sj.coinb1);
        ce->cb2 = cb_strdup(sj.coinb2);
        ce->en1 = cb_strdup(extranonce1);
        uint8_t *pre_tmp = pre_len ? (uint8_t *) cb_alloc(pre_len) : nullptr;
        ce->post = post_len ? (uint8_t *) cb_alloc(post_len) : nullptr;
        if (!ce->cb1 || !ce->cb2 || !ce->en1 || (pre_len && !pre_tmp) || (post_len && !ce->post)) {
            free(pre_tmp);
            ce->clear();
            w.valid = false;
            return;
        }
        size_t actual_pre = 0;
        if (pre_tmp) {
            actual_pre = hex2bin(sj.coinb1, pre_tmp, pre_len);
            actual_pre += hex2bin(extranonce1, pre_tmp + actual_pre, pre_len - actual_pre);
        }
        mbedtls_sha256_init(&ce->pre_ctx);
        mbedtls_sha256_starts(&ce->pre_ctx, 0);
        if (pre_tmp && actual_pre) mbedtls_sha256_update(&ce->pre_ctx, pre_tmp, actual_pre);
        free(pre_tmp);  // pre bytes are already absorbed into pre_ctx
        ce->pre_ctx_valid = true;
        if (ce->post) ce->post_len = hex2bin(sj.coinb2, ce->post, post_len);
    }
    ce->seq = ++s_cb_seq;

    uint8_t en2_bin[16];
    size_t le2 = hex2bin(w.extranonce2, en2_bin, sizeof(en2_bin));

    // Clone cached (coinb1+en1) midstate and stream only (en2_bin, post): zero per-job alloc/copy
    uint8_t first[32], pair[64];
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_clone(&ctx, &ce->pre_ctx);
    if (le2) mbedtls_sha256_update(&ctx, en2_bin, le2);
    if (ce->post && ce->post_len) mbedtls_sha256_update(&ctx, ce->post, ce->post_len);
    mbedtls_sha256_finish(&ctx, first);
    mbedtls_sha256_free(&ctx);
    mbedtls_sha256(first, 32, pair, 0);

    for (int i = 0; i < sj.n_merkle; i++) {
        memcpy(pair + 32, sj.merkle[i], 32);
        dsha256(pair, 64, pair);
    }
    // pair[0..31] is the merkle root in natural (header) byte order
    memcpy(w.merkle_root, pair, 32);

    finish(sj, sj.version, sj.ntime, version_mask, pool_diff, w, cj);
}

void build_fixed(const StratumJob &sj, uint32_t ntime, uint32_t seq, uint32_t version_mask, double pool_diff, Work &w,
                 AsicJob &cj)
{
    w.extranonce2[0] = 0;
    memcpy(w.merkle_root, sj.root, 32);
#if AF_ASIC_BM1397
    const uint32_t version = version_after(sj.version, version_mask, seq * 4);  // four midstates per job
#else
    const uint32_t version = sj.version;
#endif
    finish(sj, version, ntime, version_mask, pool_diff, w, cj);
}

double nonce_difficulty(const Work &w, uint32_t nonce, uint32_t version, uint8_t *hash_out)
{
    uint8_t hdr[80];
    memcpy(hdr, &version, 4);
    memcpy(hdr + 4, w.prev_hash, 32);
    memcpy(hdr + 36, w.merkle_root, 32);
    memcpy(hdr + 68, &w.ntime, 4);
    memcpy(hdr + 72, &w.nbits, 4);
    memcpy(hdr + 76, &nonce, 4);
    uint8_t h[32];
    dsha256(hdr, 80, h);
    if (hash_out) memcpy(hash_out, h, 32);
    double v = le256_to_double(h);
    return v > 0 ? TRUEDIFFONE / v : 0;
}

double nbits_to_difficulty(uint32_t nbits)
{
    int exp = nbits >> 24;
    double mant = nbits & 0xffffff;
    if (!mant) return 0;
    double target = mant * pow(256.0, exp - 3);
    return TRUEDIFFONE / target;
}

uint32_t block_height_from_coinb1(const char *coinb1)
{
    // version(4) + vin count(1) + prevout(36) + script len(1) => push opcode
    if (!coinb1 || strlen(coinb1) < 86 + 8) return 0;
    uint8_t push;
    hex2bin(coinb1 + 84, &push, 1);
    if (push < 1 || push > 4) return 0;
    uint8_t b[4] = {};
    hex2bin(coinb1 + 86, b, push);
    return b[0] | (b[1] << 8) | (b[2] << 16) | ((uint32_t) b[3] << 24);
}

static uint64_t read_varint(const uint8_t *b, size_t len, size_t &o)
{
    if (o >= len) return 0;
    uint8_t f = b[o++];
    if (f < 0xfd) return f;
    int n = f == 0xfd ? 2 : f == 0xfe ? 4 : 8;
    uint64_t v = 0;
    for (int i = 0; i < n && o < len; i++) v |= (uint64_t) b[o++] << (8 * i);
    return v;
}

void describe_template(const StratumJob &sj, const char *en1, int en2_len, BlockTemplate &t, const char *user)
{
    t.height = block_height_from_coinb1(sj.coinb1);
    t.ntime = sj.ntime;
    t.nbits = sj.nbits;
    t.version = sj.version;
    t.branches = (uint8_t) sj.n_merkle;
    // prev hash for display: header order reversed
    uint8_t ph[32];
    swap_words(sj.prev_hash_raw, ph, 32);
    reverse(ph, 32);
    bin2hex(ph, 32, t.prev_hash);

    if (sj.fixed_root) {
        t.valid = true;
        return;  // the pool shows no coinbase on a standard channel
    }

    // rebuild the coinbase with a zero extranonce2 and walk its outputs
    if (en2_len < 0 || en2_len > 16) return;  // pools.cpp refuses these; never size a buffer from one
    size_t l1 = strlen(sj.coinb1) / 2, le1 = strlen(en1) / 2, l2 = strlen(sj.coinb2) / 2;
    size_t len = l1 + le1 + en2_len + l2;
    uint8_t cb_stack[512];
    uint8_t *cb_heap = len > sizeof(cb_stack) ? (uint8_t *) calloc(1, len) : nullptr;
    if (len > sizeof(cb_stack) && !cb_heap) return;
    uint8_t *cb = cb_heap ? cb_heap : cb_stack;
    if (!cb_heap) memset(cb, 0, len);
    hex2bin(sj.coinb1, cb, l1);
    hex2bin(en1, cb + l1, le1);
    hex2bin(sj.coinb2, cb + l1 + le1 + en2_len, l2);

    size_t o = 4;                          // version
    read_varint(cb, len, o);               // input count (1)
    o += 36;                               // prevout
    uint64_t slen = read_varint(cb, len, o);
    // lengths come from the pool: check against what's left (an offset plus a
    // 64-bit length can wrap past any `> len` test)
    if (o > len || slen > len - o) slen = o <= len ? len - o : 0;
    size_t script = o;
    size_t sig_len = slen < 100 ? (size_t) slen : 100;  // consensus caps a coinbase scriptSig at 100
    bin2hex(cb + script, sig_len, t.script_sig);
    o += (size_t) slen + 4;                // script + sequence
    // printable coinbase text, skipping the height push
    // keep only runs of 4+ printable characters so random bytes don't leak in
    int tl = 0;
    size_t start = script + 1 + (script < len ? cb[script] : 0);
    size_t run = 0;
    for (size_t i = start; i <= script + slen && i <= len; i++) {
        bool printable = i < script + slen && i < len && cb[i] >= 0x20 && cb[i] < 0x7f;
        if (printable) {
            run++;
            continue;
        }
        if (run >= 4) {
            if (tl && tl < (int) sizeof(t.tag) - 1) t.tag[tl++] = ' ';
            for (size_t k = i - run; k < i && tl < (int) sizeof(t.tag) - 1; k++) t.tag[tl++] = (char) cb[k];
        }
        run = 0;
    }
    t.tag[tl] = 0;

    // your address (solo pools pay the one in the username) as an output script
    uint8_t mine[payout::MAX_SCRIPT];
    size_t mine_len = 0;
    payout::Net net = payout::Net::Main;
    if (user && payout::user_address(user, t.payout_addr, sizeof(t.payout_addr), &net))
        mine_len = payout::address_to_script(t.payout_addr, mine, sizeof(mine), &net);

    uint64_t outs = read_varint(cb, len, o);
    uint64_t sats = 0, to_me = 0;
    for (uint64_t i = 0; i < outs && o + 8 <= len; i++) {
        uint64_t v = 0;
        for (int b = 0; b < 8; b++) v |= (uint64_t) cb[o + b] << (8 * b);
        o += 8;
        sats += v;
        uint64_t sl = read_varint(cb, len, o);
        if (o > len || sl > len - o) break;
        bool yours = mine_len && sl == mine_len && memcmp(cb + o, mine, sl) == 0;
        if (yours) to_me += v;
        if (t.n_outputs < AF_SHOWN_OUTPUTS) {
            CoinbaseOut &co = t.outputs[t.n_outputs++];
            co.sats = v;
            co.yours = yours;
            payout::script_to_address(cb + o, sl, net, co.addr, sizeof(co.addr));
        }
        o += sl;
    }
    t.reward_btc = sats / 1e8;
    t.total_sats = sats;
    t.payout_sats = to_me;
    t.payout = !mine_len ? Payout::NotAddress : to_me ? Payout::PaysYou : Payout::NotYou;
    free(cb_heap);
    t.valid = true;
}

} // namespace work
