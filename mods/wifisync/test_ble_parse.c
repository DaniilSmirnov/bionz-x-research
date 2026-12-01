/* Host checks for wifisync_ble.h: cc -O2 -Wall -Wextra -o /tmp/t test_ble_parse.c && /tmp/t */
#include <stdio.h>
#include <string.h>
#include "wifisync_ble.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static uint32_t build(uint8_t *b, const char *ssid, const char *psk, uint8_t flags) {
    uint32_t sl = (uint32_t)strlen(ssid), pl = (uint32_t)strlen(psk), n, c;
    b[0] = 'W'; b[1] = 'S'; b[2] = 'Y'; b[3] = 'N'; b[4] = 1; b[5] = flags;
    b[6] = (uint8_t)sl; b[7] = (uint8_t)pl;
    memcpy(b + 8, ssid, sl); memcpy(b + 8 + sl, psk, pl);
    n = 8 + sl + pl; c = ws_ble_crc32(b, n);
    b[n] = (uint8_t)c; b[n + 1] = (uint8_t)(c >> 8); b[n + 2] = (uint8_t)(c >> 16); b[n + 3] = (uint8_t)(c >> 24);
    return n + 4;
}

int main(void) {
    uint8_t b[256];
    ws_ble_creds cr;
    uint32_t n;
    const char p63[] = "0123456789abcdef0123456789ABCDEF0123456789abcdef0123456789abcde";

    CHECK(ws_ble_crc32((const uint8_t *)"123456789", 9) == 0xCBF43926u);   /* standard check value */

    n = build(b, "HomeNet", "secret-pass", 1);
    memset(&cr, 0xAA, sizeof(cr));
    CHECK(ws_ble_parse(b, n, &cr) == WS_BLE_OK);
    CHECK(cr.flags == 1 && cr.ssid_len == 7 && cr.psk_len == 11);
    CHECK(strcmp((char *)cr.ssid, "HomeNet") == 0 && strcmp(cr.psk, "secret-pass") == 0);

    n = build(b, "Open", "", 0);
    CHECK(ws_ble_parse(b, n, &cr) == WS_BLE_OK && cr.psk_len == 0 && cr.psk[0] == 0);

    n = build(b, "12345678901234567890123456789012", p63, 1);   /* 32 + 63: the maximum */
    CHECK(n == WS_BLE_MAX_LEN && ws_ble_parse(b, n, &cr) == WS_BLE_OK);

    /* A stock location write (any bytes without the magic) is not ours. */
    { uint8_t loc[] = { 0x00, 0x5d, 0x08, 0x02, 0xfc, 0x03 };
      CHECK(ws_ble_parse(loc, sizeof(loc), &cr) == WS_BLE_NOT_OURS); }
    CHECK(ws_ble_parse(0, 0, &cr) == WS_BLE_NOT_OURS);
    CHECK(ws_ble_parse((const uint8_t *)"WSY", 3, &cr) == WS_BLE_NOT_OURS);

    n = build(b, "HomeNet", "secret-pass", 1);
    b[10] ^= 1; CHECK(ws_ble_parse(b, n, &cr) == WS_BLE_BAD_CRC); b[10] ^= 1;
    CHECK(ws_ble_parse(b, n - 1, &cr) == WS_BLE_BAD_LEN);
    b[4] = 2; CHECK(ws_ble_parse(b, n, &cr) == WS_BLE_BAD_VERSION); b[4] = 1;

    n = build(b, "", "secret-pass", 1);
    CHECK(ws_ble_parse(b, n, &cr) == WS_BLE_BAD_SSID);
    n = build(b, "Home", "short", 1);
    CHECK(ws_ble_parse(b, n, &cr) == WS_BLE_BAD_PSK);
    n = build(b, "Home", "bad\x01pass", 1);
    CHECK(ws_ble_parse(b, n, &cr) == WS_BLE_BAD_PSK);
    { char p64[65]; memset(p64, 'a', 64); p64[64] = 0;   /* ap.sh takes 8..63 */
      n = build(b, "Home", p64, 1); CHECK(ws_ble_parse(b, n, &cr) == WS_BLE_BAD_PSK); }
    /* A NUL inside the SSID is refused (it would cut the name short). */
    n = build(b, "Ho!me", "secret-pass", 1); b[10] = 0;
    { uint32_t c = ws_ble_crc32(b, n - 4); b[n-4]=(uint8_t)c; b[n-3]=(uint8_t)(c>>8); b[n-2]=(uint8_t)(c>>16); b[n-1]=(uint8_t)(c>>24); }
    CHECK(ws_ble_parse(b, n, &cr) == WS_BLE_BAD_SSID);

    /* Every truncation of a valid packet is refused, never read past n. */
    n = build(b, "HomeNet", "secret-pass", 1);
    { uint32_t k; for (k = 0; k < n; k++) CHECK(ws_ble_parse(b, k, &cr) != WS_BLE_OK); }

    printf(fails ? "%d FAILED\n" : "all ble parse checks passed\n", fails);
    return fails != 0;
}
