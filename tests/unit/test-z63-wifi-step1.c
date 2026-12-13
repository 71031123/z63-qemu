/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Standalone test only; no QEMU launch, no radio, no sockets. */
#include "hw/arm/nikon-z63-wifi-step1.h"
#include <assert.h>
#include <stdio.h>

typedef struct Fixture { uint8_t reg; unsigned calls; bool valid; } Fixture;
static bool io52(void *opaque, bool wr, unsigned fn, uint32_t a, uint8_t *b)
{
    Fixture *f = opaque;
    if (fn != 0 || a != 8) { return false; }
    if (wr) { f->reg = *b & 3; }
    *b = f->reg;
    return true;
}
static bool io53(void *opaque, const Z63WifiTransfer *t, uint8_t *b)
{
    Fixture *f = opaque;
    f->calls++;
    if (!t->write) { memset(b, 0x5a, t->length); }
    return true;
}
static bool validate(void *opaque, const uint8_t *b, size_t n)
{
    Fixture *f = opaque;
    return f->valid && n == 4 && b[0] == 1 && b[3] == 4;
}
static unsigned checks;
#define CHECK(x) do { assert(x); checks++; } while (0)
int main(void)
{
    Z63WifiStep1 s;
    Fixture f = {0};
    uint8_t fw[32], bytes[512] = {1,2,3,4};
    uint32_t response, w[9] = {0x1234}, rx[9];
    Z63WifiTransfer t;
    Z63WifiProfile p = { .ocr = 0x100000, .rca = 1, .functions = 2,
        .block_size = {0,64,512}, .opaque = &f,
        .io52 = io52, .io53 = io53, .firmware_validate = validate };
    /* These values are TEST FIXTURES, not CYW43455 identity/ABI claims. */
    CHECK(z63_wifi_init(&s, false, NULL, NULL, 0) == Z63_WIFI_DISABLED);
    CHECK(z63_wifi_command(&s, 5, 0, &response) == Z63_WIFI_DISABLED);
    CHECK(z63_wifi_init(&s, true, NULL, fw, sizeof(fw)) == Z63_WIFI_PROFILE_REQUIRED);
    CHECK(z63_wifi_init(&s, true, &p, fw, sizeof(fw)) == Z63_WIFI_OK);
    CHECK(z63_wifi_claim(&s, 8, 1) == Z63_WIFI_BAD_ARG);
    CHECK(z63_wifi_claim(&s, 0, 3) == Z63_WIFI_BAD_ARG);
    CHECK(z63_wifi_claim(&s, 0, 1) == Z63_WIFI_OK);
    CHECK(z63_wifi_claim(&s, 0, 2) == Z63_WIFI_BUSY);
    CHECK(z63_wifi_send(&s, 0, 2, 4, w) == Z63_WIFI_BAD_ARG);
    CHECK(z63_wifi_send(&s, 0, 1, 4, w) == Z63_WIFI_OK);
    CHECK(s.mailbox[0].pending && !s.mailbox[0].ack && !s.mailbox[0].reply);
    CHECK(z63_wifi_send(&s, 0, 1, 4, w) == Z63_WIFI_BUSY);
    CHECK(z63_wifi_release(&s, 0, 1) == Z63_WIFI_BUSY);
    CHECK(z63_wifi_reply(&s, 0, w) == Z63_WIFI_EMPTY);
    CHECK(z63_wifi_consume(&s, 0, rx) == Z63_WIFI_OK && rx[0] == w[0]);
    CHECK(s.mailbox[0].ack && !s.mailbox[0].reply);
    CHECK(z63_wifi_clear(&s, 0, true, false) == Z63_WIFI_OK);
    CHECK(z63_wifi_reply(&s, 0, w) == Z63_WIFI_OK);
    CHECK(z63_wifi_reply(&s, 0, w) == Z63_WIFI_BUSY);
    CHECK(z63_wifi_clear(&s, 0, true, false) == Z63_WIFI_OK && s.mailbox[0].reply);
    CHECK(z63_wifi_release(&s, 0, 1) == Z63_WIFI_BUSY);
    CHECK(z63_wifi_clear(&s, 0, false, true) == Z63_WIFI_OK);
    CHECK(z63_wifi_release(&s, 0, 1) == Z63_WIFI_OK);
    CHECK(z63_wifi_command(&s, 3, 0, &response) == Z63_WIFI_BAD_ARG);
    CHECK(z63_wifi_command(&s, 5, 0, &response) == Z63_WIFI_OK);
    CHECK(!(response & (1u << 31)) && !s.chip_ready);
    CHECK(z63_wifi_command(&s, 5, p.ocr, &response) == Z63_WIFI_OK);
    CHECK((response & (1u << 31)) && !s.chip_ready);
    CHECK(z63_wifi_command(&s, 5, 0, &response) == Z63_WIFI_OK && (response & (1u<<31)));
    CHECK(z63_wifi_command(&s, 3, 0, &response) == Z63_WIFI_OK && response == 0x10000);
    CHECK(z63_wifi_command(&s, 7, 0x20000, &response) == Z63_WIFI_BAD_ARG);
    CHECK(z63_wifi_command(&s, 7, 0x10000, &response) == Z63_WIFI_OK);
    CHECK(z63_wifi_command(&s, 52, (1u<<31) | (1u<<27) | (8u<<9) | 7, &response) == Z63_WIFI_OK && response == 3);
    CHECK(z63_wifi_command(&s, 52, (1u<<31) | (8u<<9) | 7, &response) == Z63_WIFI_OK && response == 7);
    CHECK(z63_wifi_command(&s, 52, 9u<<9, &response) == Z63_WIFI_UNSUPPORTED);
    CHECK(z63_wifi_command(&s, 8, 0, &response) == Z63_WIFI_UNSUPPORTED);
    CHECK(z63_wifi_cmd53(&s, 1u<<28, &t) == Z63_WIFI_OK && t.length == 512);
    CHECK(z63_wifi_cmd53(&s, (1u<<28)|(1u<<27)|2, &t) == Z63_WIFI_OK && t.length == 128);
    CHECK(z63_wifi_cmd53(&s, (1u<<28)|(1u<<27), &t) == Z63_WIFI_UNSUPPORTED);
    CHECK(z63_wifi_cmd53(&s, (1u<<28)|(1u<<26)|(0x1ffffu<<9)|2, &t) == Z63_WIFI_BAD_ARG);
    CHECK(z63_wifi_cmd53(&s, (1u<<28)|(0x1ffffu<<9)|2, &t) == Z63_WIFI_OK && !t.increment);
    CHECK(z63_wifi_cmd53(&s, (2u<<28)|(1u<<27)|511, &t) == Z63_WIFI_BAD_ARG);
    CHECK(z63_wifi_transfer(&s, (1u<<28)|4, bytes, 3) == Z63_WIFI_BAD_ARG && f.calls == 0);
    CHECK(z63_wifi_transfer(&s, (1u<<28)|4, bytes, 4) == Z63_WIFI_OK && bytes[0] == 0x5a);
    CHECK(z63_wifi_fw_begin(&s, sizeof(fw)+1) == Z63_WIFI_BAD_ARG);
    CHECK(z63_wifi_fw_begin(&s, 4) == Z63_WIFI_OK);
    CHECK(z63_wifi_fw_write(&s, 1, bytes, 1) == Z63_WIFI_BAD_ARG);
    CHECK(z63_wifi_fw_write(&s, 0, bytes, 5) == Z63_WIFI_BAD_ARG);
    bytes[0]=1; bytes[1]=2; bytes[2]=3; bytes[3]=4;
    CHECK(z63_wifi_fw_write(&s, 0, bytes, 2) == Z63_WIFI_OK);
    CHECK(z63_wifi_fw_seal(&s) == Z63_WIFI_BAD_ARG);
    CHECK(z63_wifi_fw_write(&s, 0, bytes, 2) == Z63_WIFI_BAD_ARG);
    CHECK(z63_wifi_fw_write(&s, 2, bytes+2, 2) == Z63_WIFI_OK);
    CHECK(z63_wifi_fw_seal(&s) == Z63_WIFI_UNSUPPORTED && !s.fw_loaded);
    f.valid = true;
    CHECK(z63_wifi_fw_seal(&s) == Z63_WIFI_OK && s.fw_loaded && !s.chip_ready);
    CHECK(z63_wifi_fw_write(&s, 4, bytes, 1) == Z63_WIFI_BAD_ARG);
    CHECK(z63_wifi_command(&s, 7, 0, &response) == Z63_WIFI_OK && !s.selected);
    CHECK(z63_wifi_cmd53(&s, 1, &t) == Z63_WIFI_BAD_ARG);
    CHECK(z63_wifi_command(&s, 0, 0, &response) == Z63_WIFI_OK);
    CHECK(!s.fw_loaded && !s.chip_ready && !s.received && !s.enumerated && !fw[0]);
    printf("PASS: %u contract checks; synthetic fixtures only; no guest execution\n", checks);
    return 0;
}
