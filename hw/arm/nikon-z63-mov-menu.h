/*
 * Portable ProRes/MOV semantics for the Z 6III movie menu model.
 *
 * Derived from the read-only NLoader-apps and Fenestra reference snapshots
 * recorded in the S3_D8 report. This is a helper contract; callers still
 * need to connect it to the emulated firmware memory and UI service.
 */
#ifndef HW_ARM_NIKON_Z63_MOV_MENU_H
#define HW_ARM_NIKON_Z63_MOV_MENU_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum {
    Z63_MOV_GRADE_HQ = 0,
    Z63_MOV_GRADE_422,
    Z63_MOV_GRADE_LT,
    Z63_MOV_GRADE_PROXY,
    Z63_MOV_GRADE_COUNT,
};

enum {
    Z63_MOV_FILE_TYPE_PRORES_422 = 4,
    Z63_MOV_CODEC_NAME_ROWS = 7,
    Z63_MOV_CODEC_ROW_BYTES = 16,
    Z63_MOV_CODEC_TABLE_BYTES = Z63_MOV_CODEC_NAME_ROWS * Z63_MOV_CODEC_ROW_BYTES,
    Z63_MOV_CODEC_PRORES_ROW = 4,
    Z63_MOV_RATE_ROWS = 12,
    Z63_MOV_RATE_ROW_BYTES = 24,
    Z63_MOV_RATE_VALUE_OFFSET = 16,
    Z63_MOV_RATE_TABLE_BYTES = Z63_MOV_RATE_ROWS * Z63_MOV_RATE_ROW_BYTES,
    Z63_MOV_DESCRIPTION_BYTES = 0x56,
    Z63_MOV_DESC_FOURCC_OFFSET = 0x04,
    Z63_MOV_DESC_NAME_LENGTH_OFFSET = 0x31,
    Z63_MOV_DESC_NAME_OFFSET = 0x32,
    Z63_MOV_DESC_NAME_LAST = 0x51,
};

#define Z63_MOV_MIBIT (UINT64_C(1024) * UINT64_C(1024))
#define Z63_MOV_STOCK_RATE_QUANTUM (UINT64_C(10) * Z63_MOV_MIBIT)

static const char *const z63_mov_grade_short[Z63_MOV_GRADE_COUNT] = {
    "HQ", "422", "LT", "PROXY"
};
static const char *const z63_mov_grade_name[Z63_MOV_GRADE_COUNT] = {
    "ProRes 422 HQ", "ProRes 422", "ProRes 422 LT", "ProRes 422 Proxy"
};
static const char *const z63_mov_encoder_name[Z63_MOV_GRADE_COUNT] = {
    "Apple ProRes 422 HQ", "Apple ProRes 422",
    "Apple ProRes 422 LT", "Apple ProRes 422 Proxy"
};
static const uint8_t z63_mov_fourcc_tail[Z63_MOV_GRADE_COUNT] = {
    'h', 'n', 's', 'o'
};

static inline bool z63_mov_grade_valid(uint32_t grade)
{
    return grade < Z63_MOV_GRADE_COUNT;
}

/* The firmware's display-name table is indexed by the movie file type. */
static inline const char *z63_mov_codec_name(uint32_t file_type,
                                              uint32_t grade)
{
    if (file_type != Z63_MOV_FILE_TYPE_PRORES_422 ||
        !z63_mov_grade_valid(grade)) {
        return NULL;
    }
    return z63_mov_grade_name[grade];
}

static inline const char *z63_mov_grade_short_name(uint32_t grade)
{
    return z63_mov_grade_valid(grade) ? z63_mov_grade_short[grade] : NULL;
}

static inline uint64_t z63_mov_get_le64(const uint8_t *p)
{
    uint64_t value = 0;
    for (unsigned i = 0; i < 8; i++) {
        value |= (uint64_t)p[i] << (i * 8);
    }
    return value;
}

static inline void z63_mov_put_le64(uint8_t *p, uint64_t value)
{
    for (unsigned i = 0; i < 8; i++) {
        p[i] = (uint8_t)(value >> (i * 8));
    }
}

/* Copy all seven {file type, guest-name pointer} records; replace only ProRes. */
static inline bool z63_mov_codec_table_clone(uint8_t *dst, const uint8_t *src,
                                              size_t bytes, uint32_t grade,
                                              uint64_t guest_name_address)
{
    size_t key_offset = Z63_MOV_CODEC_PRORES_ROW * Z63_MOV_CODEC_ROW_BYTES;
    if (!dst || !src || bytes != Z63_MOV_CODEC_TABLE_BYTES ||
        !z63_mov_grade_valid(grade) || !guest_name_address ||
        z63_mov_get_le64(src + key_offset) != Z63_MOV_FILE_TYPE_PRORES_422) {
        return false;
    }
    if (dst != src) {
        memcpy(dst, src, bytes);
    }
    z63_mov_put_le64(dst + key_offset + 8, guest_name_address);
    return true;
}


/*
 * Copy all 12 native 24-byte rows, preserving each row's non-rate fields.
 * The native rate is a u64 at +0x10, in bits/s, and is quantized to 10 Mibit/s.
 * Scaled values are rounded to the nearest whole Mibit/s, matching the
 * NLoader rate-table conversion. Validation completes before dst is modified.
 */
static inline bool z63_mov_rate_table_clone(uint8_t *dst, const uint8_t *src,
                                             size_t bytes, uint32_t grade)
{
    static const uint32_t numerator[Z63_MOV_GRADE_COUNT] = {220, 147, 102, 45};
    const uint32_t denominator = 220;

    if (!dst || !src || bytes != Z63_MOV_RATE_TABLE_BYTES ||
        !z63_mov_grade_valid(grade)) {
        return false;
    }
    for (unsigned row = 0; row < Z63_MOV_RATE_ROWS; row++) {
        uint64_t rate = z63_mov_get_le64(src + row * Z63_MOV_RATE_ROW_BYTES +
                                         Z63_MOV_RATE_VALUE_OFFSET);
        uint64_t whole = rate / Z63_MOV_MIBIT;
        if (!rate || rate % Z63_MOV_STOCK_RATE_QUANTUM ||
            whole > (UINT64_MAX - denominator / 2) / numerator[grade]) {
            return false;
        }
    }

    if (dst != src) {
        memcpy(dst, src, bytes);
    }
    if (grade == Z63_MOV_GRADE_HQ) {
        return true;
    }
    for (unsigned row = 0; row < Z63_MOV_RATE_ROWS; row++) {
        uint8_t *field = dst + row * Z63_MOV_RATE_ROW_BYTES +
                         Z63_MOV_RATE_VALUE_OFFSET;
        uint64_t whole = z63_mov_get_le64(field) / Z63_MOV_MIBIT;
        uint64_t scaled = (whole * numerator[grade] + denominator / 2) /
                          denominator;
        z63_mov_put_le64(field, scaled * Z63_MOV_MIBIT);
    }
    return true;
}

/*
 * Copy the stock 0x56-byte sample description and update its variant fields.
 * FourCCs are apch/apcn/apcs/apco. compressorname is a Pascal string at
 * 0x31, with 32 bytes at 0x32..0x51; unused bytes are zero-filled.
 */
static inline bool z63_mov_description_clone(uint8_t *dst, const uint8_t *stock,
                                              size_t bytes, uint32_t grade)
{
    static const uint8_t stock_fourcc[4] = {'a', 'p', 'c', 'h'};
    const char *name;
    size_t name_len = 0;
    const size_t name_capacity = Z63_MOV_DESC_NAME_LAST -
                                 Z63_MOV_DESC_NAME_OFFSET + 1;

    if (!dst || !stock || bytes != Z63_MOV_DESCRIPTION_BYTES ||
        !z63_mov_grade_valid(grade) ||
        memcmp(stock + Z63_MOV_DESC_FOURCC_OFFSET, stock_fourcc,
               sizeof(stock_fourcc)) != 0 ||
        stock[Z63_MOV_DESC_NAME_LENGTH_OFFSET] > name_capacity) {
        return false;
    }
    name = z63_mov_encoder_name[grade];
    while (name[name_len]) {
        name_len++;
    }
    if (name_len > name_capacity) {
        return false;
    }

    if (dst != stock) {
        memcpy(dst, stock, bytes);
    }
    dst[Z63_MOV_DESC_FOURCC_OFFSET + 3] = z63_mov_fourcc_tail[grade];
    dst[Z63_MOV_DESC_NAME_LENGTH_OFFSET] = (uint8_t)name_len;
    memset(dst + Z63_MOV_DESC_NAME_OFFSET, 0, name_capacity);
    memcpy(dst + Z63_MOV_DESC_NAME_OFFSET, name, name_len);
    return true;
}

enum Z63MovMenuStage {
    Z63_MOV_MENU_CONFIGURE,
    Z63_MOV_MENU_OPEN,
    Z63_MOV_MENU_PAGE,
    Z63_MOV_MENU_QUERY,
    Z63_MOV_MENU_SELECT,
    Z63_MOV_MENU_FAULT,
};

enum Z63MovReply {
    Z63_MOV_REPLY_OK,
    Z63_MOV_REPLY_BUSY,
    Z63_MOV_REPLY_DEFERRED,
    Z63_MOV_REPLY_CAPABILITY,
    Z63_MOV_REPLY_STATE,
    Z63_MOV_REPLY_ERROR,
};

enum {
    Z63_MOV_FLAG_ENABLED = 1u,
    Z63_MOV_FLAG_RECORDING = 2u,
    Z63_MOV_FLAG_REVOKED = 4u,
    Z63_MOV_FLAG_FAULT = 8u,
};

struct Z63MovStatus {
    uint32_t abi;
    uint32_t bytes;
    uint32_t grades;
    uint32_t selected;
    uint32_t flags;
    uint32_t movies;
    uint32_t fault;
    uint32_t revision;
};

struct Z63MovMenu {
    enum Z63MovMenuStage stage;
    uint64_t binding;
    uint32_t selected;
    uint32_t desired;
    uint32_t flags;
    uint32_t revision;
    bool available;
    bool last_select_applied;
    bool awaiting_select_status;
};

static inline void z63_mov_menu_init(struct Z63MovMenu *menu)
{
    if (!menu) {
        return;
    }
    memset(menu, 0, sizeof(*menu));
    menu->stage = Z63_MOV_MENU_CONFIGURE;
}

static inline bool z63_mov_status_valid(const struct Z63MovStatus *status)
{
    return status && status->abi == 1u && status->bytes == sizeof(*status) &&
           status->grades == Z63_MOV_GRADE_COUNT &&
           z63_mov_grade_valid(status->selected);
}

static inline void z63_mov_menu_take_status(struct Z63MovMenu *menu,
                                             const struct Z63MovStatus *status)
{
    menu->selected = status->selected;
    menu->flags = status->flags;
    menu->revision = status->revision;
    menu->available = menu->binding && (status->flags & Z63_MOV_FLAG_ENABLED);
}

/*
 * Advance on copied asynchronous service replies. BUSY retries the same
 * operation; SELECT BUSY/STATE/CAPABILITY discards that request and returns
 * to QUERY, so stale UI input is never queued for later recording shutdown.
 */
static inline bool z63_mov_menu_reply(struct Z63MovMenu *menu,
                                       enum Z63MovReply reply,
                                       uint64_t binding,
                                       const struct Z63MovStatus *status)
{
    if (!menu || menu->stage == Z63_MOV_MENU_FAULT) {
        return false;
    }
    if (reply == Z63_MOV_REPLY_DEFERRED) {
        return menu->stage == Z63_MOV_MENU_SELECT;
    }
    if (reply == Z63_MOV_REPLY_BUSY) {
        if (menu->stage == Z63_MOV_MENU_SELECT) {
            menu->last_select_applied = false;
            menu->awaiting_select_status = false;
            menu->stage = Z63_MOV_MENU_QUERY;
        }
        return true;
    }
    if (menu->stage == Z63_MOV_MENU_OPEN &&
        (reply == Z63_MOV_REPLY_CAPABILITY || reply == Z63_MOV_REPLY_STATE)) {
        menu->binding = 0;
        menu->available = false;
        menu->stage = Z63_MOV_MENU_PAGE;
        return true;
    }
    if (menu->stage == Z63_MOV_MENU_SELECT &&
        (reply == Z63_MOV_REPLY_CAPABILITY || reply == Z63_MOV_REPLY_STATE)) {
        menu->last_select_applied = false;
        menu->awaiting_select_status = false;
        menu->stage = Z63_MOV_MENU_QUERY;
        return true;
    }
    if (reply != Z63_MOV_REPLY_OK) {
        menu->stage = Z63_MOV_MENU_FAULT;
        return false;
    }

    switch (menu->stage) {
    case Z63_MOV_MENU_CONFIGURE:
        menu->stage = Z63_MOV_MENU_OPEN;
        return true;
    case Z63_MOV_MENU_OPEN:
        if (!binding) {
            menu->stage = Z63_MOV_MENU_FAULT;
            return false;
        }
        menu->binding = binding;
        menu->available = true;
        menu->stage = Z63_MOV_MENU_PAGE;
        return true;
    case Z63_MOV_MENU_PAGE:
        menu->stage = Z63_MOV_MENU_QUERY;
        return true;
    case Z63_MOV_MENU_QUERY:
        if (!z63_mov_status_valid(status)) {
            menu->stage = Z63_MOV_MENU_FAULT;
            return false;
        }
        z63_mov_menu_take_status(menu, status);
        if (menu->awaiting_select_status) {
            menu->last_select_applied = menu->selected == menu->desired;
            menu->awaiting_select_status = false;
        }
        return true;
    case Z63_MOV_MENU_SELECT:
        /* SELECT acknowledges the request; QUERY confirms its effect. */
        menu->stage = Z63_MOV_MENU_QUERY;
        return true;
    case Z63_MOV_MENU_FAULT:
        break;
    }
    menu->stage = Z63_MOV_MENU_FAULT;
    return false;
}

/* Called only after the UI event poll validates event id and revision. */
static inline bool z63_mov_menu_select(struct Z63MovMenu *menu,
                                        uint32_t grade)
{
    if (!menu || menu->stage != Z63_MOV_MENU_QUERY || !menu->available ||
        !z63_mov_grade_valid(grade) || !(menu->flags & Z63_MOV_FLAG_ENABLED) ||
        (menu->flags & (Z63_MOV_FLAG_RECORDING | Z63_MOV_FLAG_REVOKED |
                        Z63_MOV_FLAG_FAULT))) {
        return false;
    }
    menu->desired = grade;
    menu->last_select_applied = false;
    menu->awaiting_select_status = true;
    menu->stage = Z63_MOV_MENU_SELECT;
    return true;
}

#endif /* HW_ARM_NIKON_Z63_MOV_MENU_H */
