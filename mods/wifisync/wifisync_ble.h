/* WiFiSync network handover: the phone, joined to the camera's own AP,
 * sends POST /network with this packet, and the camera joins that network
 * (wifisync_mod.c, ble_sta_apply). The ble_/WS_BLE_ names are historical:
 * the packet first came over Bluetooth LE, which the mod no longer uses.
 *
 * Packet (all lengths in bytes, multi-byte fields little-endian):
 *   0  4  magic "WSYN"
 *   4  1  version, 1
 *   5  1  flags: bit 0 = join this network now (otherwise only remember it)
 *   6  1  ssid_len, 1..32
 *   7  1  psk_len, 0 (open network) or 8..63 (what ap.sh's station mode takes)
 *   8  ssid_len  SSID bytes (any octets but NUL)
 *   .. psk_len   passphrase (printable ASCII 0x20..0x7E)
 *   .. 4  CRC-32 (IEEE, the zlib one) of every byte before it
 * Total 13..111 bytes.
 *
 * Freestanding: no libc, no heap; only checks and copies. */
#ifndef WIFISYNC_BLE_H
#define WIFISYNC_BLE_H

#include <stdint.h>

#define WS_BLE_MAGIC0 'W'
#define WS_BLE_MAGIC1 'S'
#define WS_BLE_MAGIC2 'Y'
#define WS_BLE_MAGIC3 'N'
#define WS_BLE_VERSION    1u
#define WS_BLE_FLAG_JOIN  0x01u
#define WS_BLE_HDR        8u
#define WS_BLE_SSID_MAX   32u
#define WS_BLE_PSK_MIN    8u
#define WS_BLE_PSK_MAX    63u
#define WS_BLE_MIN_LEN    (WS_BLE_HDR + 1u + 4u)
#define WS_BLE_MAX_LEN    (WS_BLE_HDR + WS_BLE_SSID_MAX + WS_BLE_PSK_MAX + 4u)

/* ws_ble_parse results. */
#define WS_BLE_OK          0
#define WS_BLE_NOT_OURS    1   /* no magic: a stock location write, left alone */
#define WS_BLE_BAD_LEN     2
#define WS_BLE_BAD_VERSION 3
#define WS_BLE_BAD_SSID    4
#define WS_BLE_BAD_PSK     5
#define WS_BLE_BAD_CRC     6

typedef struct {
    uint8_t flags;
    uint8_t ssid_len;
    uint8_t psk_len;
    uint8_t ssid[WS_BLE_SSID_MAX + 1u];   /* NUL-terminated */
    char    psk[WS_BLE_PSK_MAX + 1u];     /* NUL-terminated */
} ws_ble_creds;

static inline uint32_t ws_ble_crc32(const uint8_t *p, uint32_t n) {
    uint32_t c = 0xFFFFFFFFu, i, k;
    for (i = 0; i < n; i++) {
        c ^= p[i];
        for (k = 0; k < 8u; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

static inline int ws_ble_is_ours(const uint8_t *d, uint32_t n) {
    return d && n >= 4u && d[0] == WS_BLE_MAGIC0 && d[1] == WS_BLE_MAGIC1 &&
           d[2] == WS_BLE_MAGIC2 && d[3] == WS_BLE_MAGIC3;
}

static inline int ws_ble_psk_ok(const uint8_t *p, uint32_t n) {
    uint32_t i;
    if (n == 0u) return 1;
    if (n < WS_BLE_PSK_MIN || n > WS_BLE_PSK_MAX) return 0;
    for (i = 0; i < n; i++)
        if (p[i] < 0x20u || p[i] > 0x7Eu) return 0;
    return 1;
}

/* Checks the packet d[0..n) and, when it is ours and valid, fills *out.
 * *out is written only on WS_BLE_OK. */
static inline int ws_ble_parse(const uint8_t *d, uint32_t n, ws_ble_creds *out) {
    uint32_t sl, pl, i, crc;
    if (!ws_ble_is_ours(d, n)) return WS_BLE_NOT_OURS;
    if (n < WS_BLE_MIN_LEN || n > WS_BLE_MAX_LEN) return WS_BLE_BAD_LEN;
    if (d[4] != WS_BLE_VERSION) return WS_BLE_BAD_VERSION;
    sl = d[6];
    pl = d[7];
    if (n != WS_BLE_HDR + sl + pl + 4u) return WS_BLE_BAD_LEN;
    crc = (uint32_t)d[n - 4u] | (uint32_t)d[n - 3u] << 8 | (uint32_t)d[n - 2u] << 16 | (uint32_t)d[n - 1u] << 24;
    if (ws_ble_crc32(d, n - 4u) != crc) return WS_BLE_BAD_CRC;
    if (sl < 1u || sl > WS_BLE_SSID_MAX) return WS_BLE_BAD_SSID;
    for (i = 0; i < sl; i++)
        if (d[WS_BLE_HDR + i] == 0u) return WS_BLE_BAD_SSID;
    if (!ws_ble_psk_ok(d + WS_BLE_HDR + sl, pl)) return WS_BLE_BAD_PSK;
    out->flags = d[5];
    out->ssid_len = (uint8_t)sl;
    out->psk_len = (uint8_t)pl;
    for (i = 0; i < sl; i++) out->ssid[i] = d[WS_BLE_HDR + i];
    out->ssid[sl] = 0;
    for (i = 0; i < pl; i++) out->psk[i] = (char)d[WS_BLE_HDR + sl + i];
    out->psk[pl] = 0;
    return WS_BLE_OK;
}


#endif
