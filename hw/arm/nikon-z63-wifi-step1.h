/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Z63-PER-WIFI step 1, DECLARED, device_model=synthetic.
 * Transport-neutral contract draft, deliberately NOT wired to QEMU.
 * No Nikon command IDs, MMIO reply codes, chip IDs or firmware-ready bits
 * are invented here. An evidence-backed adapter must supply those.
 */
#ifndef HW_ARM_NIKON_Z63_WIFI_STEP1_H
#define HW_ARM_NIKON_Z63_WIFI_STEP1_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define Z63_WIFI_IPCU_BASE UINT64_C(0x0c851000)
#define Z63_WIFI_SDIO_BASE UINT64_C(0x17830000)
#define Z63_WIFI_MBOXES 8
#define Z63_WIFI_WORDS 9
#define Z63_WIFI_MAX_XFER 65536u

/* Internal results, NOT guest-visible status values. */
typedef enum Z63WifiResult {
    Z63_WIFI_OK, Z63_WIFI_DISABLED, Z63_WIFI_BAD_ARG,
    Z63_WIFI_BUSY, Z63_WIFI_EMPTY, Z63_WIFI_UNSUPPORTED,
    Z63_WIFI_PROFILE_REQUIRED
} Z63WifiResult;

typedef struct Z63WifiMailbox {
    uint32_t owner, dest, words[Z63_WIFI_WORDS];
    uint32_t response[Z63_WIFI_WORDS];
    bool pending, consumed, ack, reply;
} Z63WifiMailbox;

typedef struct Z63WifiTransfer {
    bool write, increment;
    unsigned function;
    uint32_t address;
    size_t length;
} Z63WifiTransfer;

/* Operations must validate the entire operation BEFORE changing any state.
 * io52 returns post-write data for RAW; the caller handles RAW=0 response.
 * io53 executes one fully staged transfer, not a partial guest DMA.
 * io53/firmware callbacks have no host networking or filesystem access.
 */
typedef struct Z63WifiProfile {
    uint32_t ocr;                 /* supported voltage bits only */
    uint16_t rca, block_size[3];
    unsigned functions;          /* draft supports one or two I/O functions */
    void *opaque;
    bool (*io52)(void *, bool, unsigned, uint32_t, uint8_t *);
    bool (*io53)(void *, const Z63WifiTransfer *, uint8_t *);
    bool (*firmware_validate)(void *, const uint8_t *, size_t);
} Z63WifiProfile;

typedef struct Z63WifiStep1 {
    bool enabled, selected, enumerated, fw_loaded, chip_ready;
    Z63WifiProfile profile;
    Z63WifiMailbox mailbox[Z63_WIFI_MBOXES];
    uint8_t *firmware;            /* caller owns bounded staging memory */
    size_t capacity, expected, received;
} Z63WifiStep1;

static inline Z63WifiResult z63_wifi_init(Z63WifiStep1 *s, bool enabled,
                                         const Z63WifiProfile *p,
                                         uint8_t *firmware, size_t capacity)
{
    memset(s, 0, sizeof(*s));
    if (!enabled) {
        return Z63_WIFI_DISABLED;
    }
    if (!p || p->functions < 1 || p->functions > 2 || !p->rca ||
        !p->ocr || (p->ocr & ~UINT32_C(0x00ffffff)) ||
        !p->io52 || !p->io53 || !p->firmware_validate ||
        !firmware || !capacity) {
        return Z63_WIFI_PROFILE_REQUIRED;
    }
    s->profile = *p;
    s->firmware = firmware;
    s->capacity = capacity;
    s->enabled = true;
    return Z63_WIFI_OK;
}

/* Reset/detach: invalidate all protocol state; adapters must also deassert
 * IRQs and discard staged CMD53 data. Profile and staging allocation survive.
 * Adapter callbacks are synchronous: no stale asynchronous completion allowed.
 */
static inline void z63_wifi_reset(Z63WifiStep1 *s)
{
    memset(s->mailbox, 0, sizeof(s->mailbox));
    s->selected = s->enumerated = s->fw_loaded = s->chip_ready = false;
    s->expected = s->received = 0;
    if (s->firmware) {
        memset(s->firmware, 0, s->capacity);
    }
}

static inline Z63WifiResult z63_wifi_claim(Z63WifiStep1 *s, unsigned k,
                                          uint32_t owner)
{
    Z63WifiMailbox *m;
    if (!s->enabled) { return Z63_WIFI_DISABLED; }
    if (k >= Z63_WIFI_MBOXES || !owner || (owner & (owner - 1))) {
        return Z63_WIFI_BAD_ARG;
    }
    m = &s->mailbox[k];
    if (m->owner) { return Z63_WIFI_BUSY; }
    m->owner = owner;
    return Z63_WIFI_OK;
}

static inline Z63WifiResult z63_wifi_send(Z63WifiStep1 *s, unsigned k,
                                         uint32_t owner, uint32_t dest,
                                         const uint32_t words[Z63_WIFI_WORDS])
{
    Z63WifiMailbox *m;
    if (!s->enabled) { return Z63_WIFI_DISABLED; }
    if (k >= Z63_WIFI_MBOXES || !dest || !owner || !words) {
        return Z63_WIFI_BAD_ARG;
    }
    m = &s->mailbox[k];
    if (m->owner != owner) { return Z63_WIFI_BAD_ARG; }
    if (m->pending || m->consumed || m->ack || m->reply) {
        return Z63_WIFI_BUSY;
    }
    m->dest = dest;
    memcpy(m->words, words, sizeof(m->words));
    m->pending = true;
    return Z63_WIFI_OK;
}

/* The adapter calls this only AFTER a known consumer has copied the request.
 * No consumer / unknown routing => leave pending, no ACK and no fake reply.
 */
static inline Z63WifiResult z63_wifi_consume(Z63WifiStep1 *s, unsigned k,
                                            uint32_t words[Z63_WIFI_WORDS])
{
    Z63WifiMailbox *m;
    if (!s->enabled) { return Z63_WIFI_DISABLED; }
    if (k >= Z63_WIFI_MBOXES || !words) { return Z63_WIFI_BAD_ARG; }
    m = &s->mailbox[k];
    if (!m->pending) { return Z63_WIFI_EMPTY; }
    memcpy(words, m->words, sizeof(m->words));
    m->pending = false;
    m->consumed = true;
    m->ack = true;                /* transport ACK only */
    return Z63_WIFI_OK;
}

/* response[] is supplied by an ABI-aware consumer, never generated as {cmd,0}.
 * Keep ACK and reply independent. The adapter maps them to separate outputs.
 */
static inline Z63WifiResult z63_wifi_reply(Z63WifiStep1 *s, unsigned k,
                                          const uint32_t response[Z63_WIFI_WORDS])
{
    Z63WifiMailbox *m;
    if (!s->enabled) { return Z63_WIFI_DISABLED; }
    if (k >= Z63_WIFI_MBOXES || !response) { return Z63_WIFI_BAD_ARG; }
    m = &s->mailbox[k];
    if (!m->consumed || m->pending) { return Z63_WIFI_EMPTY; }
    if (m->reply) { return Z63_WIFI_BUSY; }
    memcpy(m->response, response, sizeof(m->response));
    m->reply = true;
    return Z63_WIFI_OK;
}

static inline Z63WifiResult z63_wifi_release(Z63WifiStep1 *s, unsigned k,
                                            uint32_t owner)
{
    if (!s->enabled) { return Z63_WIFI_DISABLED; }
    if (k >= Z63_WIFI_MBOXES || !owner || s->mailbox[k].owner != owner) {
        return Z63_WIFI_BAD_ARG;
    }
    if (s->mailbox[k].pending || s->mailbox[k].ack || s->mailbox[k].reply) {
        return Z63_WIFI_BUSY;
    }
    memset(&s->mailbox[k], 0, sizeof(s->mailbox[k]));
    return Z63_WIFI_OK;
}

/* Register adapter implements W1C ACK and receiver-ACK independently.
 * Unknown mailbox registers/widths must use the board's stop diagnostics.
 */
static inline Z63WifiResult z63_wifi_clear(Z63WifiStep1 *s, unsigned k,
                                          bool clear_ack, bool clear_reply)
{
    if (!s->enabled) { return Z63_WIFI_DISABLED; }
    if (k >= Z63_WIFI_MBOXES) { return Z63_WIFI_BAD_ARG; }
    if (clear_ack) { s->mailbox[k].ack = false; }
    if (clear_reply) { s->mailbox[k].reply = false; }
    return Z63_WIFI_OK;
}

/* SDIO responses are host-order here; SDCardClass adapter serializes four
 * bytes big-endian, as expected by sdhci_send_command(). No SD memory card.
 * This is a parser/profile boundary, NOT a complete SDIO card implementation.
 */
static inline Z63WifiResult z63_wifi_command(Z63WifiStep1 *s, unsigned cmd,
                                            uint32_t arg, uint32_t *response)
{
    unsigned fn;
    uint8_t byte;
    bool write;
    if (!response) { return Z63_WIFI_BAD_ARG; }
    *response = 0;
    if (!s->enabled) { return Z63_WIFI_DISABLED; }
    switch (cmd) {
    case 0:
        z63_wifi_reset(s);
        return Z63_WIFI_OK;       /* adapter returns zero response bytes */
    case 5:
        *response = (s->profile.functions << 28) | s->profile.ocr;
        if (arg & s->profile.ocr) {
            s->enumerated = true;
        }
        if (s->enumerated) {
            *response |= UINT32_C(1) << 31; /* I/O voltage ready != chip ready */
        }
        return Z63_WIFI_OK;
    case 3:
        if (!s->enumerated) { return Z63_WIFI_BAD_ARG; }
        *response = (uint32_t)s->profile.rca << 16;
        return Z63_WIFI_OK;
    case 7:
        if (!s->enumerated) { return Z63_WIFI_BAD_ARG; }
        if (!arg) { s->selected = false; return Z63_WIFI_OK; }
        if ((arg >> 16) != s->profile.rca) { return Z63_WIFI_BAD_ARG; }
        s->selected = true;
        return Z63_WIFI_OK;
    case 52:
        fn = (arg >> 28) & 7;
        write = (arg >> 31) != 0;
        if (fn > s->profile.functions || (fn && !s->selected)) {
            return Z63_WIFI_BAD_ARG;
        }
        byte = arg & 0xff;
        if (!s->profile.io52(s->profile.opaque, write, fn,
                            (arg >> 9) & 0x1ffff, &byte)) {
            return Z63_WIFI_UNSUPPORTED;
        }
        *response = (write && !(arg & (UINT32_C(1) << 27))) ?
                    (arg & 0xff) : byte;
        return Z63_WIFI_OK;
    default:
        return Z63_WIFI_UNSUPPORTED;
    }
}

/* Decode before any transfer. count=0 byte mode means 512; count=0 block
 * mode is unbounded and explicitly unsupported by this bounded skeleton.
 * Adapter obtains current function block sizes from validated FBR state.
 */
static inline Z63WifiResult z63_wifi_cmd53(Z63WifiStep1 *s, uint32_t arg,
                                          Z63WifiTransfer *t)
{
    size_t count = arg & 0x1ff;
    bool block = (arg & (UINT32_C(1) << 27)) != 0;
    if (!s->enabled) { return Z63_WIFI_DISABLED; }
    if (!t || !s->selected) { return Z63_WIFI_BAD_ARG; }
    memset(t, 0, sizeof(*t));
    t->function = (arg >> 28) & 7;
    t->address = (arg >> 9) & 0x1ffff;
    t->write = (arg >> 31) != 0;
    t->increment = (arg & (UINT32_C(1) << 26)) != 0;
    if (t->function > s->profile.functions) { return Z63_WIFI_BAD_ARG; }
    if (block) {
        unsigned size = s->profile.block_size[t->function];
        if (!count || !size || size > 2048) { return Z63_WIFI_UNSUPPORTED; }
        if (count > Z63_WIFI_MAX_XFER / size) { return Z63_WIFI_BAD_ARG; }
        t->length = count * size;
    } else {
        t->length = count ? count : 512;
    }
    if (t->increment && t->length > 0x20000u - t->address) {
        return Z63_WIFI_BAD_ARG;
    }
    return Z63_WIFI_OK;
}

/* Re-decode argument at commit; callers cannot forge an unchecked descriptor. */
static inline Z63WifiResult z63_wifi_transfer(Z63WifiStep1 *s, uint32_t arg,
                                             uint8_t *bytes, size_t length)
{
    Z63WifiTransfer t;
    Z63WifiResult r = z63_wifi_cmd53(s, arg, &t);
    if (r != Z63_WIFI_OK) { return r; }
    if (!bytes || length != t.length) { return Z63_WIFI_BAD_ARG; }
    return s->profile.io53(s->profile.opaque, &t, bytes) ?
           Z63_WIFI_OK : Z63_WIFI_UNSUPPORTED;
}

/* Firmware staging API: backplane/address/clock/reset semantics belong in
 * a verified profile. Ordered contiguous writes deliberately reject gaps,
 * duplicates and overflows. fw_loaded never implies firmware execution.
 */
static inline Z63WifiResult z63_wifi_fw_begin(Z63WifiStep1 *s, size_t length)
{
    if (!s->enabled) { return Z63_WIFI_DISABLED; }
    if (!length || length > s->capacity) { return Z63_WIFI_BAD_ARG; }
    memset(s->firmware, 0, s->capacity);
    s->expected = length;
    s->received = 0;
    s->fw_loaded = s->chip_ready = false;
    return Z63_WIFI_OK;
}

static inline Z63WifiResult z63_wifi_fw_write(Z63WifiStep1 *s, size_t offset,
                                             const uint8_t *bytes, size_t length)
{
    if (!s->enabled) { return Z63_WIFI_DISABLED; }
    if (!s->expected || s->fw_loaded || !bytes || !length ||
        offset != s->received || length > s->expected - s->received) {
        return Z63_WIFI_BAD_ARG;
    }
    memcpy(s->firmware + offset, bytes, length);
    s->received += length;
    return Z63_WIFI_OK;
}

static inline Z63WifiResult z63_wifi_fw_seal(Z63WifiStep1 *s)
{
    if (!s->enabled) { return Z63_WIFI_DISABLED; }
    if (!s->expected || s->received != s->expected) { return Z63_WIFI_BAD_ARG; }
    if (!s->profile.firmware_validate(s->profile.opaque, s->firmware,
                                       s->received)) {
        return Z63_WIFI_UNSUPPORTED;
    }
    s->fw_loaded = true;
    return Z63_WIFI_OK;           /* chip_ready remains false */
}
#endif
