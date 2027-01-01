/*
 * MT6895 / MT6637 Wi-Fi W4: SOC7 legacy station engine, WPA2-PSK/CCMP
 * handshake and wire-format helpers.
 *
 * Protocol layouts follow the SOC7 (MT6637) gen4m legacy command/event ABI
 * already used by W3.  Crypto (SHA-1, HMAC-SHA1, PBKDF2, RFC3394 unwrap) is
 * implemented locally so the WDM driver imports only ntoskrnl.exe.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "mtkwifi_w4.h"

/* ------------------------------------------------------------------------- */
/* Freestanding helpers                                                       */
/* ------------------------------------------------------------------------- */
static void wf4_bzero(void *dst, uint32_t n)
{
    volatile uint8_t *p = (volatile uint8_t *)dst;
    while (n-- != 0u) *p++ = 0;
}

static void wf4_memset(void *dst, uint8_t v, uint32_t n)
{
    uint8_t *p = (uint8_t *)dst;
    while (n-- != 0u) *p++ = v;
}

static void __attribute__((noinline)) wf4_memcpy(void *dst, const void *src,
                                                  uint32_t n)
{
    volatile uint8_t *d = (volatile uint8_t *)dst;
    const volatile uint8_t *s = (const volatile uint8_t *)src;
    while (n-- != 0u) *d++ = *s++;
}

static int wf4_equal(const void *a, const void *b, uint32_t n)
{
    const uint8_t *p = (const uint8_t *)a;
    const uint8_t *q = (const uint8_t *)b;
    uint32_t bad = 0u;
    while (n-- != 0u) bad |= (uint32_t)(*p++ ^ *q++);
    return bad == 0u;
}

static int wf4_memcmp(const uint8_t *a, const uint8_t *b, uint32_t n)
{
    uint32_t i;
    for (i = 0u; i < n; ++i) {
        if (a[i] != b[i]) return (a[i] < b[i]) ? -1 : 1;
    }
    return 0;
}

static uint32_t wf4_le16(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
}

static uint32_t wf4_be16(const uint8_t *p)
{
    return ((uint32_t)p[0] << 8) | (uint32_t)p[1];
}

static void wf4_put16_le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void wf4_put16_be(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)((v >> 8) & 0xFFu);
    p[1] = (uint8_t)(v & 0xFFu);
}

static void wf4_put32_le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static int wf4_suite(const uint8_t *p, uint32_t type)
{
    return p[0] == 0u && p[1] == 0x0Fu && p[2] == 0xACu && p[3] == type;
}

int wf4_channel_band(uint32_t channel)
{
    if (channel >= 1u && channel <= 14u) return 1;
    if ((channel >= 36u && channel <= 48u && (channel & 3u) == 0u) ||
        (channel >= 149u && channel <= 165u &&
         ((channel - 149u) & 3u) == 0u)) {
        return 2;
    }
    return 0;
}

int wf4_rsn_check(const uint8_t *p, uint32_t n, int selected)
{
    uint32_t at, count, found, i;

    if (p == NULL || n < 20u || p[0] != 48u || (uint32_t)p[1] + 2u != n ||
        wf4_le16(p + 2u) != 1u || !wf4_suite(p + 4u, 4u)) {
        return -1;
    }
    at = 8u;
    count = wf4_le16(p + at);
    at += 2u;
    if (count == 0u || count > (n - at) / 4u ||
        (selected && count != 1u)) {
        return -1;
    }
    found = 0u;
    for (i = 0u; i < count; ++i, at += 4u) {
        found |= (uint32_t)wf4_suite(p + at, 4u);
    }
    if (found == 0u || n - at < 2u) return -1;
    count = wf4_le16(p + at);
    at += 2u;
    if (count == 0u || count > (n - at) / 4u ||
        (selected && count != 1u)) {
        return -1;
    }
    found = 0u;
    for (i = 0u; i < count; ++i, at += 4u) {
        found |= (uint32_t)wf4_suite(p + at, 2u);
    }
    if (found == 0u) return -1;
    if (at == n) return 0;
    if (n - at < 2u) return -1;
    if ((wf4_le16(p + at) & (1u << 6)) != 0u) return -1;
    at += 2u;
    if (at == n) return 0;
    if (n - at < 2u) return -1;
    count = wf4_le16(p + at);
    at += 2u;
    if (count > (n - at) / 16u || (selected && count != 0u)) return -1;
    at += count * 16u;
    return (at == n || n - at == 4u) ? 0 : -1;
}

/* ------------------------------------------------------------------------- */
/* SHA-1, HMAC-SHA1, WPA2 PBKDF2/PRF                                          */
/* ------------------------------------------------------------------------- */
typedef struct _WF4_SHA1 {
    uint32_t h[5];
    uint64_t total;
    uint8_t block[64];
    uint32_t used;
} WF4_SHA1;

static uint32_t wf4_rol32(uint32_t v, uint32_t n)
{
    return (v << n) | (v >> (32u - n));
}

static void wf4_sha1_block(WF4_SHA1 *c, const uint8_t *p)
{
    uint32_t w[80];
    uint32_t a, b, cc, d, e, f, k, temp;
    uint32_t i;

    for (i = 0u; i < 16u; ++i) {
        w[i] = ((uint32_t)p[i * 4u] << 24) |
               ((uint32_t)p[i * 4u + 1u] << 16) |
               ((uint32_t)p[i * 4u + 2u] << 8) |
               (uint32_t)p[i * 4u + 3u];
    }
    for (i = 16u; i < 80u; ++i) {
        w[i] = wf4_rol32(w[i - 3u] ^ w[i - 8u] ^ w[i - 14u] ^ w[i - 16u], 1u);
    }
    a = c->h[0];
    b = c->h[1];
    cc = c->h[2];
    d = c->h[3];
    e = c->h[4];
    for (i = 0u; i < 80u; ++i) {
        if (i < 20u) {
            f = (b & cc) | ((~b) & d);
            k = 0x5A827999u;
        } else if (i < 40u) {
            f = b ^ cc ^ d;
            k = 0x6ED9EBA1u;
        } else if (i < 60u) {
            f = (b & cc) | (b & d) | (cc & d);
            k = 0x8F1BBCDCu;
        } else {
            f = b ^ cc ^ d;
            k = 0xCA62C1D6u;
        }
        temp = wf4_rol32(a, 5u) + f + e + k + w[i];
        e = d;
        d = cc;
        cc = wf4_rol32(b, 30u);
        b = a;
        a = temp;
    }
    c->h[0] += a;
    c->h[1] += b;
    c->h[2] += cc;
    c->h[3] += d;
    c->h[4] += e;
}

static void wf4_sha1_init(WF4_SHA1 *c)
{
    c->h[0] = 0x67452301u;
    c->h[1] = 0xEFCDAB89u;
    c->h[2] = 0x98BADCFEu;
    c->h[3] = 0x10325476u;
    c->h[4] = 0xC3D2E1F0u;
    c->total = 0u;
    c->used = 0u;
    wf4_memset(c->block, 0u, sizeof(c->block));
}

static void wf4_sha1_update(WF4_SHA1 *c, const void *data, uint32_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    c->total += (uint64_t)len;
    while (len != 0u) {
        uint32_t take = 64u - c->used;
        if (take > len) take = len;
        wf4_memcpy(c->block + c->used, p, take);
        c->used += take;
        p += take;
        len -= take;
        if (c->used == 64u) {
            wf4_sha1_block(c, c->block);
            c->used = 0u;
        }
    }
}

static void wf4_sha1_final(WF4_SHA1 *c, uint8_t out[20])
{
    uint64_t bits = c->total * 8u;
    uint8_t pad = 0x80u;
    uint8_t zero = 0u;
    uint8_t lenb[8];
    uint32_t i;

    wf4_sha1_update(c, &pad, 1u);
    while (c->used != 56u) wf4_sha1_update(c, &zero, 1u);
    for (i = 0u; i < 8u; ++i) {
        lenb[7u - i] = (uint8_t)(bits >> (8u * i));
    }
    wf4_sha1_update(c, lenb, 8u);
    for (i = 0u; i < 5u; ++i) {
        out[i * 4u] = (uint8_t)(c->h[i] >> 24);
        out[i * 4u + 1u] = (uint8_t)(c->h[i] >> 16);
        out[i * 4u + 2u] = (uint8_t)(c->h[i] >> 8);
        out[i * 4u + 3u] = (uint8_t)c->h[i];
    }
    wf4_bzero(c, sizeof(*c));
}

void wf4_hmac_sha1(const void *key, uint32_t key_len,
                   const void *data, uint32_t data_len,
                   uint8_t out[20])
{
    uint8_t k[64];
    uint8_t pad[64];
    uint8_t inner[20];
    WF4_SHA1 h;
    uint32_t i;

    wf4_memset(k, 0u, sizeof(k));
    if (key_len > 64u) {
        wf4_sha1_init(&h);
        wf4_sha1_update(&h, key, key_len);
        wf4_sha1_final(&h, k);
    } else if (key_len != 0u) {
        wf4_memcpy(k, key, key_len);
    }
    for (i = 0u; i < 64u; ++i) pad[i] = (uint8_t)(k[i] ^ 0x36u);
    wf4_sha1_init(&h);
    wf4_sha1_update(&h, pad, 64u);
    wf4_sha1_update(&h, data, data_len);
    wf4_sha1_final(&h, inner);
    for (i = 0u; i < 64u; ++i) pad[i] = (uint8_t)(k[i] ^ 0x5Cu);
    wf4_sha1_init(&h);
    wf4_sha1_update(&h, pad, 64u);
    wf4_sha1_update(&h, inner, 20u);
    wf4_sha1_final(&h, out);
    wf4_bzero(k, sizeof(k));
    wf4_bzero(pad, sizeof(pad));
    wf4_bzero(inner, sizeof(inner));
}

static int wf4_hexval(uint8_t ch)
{
    if (ch >= '0' && ch <= '9') return (int)(ch - '0');
    if (ch >= 'a' && ch <= 'f') return (int)(ch - 'a') + 10;
    if (ch >= 'A' && ch <= 'F') return (int)(ch - 'A') + 10;
    return -1;
}

int wf4_derive_pmk(const uint8_t *psk, uint32_t psk_len,
                   const uint8_t *ssid, uint32_t ssid_len,
                   uint8_t pmk[32])
{
    uint8_t salt[WF4_SSID_MAX + 4u];
    uint8_t u[20];
    uint8_t t[20];
    uint32_t block, iter, i, at;
    int raw_hex = (psk_len == 64u);

    if (psk == NULL || ssid == NULL || pmk == NULL ||
        ssid_len == 0u || ssid_len > WF4_SSID_MAX || psk_len < 8u ||
        psk_len > 64u) {
        return -1;
    }
    if (raw_hex) {
        for (i = 0u; i < 64u; ++i) {
            if (wf4_hexval(psk[i]) < 0) return -1;
        }
        for (i = 0u; i < 32u; ++i) {
            int hi = wf4_hexval(psk[i * 2u]);
            int lo = wf4_hexval(psk[i * 2u + 1u]);
            pmk[i] = (uint8_t)((hi << 4) | lo);
        }
        return 0;
    }
    wf4_memcpy(salt, ssid, ssid_len);
    at = 0u;
    for (block = 1u; block <= 2u; ++block) {
        salt[ssid_len] = (uint8_t)(block >> 24);
        salt[ssid_len + 1u] = (uint8_t)(block >> 16);
        salt[ssid_len + 2u] = (uint8_t)(block >> 8);
        salt[ssid_len + 3u] = (uint8_t)block;
        wf4_hmac_sha1(psk, psk_len, salt, ssid_len + 4u, u);
        wf4_memcpy(t, u, 20u);
        for (iter = 1u; iter < 4096u; ++iter) {
            wf4_hmac_sha1(psk, psk_len, u, 20u, u);
            for (i = 0u; i < 20u; ++i) t[i] ^= u[i];
        }
        for (i = 0u; i < 20u && at < 32u; ++i) pmk[at++] = t[i];
    }
    wf4_bzero(salt, sizeof(salt));
    wf4_bzero(u, sizeof(u));
    wf4_bzero(t, sizeof(t));
    return 0;
}

void wf4_derive_ptk(const uint8_t pmk[32],
                    const uint8_t mac_a[6], const uint8_t mac_b[6],
                    const uint8_t anonce[32], const uint8_t snonce[32],
                    uint8_t ptk[64])
{
    static const char label[] = "Pairwise key expansion";
    uint8_t input[100];
    uint8_t digest[20];
    /* WPA2 PRF includes the label's terminating NUL byte (23 bytes). */
    uint32_t n = (uint32_t)sizeof(label);
    uint32_t at, i;
    int first;

    wf4_memcpy(input, label, n);
    first = wf4_memcmp(mac_a, mac_b, 6u) < 0;
    wf4_memcpy(input + n, first ? mac_a : mac_b, 6u);
    wf4_memcpy(input + n + 6u, first ? mac_b : mac_a, 6u);
    n += 12u;
    first = wf4_memcmp(anonce, snonce, 32u) < 0;
    wf4_memcpy(input + n, first ? anonce : snonce, 32u);
    wf4_memcpy(input + n + 32u, first ? snonce : anonce, 32u);
    n += 64u;
    for (i = 0u, at = 0u; at < 64u; ++i) {
        uint32_t take = 64u - at;
        input[n] = (uint8_t)i;
        wf4_hmac_sha1(pmk, 32u, input, n + 1u, digest);
        if (take > 20u) take = 20u;
        wf4_memcpy(ptk + at, digest, take);
        at += take;
    }
    wf4_bzero(input, sizeof(input));
    wf4_bzero(digest, sizeof(digest));
}

/* ------------------------------------------------------------------------- */
/* Minimal AES-128 decrypt + RFC3394 key unwrap                               */
/* ------------------------------------------------------------------------- */
static uint8_t wf4_gf_mul(uint8_t a, uint8_t b)
{
    uint8_t p = 0u;
    uint32_t i;
    for (i = 0u; i < 8u; ++i) {
        if ((b & 1u) != 0u) p ^= a;
        if ((a & 0x80u) != 0u) a = (uint8_t)((a << 1) ^ 0x1Bu);
        else a = (uint8_t)(a << 1);
        b >>= 1;
    }
    return p;
}

static const uint8_t g_wf4_aes_sbox[256] = {
    0x63, 0x7C, 0x77, 0x7B, 0xF2, 0x6B, 0x6F, 0xC5, 0x30, 0x01, 0x67, 0x2B, 0xFE, 0xD7, 0xAB, 0x76,
    0xCA, 0x82, 0xC9, 0x7D, 0xFA, 0x59, 0x47, 0xF0, 0xAD, 0xD4, 0xA2, 0xAF, 0x9C, 0xA4, 0x72, 0xC0,
    0xB7, 0xFD, 0x93, 0x26, 0x36, 0x3F, 0xF7, 0xCC, 0x34, 0xA5, 0xE5, 0xF1, 0x71, 0xD8, 0x31, 0x15,
    0x04, 0xC7, 0x23, 0xC3, 0x18, 0x96, 0x05, 0x9A, 0x07, 0x12, 0x80, 0xE2, 0xEB, 0x27, 0xB2, 0x75,
    0x09, 0x83, 0x2C, 0x1A, 0x1B, 0x6E, 0x5A, 0xA0, 0x52, 0x3B, 0xD6, 0xB3, 0x29, 0xE3, 0x2F, 0x84,
    0x53, 0xD1, 0x00, 0xED, 0x20, 0xFC, 0xB1, 0x5B, 0x6A, 0xCB, 0xBE, 0x39, 0x4A, 0x4C, 0x58, 0xCF,
    0xD0, 0xEF, 0xAA, 0xFB, 0x43, 0x4D, 0x33, 0x85, 0x45, 0xF9, 0x02, 0x7F, 0x50, 0x3C, 0x9F, 0xA8,
    0x51, 0xA3, 0x40, 0x8F, 0x92, 0x9D, 0x38, 0xF5, 0xBC, 0xB6, 0xDA, 0x21, 0x10, 0xFF, 0xF3, 0xD2,
    0xCD, 0x0C, 0x13, 0xEC, 0x5F, 0x97, 0x44, 0x17, 0xC4, 0xA7, 0x7E, 0x3D, 0x64, 0x5D, 0x19, 0x73,
    0x60, 0x81, 0x4F, 0xDC, 0x22, 0x2A, 0x90, 0x88, 0x46, 0xEE, 0xB8, 0x14, 0xDE, 0x5E, 0x0B, 0xDB,
    0xE0, 0x32, 0x3A, 0x0A, 0x49, 0x06, 0x24, 0x5C, 0xC2, 0xD3, 0xAC, 0x62, 0x91, 0x95, 0xE4, 0x79,
    0xE7, 0xC8, 0x37, 0x6D, 0x8D, 0xD5, 0x4E, 0xA9, 0x6C, 0x56, 0xF4, 0xEA, 0x65, 0x7A, 0xAE, 0x08,
    0xBA, 0x78, 0x25, 0x2E, 0x1C, 0xA6, 0xB4, 0xC6, 0xE8, 0xDD, 0x74, 0x1F, 0x4B, 0xBD, 0x8B, 0x8A,
    0x70, 0x3E, 0xB5, 0x66, 0x48, 0x03, 0xF6, 0x0E, 0x61, 0x35, 0x57, 0xB9, 0x86, 0xC1, 0x1D, 0x9E,
    0xE1, 0xF8, 0x98, 0x11, 0x69, 0xD9, 0x8E, 0x94, 0x9B, 0x1E, 0x87, 0xE9, 0xCE, 0x55, 0x28, 0xDF,
    0x8C, 0xA1, 0x89, 0x0D, 0xBF, 0xE6, 0x42, 0x68, 0x41, 0x99, 0x2D, 0x0F, 0xB0, 0x54, 0xBB, 0x16
};

static const uint8_t g_wf4_aes_inv_sbox[256] = {
    0x52, 0x09, 0x6A, 0xD5, 0x30, 0x36, 0xA5, 0x38, 0xBF, 0x40, 0xA3, 0x9E, 0x81, 0xF3, 0xD7, 0xFB,
    0x7C, 0xE3, 0x39, 0x82, 0x9B, 0x2F, 0xFF, 0x87, 0x34, 0x8E, 0x43, 0x44, 0xC4, 0xDE, 0xE9, 0xCB,
    0x54, 0x7B, 0x94, 0x32, 0xA6, 0xC2, 0x23, 0x3D, 0xEE, 0x4C, 0x95, 0x0B, 0x42, 0xFA, 0xC3, 0x4E,
    0x08, 0x2E, 0xA1, 0x66, 0x28, 0xD9, 0x24, 0xB2, 0x76, 0x5B, 0xA2, 0x49, 0x6D, 0x8B, 0xD1, 0x25,
    0x72, 0xF8, 0xF6, 0x64, 0x86, 0x68, 0x98, 0x16, 0xD4, 0xA4, 0x5C, 0xCC, 0x5D, 0x65, 0xB6, 0x92,
    0x6C, 0x70, 0x48, 0x50, 0xFD, 0xED, 0xB9, 0xDA, 0x5E, 0x15, 0x46, 0x57, 0xA7, 0x8D, 0x9D, 0x84,
    0x90, 0xD8, 0xAB, 0x00, 0x8C, 0xBC, 0xD3, 0x0A, 0xF7, 0xE4, 0x58, 0x05, 0xB8, 0xB3, 0x45, 0x06,
    0xD0, 0x2C, 0x1E, 0x8F, 0xCA, 0x3F, 0x0F, 0x02, 0xC1, 0xAF, 0xBD, 0x03, 0x01, 0x13, 0x8A, 0x6B,
    0x3A, 0x91, 0x11, 0x41, 0x4F, 0x67, 0xDC, 0xEA, 0x97, 0xF2, 0xCF, 0xCE, 0xF0, 0xB4, 0xE6, 0x73,
    0x96, 0xAC, 0x74, 0x22, 0xE7, 0xAD, 0x35, 0x85, 0xE2, 0xF9, 0x37, 0xE8, 0x1C, 0x75, 0xDF, 0x6E,
    0x47, 0xF1, 0x1A, 0x71, 0x1D, 0x29, 0xC5, 0x89, 0x6F, 0xB7, 0x62, 0x0E, 0xAA, 0x18, 0xBE, 0x1B,
    0xFC, 0x56, 0x3E, 0x4B, 0xC6, 0xD2, 0x79, 0x20, 0x9A, 0xDB, 0xC0, 0xFE, 0x78, 0xCD, 0x5A, 0xF4,
    0x1F, 0xDD, 0xA8, 0x33, 0x88, 0x07, 0xC7, 0x31, 0xB1, 0x12, 0x10, 0x59, 0x27, 0x80, 0xEC, 0x5F,
    0x60, 0x51, 0x7F, 0xA9, 0x19, 0xB5, 0x4A, 0x0D, 0x2D, 0xE5, 0x7A, 0x9F, 0x93, 0xC9, 0x9C, 0xEF,
    0xA0, 0xE0, 0x3B, 0x4D, 0xAE, 0x2A, 0xF5, 0xB0, 0xC8, 0xEB, 0xBB, 0x3C, 0x83, 0x53, 0x99, 0x61,
    0x17, 0x2B, 0x04, 0x7E, 0xBA, 0x77, 0xD6, 0x26, 0xE1, 0x69, 0x14, 0x63, 0x55, 0x21, 0x0C, 0x7D
};

static uint8_t wf4_aes_sbox(uint8_t x)
{
    return g_wf4_aes_sbox[x];
}

static uint8_t wf4_aes_inv_sbox(uint8_t x)
{
    return g_wf4_aes_inv_sbox[x];
}

static void wf4_aes_key_expand(const uint8_t key[16], uint8_t rk[176])
{
    uint8_t rc = 1u;
    uint32_t i;
    wf4_memcpy(rk, key, 16u);
    for (i = 16u; i < 176u; i += 4u) {
        uint8_t t[4];
        uint32_t j;
        if ((i & 15u) == 0u) {
            t[0] = (uint8_t)(wf4_aes_sbox(rk[i - 3u]) ^ rc);
            t[1] = wf4_aes_sbox(rk[i - 2u]);
            t[2] = wf4_aes_sbox(rk[i - 1u]);
            t[3] = wf4_aes_sbox(rk[i - 4u]);
            rc = wf4_gf_mul(rc, 2u);
        } else {
            t[0] = rk[i - 4u];
            t[1] = rk[i - 3u];
            t[2] = rk[i - 2u];
            t[3] = rk[i - 1u];
        }
        for (j = 0u; j < 4u; ++j) {
            rk[i + j] = (uint8_t)(rk[i - 16u + j] ^ t[j]);
        }
    }
}

static void wf4_aes_inv_shift_rows(uint8_t s[16])
{
    uint8_t t[16];
    uint32_t c, r;
    for (c = 0u; c < 4u; ++c) {
        for (r = 0u; r < 4u; ++r) {
            t[4u * c + r] = s[4u * ((c + 4u - r) & 3u) + r];
        }
    }
    wf4_memcpy(s, t, 16u);
}

static void wf4_aes_inv_mix_columns(uint8_t s[16])
{
    uint32_t c;
    for (c = 0u; c < 4u; ++c) {
        uint8_t a0 = s[4u * c];
        uint8_t a1 = s[4u * c + 1u];
        uint8_t a2 = s[4u * c + 2u];
        uint8_t a3 = s[4u * c + 3u];
        s[4u * c]      = (uint8_t)(wf4_gf_mul(a0, 0x0Eu) ^
                                   wf4_gf_mul(a1, 0x0Bu) ^
                                   wf4_gf_mul(a2, 0x0Du) ^
                                   wf4_gf_mul(a3, 0x09u));
        s[4u * c + 1u] = (uint8_t)(wf4_gf_mul(a0, 0x09u) ^
                                   wf4_gf_mul(a1, 0x0Eu) ^
                                   wf4_gf_mul(a2, 0x0Bu) ^
                                   wf4_gf_mul(a3, 0x0Du));
        s[4u * c + 2u] = (uint8_t)(wf4_gf_mul(a0, 0x0Du) ^
                                   wf4_gf_mul(a1, 0x09u) ^
                                   wf4_gf_mul(a2, 0x0Eu) ^
                                   wf4_gf_mul(a3, 0x0Bu));
        s[4u * c + 3u] = (uint8_t)(wf4_gf_mul(a0, 0x0Bu) ^
                                   wf4_gf_mul(a1, 0x0Du) ^
                                   wf4_gf_mul(a2, 0x09u) ^
                                   wf4_gf_mul(a3, 0x0Eu));
    }
}

static void wf4_aes_decrypt_block(const uint8_t rk[176],
                                  const uint8_t in[16], uint8_t out[16])
{
    uint8_t s[16];
    uint32_t round, i;

    wf4_memcpy(s, in, 16u);
    for (i = 0u; i < 16u; ++i) s[i] ^= rk[160u + i];
    for (round = 9u; round >= 1u; --round) {
        wf4_aes_inv_shift_rows(s);
        for (i = 0u; i < 16u; ++i) s[i] = wf4_aes_inv_sbox(s[i]);
        for (i = 0u; i < 16u; ++i) s[i] ^= rk[round * 16u + i];
        wf4_aes_inv_mix_columns(s);
    }
    wf4_aes_inv_shift_rows(s);
    for (i = 0u; i < 16u; ++i) s[i] = wf4_aes_inv_sbox(s[i]);
    for (i = 0u; i < 16u; ++i) s[i] ^= rk[i];
    wf4_memcpy(out, s, 16u);
    wf4_bzero(s, sizeof(s));
}

int wf4_aes_unwrap(const uint8_t key[16], const uint8_t *input,
                   uint32_t bytes, uint8_t *output, uint32_t *used)
{
    uint8_t r[512];
    uint8_t a[8];
    uint8_t rk[176];
    uint8_t block[16];
    uint8_t plain[16];
    uint32_t n, i, j, k;
    int bad = 0;

    if (key == NULL || input == NULL || output == NULL || used == NULL ||
        bytes < 24u || bytes > 512u || (bytes & 7u) != 0u ||
        *used < bytes - 8u) {
        return -1;
    }
    n = bytes / 8u - 1u;
    wf4_memcpy(a, input, 8u);
    wf4_memcpy(r, input + 8u, bytes - 8u);
    wf4_aes_key_expand(key, rk);
    for (j = 5u + 1u; j > 0u; --j) {
        uint32_t jj = j - 1u;
        for (i = n; i > 0u; --i) {
            uint64_t t = (uint64_t)n * (uint64_t)jj + (uint64_t)i;
            wf4_memcpy(block, a, 8u);
            for (k = 0u; k < 8u; ++k) {
                block[7u - k] ^= (uint8_t)(t >> (8u * k));
            }
            wf4_memcpy(block + 8u, r + (i - 1u) * 8u, 8u);
            wf4_aes_decrypt_block(rk, block, plain);
            wf4_memcpy(a, plain, 8u);
            wf4_memcpy(r + (i - 1u) * 8u, plain + 8u, 8u);
        }
    }
    for (i = 0u; i < 8u; ++i) bad |= (int)(a[i] ^ 0xA6u);
    if (!bad) {
        wf4_memcpy(output, r, bytes - 8u);
        *used = bytes - 8u;
    } else {
        *used = 0u;
    }
    wf4_bzero(r, sizeof(r));
    wf4_bzero(a, sizeof(a));
    wf4_bzero(rk, sizeof(rk));
    wf4_bzero(block, sizeof(block));
    wf4_bzero(plain, sizeof(plain));
    return bad ? -1 : 0;
}

/* ------------------------------------------------------------------------- */
/* Wire builders                                                              */
/* ------------------------------------------------------------------------- */
int wf4_build_command(const WF4_STATION *s, uint32_t cmd, uint32_t seq,
                      uint8_t *out, uint32_t capacity, uint32_t *used)
{
    uint8_t *q;
    uint32_t band, n = 0u, cid = 0u;
    uint32_t op, basic, idle, pair;

    if (s == NULL || out == NULL || used == NULL || seq > 255u ||
        capacity < 272u || s->join.ssid_len > WF4_SSID_MAX) {
        return -1;
    }
    band = (uint32_t)wf4_channel_band(s->ap.channel);
    if (band == 0u) return -1;
    op = (band == 2u) ? 0x0FF0u : 0x0FFFu;
    basic = (band == 2u) ? 0x0150u : 0x000Fu;

    if (cmd == WF4_CMD_BSS || cmd == WF4_CMD_CONNECTED ||
        cmd == WF4_CMD_PORT_OPEN || cmd == WF4_CMD_BSS_IDLE) {
        cid = 0x12u;
        n = 116u;
        idle = (cmd == WF4_CMD_BSS_IDLE) ? 1u : 0u;
        q = out + 64u;
        wf4_memset(q, 0u, n);
        q[1] = (cmd == WF4_CMD_CONNECTED ||
                cmd == WF4_CMD_PORT_OPEN) ? 0u : 1u;
        if (idle == 0u) {
            q[3] = (uint8_t)s->join.ssid_len;
            wf4_memcpy(q + 4u, s->join.ssid, s->join.ssid_len);
            wf4_memcpy(q + 36u, s->ap.bssid, 6u);
        }
        q[42] = 1u;
        wf4_put16_le(q + 44u, op);
        wf4_put16_le(q + 46u, basic);
        q[48] = idle ? 255u : 0u;
        wf4_put16_le(q + 50u, (band == 2u) ? 0x4Bu : 0u);
        q[52] = (band == 2u) ? 3u : 1u;
        q[53] = (idle == 0u && s->join.auth_upper != 0u) ? 7u : 0u;
        q[54] = (idle == 0u && s->join.auth_upper != 0u) ?
                ((cmd == WF4_CMD_PORT_OPEN ||
                  cmd == WF4_CMD_CONNECTED) ? 6u : 7u) : 1u;
        q[55] = (band == 2u) ? 0x18u : 0x13u;
        q[58] = WF4_WLAN_BMC;
        q[69] = (uint8_t)band;
        q[70] = (uint8_t)s->ap.channel;
        q[81] = 1u;
        q[87] = q[88] = q[93] = 1u;
        q[90] = 255u;
    } else if (cmd == WF4_CMD_PEER || cmd == WF4_CMD_PEER_AUTH ||
               cmd == WF4_CMD_PEER_ASSOC) {
        cid = 0x13u;
        n = 208u;
        q = out + 64u;
        wf4_memset(q, 0u, n);
        q[1] = 0x41u;
        wf4_memcpy(q + 2u, s->ap.bssid, 6u);
        wf4_put16_le(q + 8u, s->status.aid);
        wf4_put16_le(q + 10u, 10u);
        q[13] = (band == 2u) ? 0x18u : 0x13u;
        wf4_put16_le(q + 14u, op);
        wf4_put16_le(q + 16u, basic);
        q[18] = 1u;
        q[20] = (cmd == WF4_CMD_PEER_ASSOC) ? 2u :
                (cmd == WF4_CMD_PEER_AUTH) ? 1u : 0u;
        q[21] = q[24] = 255u;
        q[54] = WF4_WLAN_AP;
        q[55] = 255u;
        wf4_put16_le(q + 74u, (band == 2u) ? 0x4Bu : 0u);
        wf4_put16_le(q + 96u, 65535u);
    } else if (cmd == WF4_CMD_CH_REQUEST || cmd == WF4_CMD_CH_RELEASE) {
        cid = 0x1Cu;
        n = 24u;
        q = out + 64u;
        wf4_memset(q, 0u, n);
        q[1] = (uint8_t)s->token;
        q[2] = (cmd == WF4_CMD_CH_RELEASE) ? 1u : 0u;
        q[3] = (uint8_t)s->ap.channel;
        q[5] = (uint8_t)band;
        q[10] = 255u;
        wf4_put32_le(q + 12u, 4000u);
    } else if (cmd == WF4_CMD_PAIRWISE_KEY || cmd == WF4_CMD_GROUP_KEY) {
        cid = 7u;
        n = 64u;
        pair = (cmd == WF4_CMD_PAIRWISE_KEY) ? 1u : 0u;
        q = out + 64u;
        wf4_memset(q, 0u, n);
        q[0] = 1u;
        q[1] = q[2] = (uint8_t)pair;
        wf4_memcpy(q + 4u, s->ap.bssid, 6u);
        q[11] = 4u;
        q[12] = pair ? 0u : (uint8_t)s->gtk_index;
        q[13] = 16u;
        q[14] = pair ? WF4_WLAN_AP : WF4_WLAN_BMC;
        wf4_memcpy(q + 16u, pair ? s->ptk + 32u : s->gtk, 16u);
        if (pair == 0u) wf4_memcpy(q + 48u, s->rsc, 8u);
    } else if (cmd == WF4_CMD_PEER_REMOVE) {
        cid = 0x14u;
        n = 4u;
        q = out + 64u;
        wf4_memset(q, 0u, n);
    } else {
        return -1;
    }

    wf4_memset(out, 0u, 64u);
    wf4_put32_le(out, (64u + n) | (2u << 23));
    wf4_put32_le(out + 4u, 1u << 16);
    wf4_put16_le(out + 32u, 32u + n);
    wf4_put16_le(out + 34u, 0x8000u);
    out[36] = (uint8_t)cid;
    out[37] = 0xA0u;
    out[38] = 1u;
    out[39] = (uint8_t)seq;
    out[42] = 0u;
    *used = 64u + n;
    return 0;
}

int wf4_build_management(const uint8_t *frame, uint32_t bytes,
                         uint32_t band, uint8_t *out, uint32_t capacity,
                         uint32_t *used)
{
    uint32_t n, type, sub, pid;

    if (frame == NULL || out == NULL || used == NULL || bytes < 24u ||
        bytes > WF4_FRAME_MAX || (band != 1u && band != 2u)) {
        return -1;
    }
    n = (32u + bytes + 3u) & ~3u;
    if (capacity < n) return -1;
    wf4_memset(out, 0u, n);
    type = (uint32_t)(frame[0] >> 2) & 3u;
    sub = (uint32_t)(frame[0] >> 4);
    pid = 32u + ((wf4_le16(frame + 22u) >> 4) % 96u);
    wf4_put32_le(out, (32u + bytes) | (16u << 16) | (2u << 23));
    wf4_put32_le(out + 4u, WF4_WLAN_AP | (1u << 10) | (12u << 11) |
                            (2u << 16) | (1u << 31));
    wf4_put32_le(out + 8u, sub | (type << 4) | (32u << 16) | (1u << 31));
    wf4_put32_le(out + 12u, (7u << 11) | (1u << 28));
    wf4_put32_le(out + 20u, pid | (1u << 9));
    wf4_put32_le(out + 24u, ((band == 2u) ? 0x4Bu : 0u) << 16);
    wf4_put32_le(out + 28u, (sub << 16) | (type << 20));
    wf4_memcpy(out + 32u, frame, bytes);
    *used = n;
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Station engine                                                             */
/* ------------------------------------------------------------------------- */
static void wf4_notify(WF4_STATION *s)
{
    if (s->io.notify != NULL) s->io.notify(s->io.context, s, &s->status);
}

static void wf4_header(WF4_STATION *s, uint8_t *p, uint32_t type)
{
    wf4_memset(p, 0u, 24u);
    p[0] = (uint8_t)type;
    wf4_memcpy(p + 4u, s->ap.bssid, 6u);
    wf4_memcpy(p + 10u, s->mac, 6u);
    wf4_memcpy(p + 16u, s->ap.bssid, 6u);
    wf4_put16_le(p + 22u, (s->status.tx & 4095u) << 4);
}

void wf4_station_clear_secrets(WF4_STATION *s)
{
    if (s == NULL) return;
    wf4_bzero(s->join.pmk, sizeof(s->join.pmk));
    wf4_bzero(s->snonce, sizeof(s->snonce));
    wf4_bzero(s->anonce, sizeof(s->anonce));
    wf4_bzero(s->ptk, sizeof(s->ptk));
    wf4_bzero(s->gtk, sizeof(s->gtk));
    wf4_bzero(s->rsc, sizeof(s->rsc));
    wf4_bzero(s->replay, sizeof(s->replay));
    wf4_bzero(s->last_m3, sizeof(s->last_m3));
    wf4_bzero(s->saved, sizeof(s->saved));
    s->saved_bytes = 0u;
    s->keys_installed = 0u;
    s->handshake = 0u;
    s->host_pair_key = 0u;
    s->host_group_key = 0u;
    s->host_keys_committed = 0u;
}

static int wf4_disconnect_finish(WF4_STATION *s, int error)
{
    int retain;
    if (s == NULL || s->io.command == NULL) return -1;
    retain = s->status.result > 1u &&
             (s->status.phase == WF4_PHASE_FAILED ||
              s->status.phase == WF4_PHASE_DOWN);
    if (error != 0) {
        s->status.failed_phase = s->status.phase;
        s->status.failed_command = s->pending;
    }
    if (s->status.phase != WF4_PHASE_DOWN &&
        s->status.phase != WF4_PHASE_FAILED) {
        s->io.command(s->io.context, s, WF4_CMD_CH_RELEASE,
                      ++s->sequence & 255u);
        s->io.command(s->io.context, s, WF4_CMD_PEER_REMOVE,
                      ++s->sequence & 255u);
        s->io.command(s->io.context, s, WF4_CMD_BSS_IDLE,
                      ++s->sequence & 255u);
    }
    s->pending = 0u;
    s->deadline = 0u;
    s->status.phase = error ? WF4_PHASE_FAILED : WF4_PHASE_DOWN;
    if (error != 0 || !retain) s->status.error = error;
    if (!error && !retain) s->status.result = 0u;
    else if (s->status.result == 0u) s->status.result = 2u;
    wf4_station_clear_secrets(s);
    wf4_notify(s);
    return error;
}

void wf4_station_disconnect_reason(WF4_STATION *s, int error,
                                    uint32_t reason)
{
    uint8_t p[26];
    if (s == NULL || s->io.command == NULL) return;
    if (!error && s->status.phase == WF4_PHASE_DISCONNECTING) return;
    if (!error && s->status.phase >= WF4_PHASE_ASSOC &&
        s->status.phase <= WF4_PHASE_RUN) {
        wf4_header(s, p, 0xC0u);
        wf4_put16_le(p + 24u, reason & 0xFFFFu);
        s->disconnect_reason = reason;
        s->status.voluntary = 1u;
        s->status.phase = WF4_PHASE_DISCONNECTING;
        s->pending = 0u;
        s->deadline = s->now + 200000u;
        wf4_notify(s);
        (void)s->io.transmit(s->io.context, p, sizeof(p), 1, 0);
        return;
    }
    (void)wf4_disconnect_finish(s, error);
}

void wf4_station_disconnect(WF4_STATION *s, int error)
{
    wf4_station_disconnect_reason(s, error, 3u);
}

static int wf4_fail(WF4_STATION *s, int error, uint32_t result)
{
    s->status.result = result;
    wf4_station_disconnect(s, error);
    return error;
}

static int wf4_command(WF4_STATION *s, uint32_t cmd)
{
    int e;
    s->pending = cmd + 1u;
    s->sequence = (s->sequence + 1u) & 255u;
    s->deadline = s->now + 3000000u;
    if (s->io.command == NULL) return wf4_fail(s, -1, 2u);
    e = s->io.command(s->io.context, s, cmd, s->sequence);
    if (e != 0) return wf4_fail(s, e, 2u);
    return 0;
}

static int wf4_transmit(WF4_STATION *s, const void *p, uint32_t bytes,
                        int management, int protect, int save)
{
    int e;
    if (management && bytes >= 24u) {
        s->status.tx_pid = 32u +
            ((wf4_le16((const uint8_t *)p + 22u) >> 4) % 96u);
    }
    if (s->io.transmit == NULL) return wf4_fail(s, -1, 2u);
    e = s->io.transmit(s->io.context, p, bytes, management, protect);
    if (e == -16 && !management && s->status.phase == WF4_PHASE_RUN) {
        return e;
    }
    if (e != 0) return wf4_fail(s, e, 2u);
    s->status.tx++;
    if (!management) s->status.data_tx++;
    if (save) {
        if (bytes > sizeof(s->saved)) return wf4_fail(s, -1, 2u);
        wf4_memcpy(s->saved, p, bytes);
        s->saved_bytes = bytes;
        s->saved_management = management ? 1u : 0u;
        s->retries = 0u;
    }
    return 0;
}

static int wf4_auth(WF4_STATION *s)
{
    uint8_t p[30];
    wf4_memset(p, 0u, sizeof(p));
    wf4_header(s, p, 0xB0u);
    wf4_put16_le(p + 26u, 1u);
    s->status.phase = WF4_PHASE_AUTH;
    s->deadline = s->now + 1000000u;
    wf4_notify(s);
    return wf4_transmit(s, p, sizeof(p), 1, 0, 1);
}

static int wf4_associate(WF4_STATION *s)
{
    uint8_t p[512];
    uint32_t n = 28u, at;

    wf4_memset(p, 0u, sizeof(p));
    wf4_header(s, p, 0u);
    wf4_put16_le(p + 24u,
                 1u | (uint32_t)(s->ap.capability & (0x10u | 0x20u | 0x400u)));
    wf4_put16_le(p + 26u, 10u);
    p[n++] = 0u;
    p[n++] = (uint8_t)s->join.ssid_len;
    wf4_memcpy(p + n, s->join.ssid, s->join.ssid_len);
    n += s->join.ssid_len;
    for (at = 0u; at + 2u <= s->ap.ie_len;) {
        uint32_t id = s->ap.ies[at];
        uint32_t bytes = s->ap.ies[at + 1u];
        if (bytes > s->ap.ie_len - at - 2u) {
            return wf4_fail(s, -4, 14u);
        }
        if (id == 1u || id == 50u) {
            if (bytes > 16u || n + bytes + 2u > sizeof(p)) {
                return wf4_fail(s, -4, 11u);
            }
            wf4_memcpy(p + n, s->ap.ies + at, bytes + 2u);
            n += bytes + 2u;
        }
        at += bytes + 2u;
    }
    if (n + s->join.rsn_len > sizeof(p)) return wf4_fail(s, -1, 14u);
    wf4_memcpy(p + n, s->join.rsn, s->join.rsn_len);
    n += s->join.rsn_len;
    {
        uint32_t blen = (n > 24u) ? (n - 24u) : 0u;
        if (blen > sizeof(s->assoc_req)) blen = sizeof(s->assoc_req);
        s->assoc_req_len = blen;
        if (blen != 0u) wf4_memcpy(s->assoc_req, p + 24u, blen);
    }
    s->assoc_rsp_len = 0u;
    s->assoc_status_code = 0u;
    s->status.phase = WF4_PHASE_ASSOC;
    s->deadline = s->now + 1000000u;
    wf4_notify(s);
    return wf4_transmit(s, p, n, 1, 0, 1);
}

static int wf4_connected(WF4_STATION *s)
{
    if (s->join.auth_upper != 0u) {
        s->status.phase = WF4_PHASE_KEYS;
        s->handshake = 1u;
        s->deadline = s->now +
            (s->join.host_supplicant != 0u ? 15000000u : 10000000u);
        wf4_notify(s);
        return 0;
    }
    return wf4_command(s, WF4_CMD_PORT_OPEN);
}

static int wf4_run(WF4_STATION *s)
{
    s->pending = 0u;
    s->deadline = 0u;
    s->status.phase = WF4_PHASE_RUN;
    s->status.result = 1u;
    s->status.error = 0;
    if (s->io.command != NULL) {
        /* Fire-and-forget channel release matches the vendor CNM abort. */
        (void)s->io.command(s->io.context, s, WF4_CMD_CH_RELEASE,
                            ++s->sequence & 255u);
    }
    wf4_bzero(s->join.pmk, sizeof(s->join.pmk));
    s->join.pmk_len = 0u;
    wf4_notify(s);
    return 0;
}

int wf4_station_begin_soc7(WF4_STATION *s, const WF4_IO *io,
                           const uint8_t mac[6], const WF4_JOIN *j,
                           const WF4_BSS *ap, uint64_t now_us)
{
    uint32_t at, found = 0u, token, seq;

    if (s == NULL || io == NULL || io->command == NULL ||
        io->transmit == NULL || io->random == NULL || mac == NULL ||
        j == NULL || ap == NULL) {
        return -1;
    }
    if (s->io.command != NULL &&
        s->status.phase == WF4_PHASE_DISCONNECTING) {
        return -16;
    }
    if (j->ssid_len == 0u || j->ssid_len > WF4_SSID_MAX ||
        j->rsn_len > WF4_RSN_MAX || ap->ie_len > WF4_IE_MAX ||
        wf4_channel_band(ap->channel) == 0u ||
        (ap->bssid[0] & 1u) != 0u || ap->ssid_len != j->ssid_len ||
        !wf4_equal(ap->ssid, j->ssid, j->ssid_len) ||
        (ap->capability & 1u) == 0u) {
        return -4;
    }
    if (j->auth_upper != 0u && j->auth_upper != 8u) return -4;
    if (((ap->capability & 0x10u) != 0u) != (j->auth_upper != 0u)) {
        return -4;
    }
    if (j->auth_upper != 0u) {
        if ((j->host_supplicant == 0u && j->pmk_len != 32u) ||
            (j->host_supplicant != 0u &&
             !(j->pmk_len == 0u || j->pmk_len == 32u)) ||
            wf4_rsn_check(j->rsn, j->rsn_len, 1) != 0) {
            return -4;
        }
        for (at = 0u; at + 2u <= ap->ie_len;) {
            uint32_t n = (uint32_t)ap->ies[at + 1u] + 2u;
            if (n > ap->ie_len - at) return -4;
            if (ap->ies[at] == 48u) {
                if (found++ != 0u ||
                    wf4_rsn_check(ap->ies + at, n, 0) != 0) {
                    return -4;
                }
            }
            at += n;
        }
        if (found == 0u) return -4;
    }

    token = (s->token + 1u) & 255u;
    if (s->io.command != NULL) {
        if (s->status.phase >= WF4_PHASE_ASSOC &&
            s->status.phase <= WF4_PHASE_RUN) {
            return -16;
        }
        wf4_station_disconnect(s, 0);
    }
    seq = s->sequence;
    wf4_memset(s, 0u, sizeof(*s));
    wf4_memcpy(&s->io, io, (uint32_t)sizeof(s->io));
    wf4_memcpy(&s->join, j, (uint32_t)sizeof(s->join));
    wf4_memcpy(&s->ap, ap, (uint32_t)sizeof(s->ap));
    s->sequence = seq;
    s->token = token;
    s->now = now_us;
    wf4_memcpy(s->mac, mac, 6u);
    s->status.phase = WF4_PHASE_CONFIG;
    s->status.channel = ap->channel;
    s->status.rssi = ap->rssi;
    s->status.ssid_len = j->ssid_len;
    wf4_memcpy(s->status.ssid, j->ssid, j->ssid_len);
    wf4_memcpy(s->status.bssid, ap->bssid, 6u);
    s->status.auth_upper = j->auth_upper;
    s->status.wlan_ap = WF4_WLAN_AP;
    s->status.wlan_bmc = WF4_WLAN_BMC;
    wf4_notify(s);
    return wf4_command(s, WF4_CMD_BSS);
}

static int wf4_key_reply(WF4_STATION *s, uint32_t info,
                         const uint8_t *replay, const uint8_t *nonce,
                         const void *data, uint32_t n)
{
    uint8_t frame[512];
    uint8_t digest[20];
    uint8_t *p;
    uint32_t bytes = 14u + 99u + n;
    int e;

    if (bytes > sizeof(frame)) return wf4_fail(s, -4, 14u);
    wf4_memset(frame, 0u, sizeof(frame));
    wf4_memcpy(frame, s->ap.bssid, 6u);
    wf4_memcpy(frame + 6u, s->mac, 6u);
    wf4_put16_be(frame + 12u, 0x888Eu);
    p = frame + 14u;
    p[0] = 2u;
    p[1] = 3u;
    wf4_put16_be(p + 2u, 95u + n);
    p[4] = 2u;
    wf4_put16_be(p + 5u, info);
    wf4_put16_be(p + 7u, 16u);
    wf4_memcpy(p + 9u, replay, 8u);
    if (nonce != NULL) wf4_memcpy(p + 17u, nonce, 32u);
    wf4_put16_be(p + 97u, n);
    if (n != 0u) wf4_memcpy(p + 99u, data, n);
    wf4_hmac_sha1(s->ptk, 16u, p, 99u + n, digest);
    wf4_memcpy(p + 81u, digest, 16u);
    e = wf4_transmit(s, frame, bytes, 0, 0, 1);
    if (e == 0) s->m2_tx++;
    wf4_bzero(frame, sizeof(frame));
    wf4_bzero(digest, sizeof(digest));
    if (e == 0) wf4_notify(s);
    return e;
}

static int wf4_eapol(WF4_STATION *s, const uint8_t *p, uint32_t n)
{
    uint32_t info;

    if (s->join.auth_upper == 0u || n < 99u || n > 611u ||
        p[1] != 3u || (p[0] != 1u && p[0] != 2u) || p[4] != 2u ||
        wf4_be16(p + 2u) != n - 4u || wf4_be16(p + 97u) != n - 99u ||
        wf4_be16(p + 7u) != 16u) {
        return -4;
    }
    info = wf4_be16(p + 5u);
    if (info == 0x008Au && s->status.phase == WF4_PHASE_KEYS) {
        int e;
        if (s->handshake == 2u &&
            wf4_equal(s->anonce, p + 17u, 32u) &&
            wf4_equal(s->replay, p + 9u, 8u)) {
            return wf4_transmit(s, s->saved, s->saved_bytes, 0, 0, 0);
        }
        if (s->handshake != 1u || wf4_be16(p + 97u) != 0u) return -4;
        if (s->io.random(s->io.context, s->snonce, 32u) != 0) {
            return wf4_fail(s, -8, 2u);
        }
        wf4_memcpy(s->anonce, p + 17u, 32u);
        wf4_memcpy(s->replay, p + 9u, 8u);
        wf4_derive_ptk(s->join.pmk, s->mac, s->ap.bssid,
                       s->anonce, s->snonce, s->ptk);
        s->handshake = 2u;
        s->deadline = s->now + 10000000u;
        s->m1_seen++;
        wf4_notify(s);
        e = wf4_key_reply(s, 0x010Au, p + 9u, s->snonce,
                          s->join.rsn, s->join.rsn_len);
        return e;
    }
    if (info != 0x13CAu || s->handshake < 2u ||
        !wf4_equal(s->anonce, p + 17u, 32u)) {
        return -4;
    }
    {
        uint8_t copy[611];
        uint8_t digest[20];
        int valid;
        wf4_memset(copy, 0u, sizeof(copy));
        wf4_memcpy(copy, p, n);
        wf4_memset(copy + 81u, 0u, 16u);
        wf4_hmac_sha1(s->ptk, 16u, copy, n, digest);
        valid = wf4_equal(p + 81u, digest, 16u);
        wf4_bzero(copy, sizeof(copy));
        wf4_bzero(digest, sizeof(digest));
        if (!valid) {
            s->m3_mic_fail++;
            return -4;
        }
    }
    if (s->handshake == 3u && wf4_equal(p + 9u, s->last_m3, 8u)) {
        if (s->keys_installed) {
            return wf4_transmit(s, s->saved, s->saved_bytes, 0, 0, 0);
        }
        return 0;
    }
    if (s->handshake != 2u || wf4_memcmp(p + 9u, s->replay, 8u) <= 0 ||
        s->status.phase != WF4_PHASE_KEYS) {
        return -4;
    }
    {
        uint8_t plain[512];
        uint32_t count = sizeof(plain);
        uint32_t gtk = 0u, rsnie = 0u, at = 0u;
        uint8_t *m;
        uint8_t *e;
        uint8_t digest[20];

        if (wf4_aes_unwrap(s->ptk + 16u, p + 99u, n - 99u,
                           plain, &count) != 0) {
            return -4;
        }
        while (at + 2u <= count) {
            uint32_t id = plain[at];
            uint32_t len = (uint32_t)plain[at + 1u] + 2u;
            if (id == 0xDDu && len == 2u) break;
            if (len > count - at) {
                gtk = 0u;
                break;
            }
            if (id == 48u) {
                int match = 0;
                uint32_t a;
                if (wf4_rsn_check(plain + at, len, 0) != 0) {
                    gtk = 0u;
                    break;
                }
                rsnie++;
                for (a = 0u; a + 2u <= s->ap.ie_len;) {
                    uint32_t z = (uint32_t)s->ap.ies[a + 1u] + 2u;
                    if (z > s->ap.ie_len - a) break;
                    if (s->ap.ies[a] == 48u && z == len &&
                        wf4_equal(plain + at, s->ap.ies + a, z)) {
                        match = 1;
                    }
                    a += z;
                }
                if (!match) {
                    gtk = 0u;
                    break;
                }
            }
            if (id == 221u && len >= 8u &&
                wf4_suite(plain + at + 2u, 1u)) {
                if (len != 24u || gtk++ != 0u) {
                    gtk = 0u;
                    break;
                }
                s->gtk_index = plain[at + 6u] & 3u;
                wf4_memcpy(s->gtk, plain + at + 8u, 16u);
            }
            at += len;
        }
        wf4_bzero(plain, sizeof(plain));
        if (gtk != 1u || rsnie != 1u) return -4;
        wf4_memcpy(s->rsc, p + 65u, 8u);
        wf4_memcpy(s->last_m3, p + 9u, 8u);
        s->handshake = 3u;
        s->m3_seen++;
        s->gtk_found = 1u;

        m = s->saved;
        wf4_memset(m, 0u, 113u);
        wf4_memcpy(m, s->ap.bssid, 6u);
        wf4_memcpy(m + 6u, s->mac, 6u);
        wf4_put16_be(m + 12u, 0x888Eu);
        e = m + 14u;
        e[0] = 2u;
        e[1] = 3u;
        wf4_put16_be(e + 2u, 95u);
        e[4] = 2u;
        wf4_put16_be(e + 5u, 0x030Au);
        wf4_put16_be(e + 7u, 16u);
        wf4_memcpy(e + 9u, p + 9u, 8u);
        wf4_hmac_sha1(s->ptk, 16u, e, 99u, digest);
        wf4_memcpy(e + 81u, digest, 16u);
        wf4_bzero(digest, sizeof(digest));
        s->saved_bytes = 113u;
        s->saved_management = 0u;
        s->m4_built = 1u;
        s->status.phase = WF4_PHASE_INSTALL;
        wf4_notify(s);
        /* xaga-proven order: transmit M4 unencrypted first, then delay
         * before installing PTK/GTK in firmware. */
        if (wf4_transmit(s, s->saved, s->saved_bytes, 0, 0, 0) != 0) {
            return s->status.error;
        }
        s->m4_tx++;
        wf4_notify(s);
        return wf4_command(s, WF4_CMD_PAIRWISE_KEY);
    }
}

int wf4_station_rx_parse(const uint8_t *data, uint32_t size,
                         WF4_RX_PACKET *out)
{
    const uint8_t *p = data;
    uint32_t d0, d1, d2, d3, n, g, at, pad, i;
    static const uint32_t order[5] = { 8u, 1u, 2u, 4u, 16u };
    static const uint32_t length[5] = { 16u, 16u, 8u, 8u, 72u };

    if (data == NULL || out == NULL || size < 24u || size > 4096u) {
        return -1;
    }
    d0 = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    d1 = (uint32_t)p[4] | ((uint32_t)p[5] << 8) |
         ((uint32_t)p[6] << 16) | ((uint32_t)p[7] << 24);
    d2 = (uint32_t)p[8] | ((uint32_t)p[9] << 8) |
         ((uint32_t)p[10] << 16) | ((uint32_t)p[11] << 24);
    d3 = (uint32_t)p[12] | ((uint32_t)p[13] << 8) |
         ((uint32_t)p[14] << 16) | ((uint32_t)p[15] << 24);
    n = d0 & 0xFFFFu;
    g = (d1 >> 11) & 0x1Fu;
    at = 24u;
    if (n < 24u || n > size || size - n > 3u ||
        ((d0 >> 27) != 2u &&
         ((d0 >> 16) & 0x380Fu) != 0x3801u)) {
        return -1;
    }
    if ((d1 & 0x0E000000u) != 0u || (d2 & 0x01800000u) != 0u) {
        return -2;
    }
    wf4_memset(out, 0u, sizeof(*out));
    out->ethernet = (d2 & (1u << 13)) ? 1u : 0u;
    out->cipher = (d1 >> 16) & 31u;
    out->wlan = d1 & 1023u;
    out->tid = (d2 >> 16) & 15u;
    out->channel = (d3 >> 8) & 255u;
    out->rssi = -110;
    for (i = 0u; i < 5u; ++i) {
        if ((g & order[i]) != 0u) {
            if (length[i] > n - at) return -1;
            if (order[i] == 1u) {
                uint32_t k;
                out->pn_valid = 1u;
                for (k = 0u; k < 6u; ++k) {
                    out->pn |= (uint64_t)p[at + k] << (8u * k);
                }
            }
            if (order[i] == 4u) {
                uint32_t a = p[at + 4u];
                uint32_t b = p[at + 5u];
                uint32_t rcpi = (a <= 220u) ? a : 0u;
                if (b <= 220u && b > rcpi) rcpi = b;
                out->rssi = (int32_t)(rcpi >> 1) - 110;
            }
            at += length[i];
        }
    }
    pad = ((d2 >> 14) & 3u) * 2u;
    if (pad > n - at) return -1;
    at += pad;
    out->data = p + at;
    out->bytes = n - at;
    if (out->bytes < (out->ethernet ? 14u : 24u)) return -1;
    {
        int plain_mgmt = !out->ethernet && out->cipher == 0u &&
                         (wf4_le16(out->data) & 0x470Fu) == 0u &&
                         (wf4_le16(out->data + 22u) & 15u) == 0u;
        if (((d1 & 0x01800000u) != 0u || (d2 & (1u << 25)) != 0u) &&
            !plain_mgmt) {
            return -3;
        }
        out->management_status =
            (plain_mgmt &&
             ((d1 & 0x01800000u) != 0u || (d2 & (1u << 25)) != 0u)) ? 1u : 0u;
    }
    return 0;
}

int wf4_station_receive_parsed(WF4_STATION *s, const WF4_RX_PACKET *packet,
                               uint64_t now_us)
{
    WF4_RX_PACKET r;
    const uint8_t *p;
    uint32_t n, type, ethertype;
    uint8_t frame[WF4_FRAME_MAX];

    if (s == NULL || packet == NULL || packet->data == NULL ||
        packet->bytes < (packet->ethernet ? 14u : 24u) ||
        s->status.phase < WF4_PHASE_AUTH ||
        s->status.phase >= WF4_PHASE_FAILED) {
        return 1;
    }
    wf4_memcpy(&r, packet, (uint32_t)sizeof(r));
    s->status.rx_packets++;
    s->status.rx_management_status += r.management_status;
    s->now = now_us;
    p = r.data;
    n = r.bytes;

    if (!r.ethernet && (p[0] & 12u) == 0u) {
        if ((wf4_le16(p) & 0x4703u) != 0u ||
            (wf4_le16(p + 22u) & 15u) != 0u) {
            s->status.rejected++;
            return -4;
        }
        type = p[0] & 0xFCu;
        if (type == 0xB0u) s->status.rx_auth++;
        if (n < 24u ||
            !wf4_equal(p + 4u, s->mac, 6u) ||
            !wf4_equal(p + 10u, s->ap.bssid, 6u) ||
            !wf4_equal(p + 16u, s->ap.bssid, 6u)) {
            if (type == 0xB0u) s->status.rx_address_mismatch++;
            return 1;
        }
        if (type == 0xB0u && s->status.phase == WF4_PHASE_AUTH &&
            s->pending == 0u) {
            if (n < 30u || wf4_le16(p + 24u) != 0u ||
                wf4_le16(p + 26u) != 2u) {
                return -4;
            }
            if (wf4_le16(p + 28u) != 0u) {
                s->assoc_status_code = wf4_le16(p + 28u);
                return wf4_fail(s, -7, 6u);
            }
            s->assoc_status_code = 0u;
            return wf4_associate(s);
        }
        if (type == 0x10u && s->status.phase == WF4_PHASE_ASSOC &&
            s->pending == 0u) {
            uint32_t blen;
            uint32_t sc;
            if (n < 30u) return -4;
            sc = wf4_le16(p + 26u);
            s->assoc_status_code = sc;
            blen = n - 24u;
            if (blen > sizeof(s->assoc_rsp)) blen = sizeof(s->assoc_rsp);
            s->assoc_rsp_len = blen;
            wf4_memcpy(s->assoc_rsp, p + 24u, blen);
            if (sc != 0u) return wf4_fail(s, -7, 5u);
            s->status.aid = wf4_le16(p + 28u) & 0x3FFFu;
            if (s->status.aid == 0u || s->status.aid > 2007u) {
                return wf4_fail(s, -4, 5u);
            }
            return wf4_command(s, WF4_CMD_PEER_ASSOC);
        }
        if ((type == 0xC0u || type == 0xA0u) && n >= 26u) {
            s->disconnect_by_peer = 1u;
            s->disconnect_is_deauth = (type == 0xC0u) ? 1u : 0u;
            s->disconnect_reason = wf4_le16(p + 24u);
            s->assoc_status_code = s->disconnect_reason;
            return wf4_fail(s, -7, 2u);
        }
        return 1;
    }

    /* xaga MT6637 delivers data/EAPOL with AP/BMC or OFLD WLAN indices;
     * address + cipher + replay checks below provide the real validation. */
    if (!r.ethernet) {
        uint32_t fc = wf4_le16(p);
        uint32_t header = 24u;
        uint32_t size;
        if ((fc & 0x030Cu) != 0x0208u || (fc & 0x0400u) != 0u ||
            (wf4_le16(p + 22u) & 15u) != 0u ||
            !wf4_equal(p + 10u, s->ap.bssid, 6u)) {
            return 1;
        }
        if ((fc & 128u) != 0u) {
            header += 2u;
            if (n < header || (p[24] & 128u) != 0u) return -4;
            r.tid = p[24] & 15u;
        } else {
            r.tid = 16u;
        }
        if ((fc & 0x8000u) != 0u) header += 4u;
        if (n >= header + 16u && (fc & 0x4000u) != 0u &&
            p[header + 8u] == 0xAAu && p[header + 9u] == 0xAAu &&
            p[header + 10u] == 3u) {
            header += 8u;
        }
        if (n >= header + 10u && p[header] != 0xAAu &&
            p[header + 2u] == 0xAAu && p[header + 3u] == 0xAAu &&
            p[header + 4u] == 3u) {
            header += 2u;
        }
        if (n < header + 8u || p[header] != 0xAAu ||
            p[header + 1u] != 0xAAu || p[header + 2u] != 3u ||
            p[header + 3u] != 0u || p[header + 4u] != 0u ||
            p[header + 5u] != 0u) {
            return -4;
        }
        size = n - header - 8u + 14u;
        if (size > sizeof(frame) || size < 14u) return -4;
        wf4_memcpy(frame, p + 4u, 6u);
        wf4_memcpy(frame + 6u, p + 16u, 6u);
        wf4_memcpy(frame + 12u, p + header + 6u, 2u);
        wf4_memcpy(frame + 14u, p + header + 8u, size - 14u);
        p = frame;
        n = size;
    }
    if (n < 14u || n > 1514u ||
        ((p[0] & 1u) == 0u && !wf4_equal(p, s->mac, 6u))) {
        return 1;
    }
    ethertype = wf4_be16(p + 12u);
    if (ethertype == 0x888Eu) {
        int e;
        if (!wf4_equal(p + 6u, s->ap.bssid, 6u)) return 1;
        if (s->join.host_supplicant != 0u) {
            if (s->status.phase >= WF4_PHASE_AUTH &&
                s->status.phase < WF4_PHASE_FAILED &&
                s->io.ethernet != NULL) {
                s->io.ethernet(s->io.context, p, n);
                return 0;
            }
            return 1;
        }
        e = wf4_eapol(s, p + 14u, n - 14u);
        if (e != 0) s->status.rejected++;
        return e;
    }
    if (s->status.phase != WF4_PHASE_RUN || ethertype < 1536u) return 1;
    if (s->join.auth_upper != 0u) {
        uint32_t group = (p[0] & 1u) ? 1u : 0u;
        if (!s->keys_installed || r.cipher != 4u || !r.pn_valid ||
            r.pn == 0u) {
            return -4;
        }
        if (r.pn <= s->rx_pn[group][r.tid]) {
            s->status.rejected++;
            return -4;
        }
        s->rx_pn[group][r.tid] = r.pn;
    }
    s->status.rx++;
    if (s->io.ethernet != NULL) s->io.ethernet(s->io.context, p, n);
    return 0;
}

int wf4_station_receive_raw(WF4_STATION *s, const uint8_t *data,
                            uint32_t bytes, uint64_t now_us)
{
    WF4_RX_PACKET r;
    int e;

    if (s == NULL || data == NULL) return 1;
    if (s->status.phase < WF4_PHASE_AUTH ||
        s->status.phase >= WF4_PHASE_FAILED) {
        return 1;
    }
    e = wf4_station_rx_parse(data, bytes, &r);
    if (e != 0) {
        uint32_t i;
        s->status.rx_packets++;
        s->status.rejected++;
        s->status.rx_reject_code = (uint32_t)(-e);
        if (bytes >= 16u) {
            for (i = 0u; i < 4u; ++i) {
                s->status.rx_reject_rxd[i] =
                    wf4_le16(data + i * 4u) |
                    (wf4_le16(data + i * 4u + 2u) << 16);
            }
        }
        return -4;
    }
    return wf4_station_receive_parsed(s, &r, now_us);
}

int wf4_station_output(WF4_STATION *s, const void *frame, uint32_t bytes)
{
    const uint8_t *p = (const uint8_t *)frame;
    uint32_t ethertype;
    if (s == NULL || frame == NULL || bytes < 14u || bytes > 1514u ||
        !wf4_equal(p + 6u, s->mac, 6u)) {
        return -6;
    }
    ethertype = wf4_be16(p + 12u);
    if (s->join.host_supplicant != 0u) {
        if (ethertype == 0x888Eu) {
            int protect;
            if (s->status.phase < WF4_PHASE_AUTH ||
                s->status.phase >= WF4_PHASE_FAILED) {
                return -6;
            }
            protect = (s->status.phase == WF4_PHASE_RUN &&
                       s->keys_installed != 0u && s->port_open != 0u) ? 1 : 0;
            return wf4_transmit(s, frame, bytes, 0, protect, 0);
        }
        if (s->status.phase != WF4_PHASE_RUN || ethertype < 1536u ||
            !s->keys_installed || !s->port_open) {
            return -6;
        }
        return wf4_transmit(s, frame, bytes, 0, 1, 0);
    }
    if (s->status.phase != WF4_PHASE_RUN || ethertype < 1536u ||
        ethertype == 0x888Eu) {
        return -6;
    }
    return wf4_transmit(s, frame, bytes, 0,
                        s->join.auth_upper != 0u, 0);
}

int wf4_station_host_set_pairwise(WF4_STATION *s, const uint8_t key[16])
{
    if (s == NULL || key == NULL || s->join.host_supplicant == 0u ||
        s->status.phase < WF4_PHASE_KEYS ||
        s->status.phase > WF4_PHASE_RUN) {
        return -1;
    }
    wf4_memcpy(s->ptk + 32u, key, 16u);
    s->host_pair_key = 1u;
    return 0;
}

int wf4_station_host_set_group(WF4_STATION *s, const uint8_t key[16],
                               uint32_t key_index, const uint8_t rsc[8])
{
    if (s == NULL || key == NULL || s->join.host_supplicant == 0u ||
        s->status.phase < WF4_PHASE_KEYS ||
        s->status.phase > WF4_PHASE_RUN) {
        return -1;
    }
    wf4_memcpy(s->gtk, key, 16u);
    s->gtk_index = key_index & 3u;
    if (rsc != NULL) {
        wf4_memcpy(s->rsc, rsc, 8u);
    } else {
        wf4_bzero(s->rsc, sizeof(s->rsc));
    }
    s->host_group_key = 1u;
    return 0;
}

int wf4_station_host_commit_keys(WF4_STATION *s)
{
    if (s == NULL || s->join.host_supplicant == 0u) return -1;
    if (s->status.phase == WF4_PHASE_RUN) return 0;
    if (s->status.phase != WF4_PHASE_KEYS) return -1;
    if (s->host_pair_key == 0u || s->host_group_key == 0u) return 0;
    if (s->host_keys_committed != 0u) return 0;
    s->host_keys_committed = 1u;
    s->handshake = 3u;
    s->status.phase = WF4_PHASE_INSTALL;
    s->deadline = s->now + 10000000u;
    wf4_notify(s);
    return wf4_command(s, WF4_CMD_PAIRWISE_KEY);
}

int wf4_station_control_sent(WF4_STATION *s, uint32_t cmd)
{
    if (s == NULL || s->io.command == NULL ||
        s->pending != cmd + 1u || cmd == WF4_CMD_CH_REQUEST) {
        return 1;
    }
    s->pending = 0u;
    switch (cmd) {
    case WF4_CMD_BSS:
        s->status.phase = WF4_PHASE_CHANNEL;
        wf4_notify(s);
        return wf4_command(s, WF4_CMD_CH_REQUEST);
    case WF4_CMD_PEER:
        return wf4_auth(s);
    case WF4_CMD_PEER_AUTH:
        return wf4_associate(s);
    case WF4_CMD_PEER_ASSOC:
        return wf4_command(s, WF4_CMD_CONNECTED);
    case WF4_CMD_CONNECTED:
        return wf4_connected(s);
    case WF4_CMD_PAIRWISE_KEY:
        return wf4_command(s, WF4_CMD_GROUP_KEY);
    case WF4_CMD_GROUP_KEY:
        return wf4_command(s, WF4_CMD_PORT_OPEN);
    case WF4_CMD_PORT_OPEN:
        if (s->join.auth_upper != 0u) {
            s->keys_installed = 1u;
            s->port_open = 1u;
        }
        return wf4_run(s);
    default:
        return 1;
    }
}

void wf4_station_tick(WF4_STATION *s, uint64_t now_us)
{
    if (s == NULL) return;
    s->now = now_us;
    if (s->deadline == 0u || now_us < s->deadline) return;
    if (s->status.phase == WF4_PHASE_DISCONNECTING) {
        (void)wf4_disconnect_finish(s, 0);
        return;
    }
    if (s->pending == 0u &&
        (s->status.phase == WF4_PHASE_AUTH ||
         s->status.phase == WF4_PHASE_ASSOC) && s->retries < 2u) {
        s->retries++;
        s->deadline = now_us + 1000000u;
        (void)wf4_transmit(s, s->saved, s->saved_bytes, 1, 0, 0);
        return;
    }
    (void)wf4_fail(s, -3,
                   s->status.phase == WF4_PHASE_KEYS ? 22u : 9u);
}

int wf4_station_event_legacy(WF4_STATION *s, const uint8_t *event,
                             uint32_t event_len, uint64_t now_us)
{
    if (s == NULL || event == NULL || event_len < 12u) return -1;
    s->now = now_us;
    {
        uint32_t etype = wf4_le16(event + 2u);
        if (wf4_le16(event) != event_len ||
            !(etype == 0xE000u || (etype & 0x380Fu) == 0x3800u)) {
            return -1;
        }
    }
    if (event[4] == 0x10u) {
        if (event_len < 28u) return -1;
        if (s->status.phase == WF4_PHASE_CHANNEL) {
            const uint8_t *g = event + 12u;
            uint32_t band = (uint32_t)wf4_channel_band(s->ap.channel);
            if (g[0] != 0u) {
                s->status.channel_grant = 2u;
                return 1;
            }
            if (g[1] != (s->token & 255u)) {
                s->status.channel_grant = 3u;
                return 1;
            }
            s->status.channel_firmware_status = g[2];
            if (g[2] != 0u) {
                s->status.channel_grant = 4u;
                wf4_notify(s);
                return wf4_fail(s, -7, 9u);
            }
            if (g[3] != s->ap.channel) {
                s->status.channel_grant = 5u;
                wf4_notify(s);
                return wf4_fail(s, -4, 9u);
            }
            if (g[5] != band) {
                s->status.channel_grant = 6u;
                wf4_notify(s);
                return wf4_fail(s, -4, 9u);
            }
            s->status.channel_grant = 1u;
            s->pending = 0u;
            wf4_notify(s);
            return wf4_command(s, WF4_CMD_PEER);
        }
        return 1;
    }
    if (event[4] == 0x0Fu) {
        if (event_len < 20u) return -1;
        if (s->status.phase == WF4_PHASE_AUTH ||
            s->status.phase == WF4_PHASE_ASSOC ||
            s->status.phase == WF4_PHASE_DISCONNECTING) {
            if (event[12] == (uint8_t)s->status.tx_pid &&
                event[16] == WF4_WLAN_AP) {
                s->status.tx_done++;
                s->status.tx_status = event[13];
                s->status.tx_retries = event[17];
                s->status.tx_rate = wf4_le16(event + 18u);
                wf4_notify(s);
                if (s->status.phase == WF4_PHASE_DISCONNECTING) {
                    (void)wf4_disconnect_finish(s, 0);
                }
                return 0;
            }
        }
        return 1;
    }
    return 1;
}
