/*
 * Nikon Z 6III -- EVF Eye Proximity Sensor (ROHM RPR-0521RS on I2C bank 3
 * addr 0x38 + EXPEED GPIO port 3 bit 13 / EXT_INT_13, resource 0x2c).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Firmware evidence (Z6III C2.00, EYEDEV driver 0x40c93384..0x40c93f94):
 *   - I2C bank 3 (handle 5), 7-bit slave address 0x38:
 *     * 0x40c93d64 writes 4 init tables from 0x421144a8:
 *       reg 0x41 (3B), reg 0x4a (5B), reg 0x53 (2B), reg 0x41 (1B).
 *     * 0x40c93bac reads 2 bytes from reg 0x44 (PS_DATA_LSB/MSB).
 *   - EXPEED GPIO resource 0x2c (pin descriptor 0xa028092d8 = {0x2c, port 3,
 *     bit 13}, EXT_INT_13):
 *     * 0x40c93544 installs EXT_INT_13 callback 0x40c93e28.
 *     * 0x40c93aa8 / 0x40c936f8 reads GPIO port 3 bit 13 via sub_40C15BFC:
 *       active-low (0 = eye near -> EVF, 1 = eye far -> Rear LCD).
 */

#ifndef HW_ARM_NIKON_Z63_EVF_H
#define HW_ARM_NIKON_Z63_EVF_H

#define Z63_EYE_I2C_BANK    3
#define Z63_EYE_I2C_ADDR    0x38
#define Z63_EYE_GPIO_WORD   0x00c   /* GPIO_TOP port 3 */
#define Z63_EYE_GPIO_BIT    13      /* resource 0x2c, EXT_INT_13 */

#define Z63_RPR_SYS_CTRL    0x40
#define Z63_RPR_MODE_CTRL   0x41
#define Z63_RPR_PS_DATA_L   0x44
#define Z63_RPR_PS_DATA_H   0x45
#define Z63_RPR_INT_REG     0x4a
#define Z63_RPR_MFG_ID      0x92

typedef struct Z63EvfEye {
    bool eye_near;                  /* false = LCD (default), true = EVF */
    bool selected;
    bool ptr_set;
    uint8_t ptr;
    uint8_t regs[256];
    uint64_t i2c_writes;
    uint64_t i2c_reads;
    uint64_t transitions;
    uint64_t extint_edges;
} Z63EvfEye;

static uint16_t z63_evf_ps_data(const Z63EvfEye *e)
{
    return e->eye_near ? 0x0fffu : 0x0010u;
}

static void z63_evf_reset(Z63EvfEye *e)
{
    bool near = e->eye_near;
    memset(e, 0, sizeof(*e));
    e->eye_near = near;
    e->regs[Z63_RPR_SYS_CTRL] = 0x0a;   /* RPR-0521RS part ID */
    e->regs[Z63_RPR_MFG_ID] = 0xe0;     /* ROHM manufacturer ID */
}

static void z63_evf_init(Z63EvfEye *e)
{
    e->eye_near = false;
    z63_evf_reset(e);
}

static bool z63_evf_i2c_start(Z63EvfEye *e, bool receive)
{
    e->selected = true;
    if (!receive) {
        e->ptr_set = false;
    }
    return true;
}

static bool z63_evf_i2c_write(Z63EvfEye *e, uint8_t byte)
{
    if (!e->selected) {
        return false;
    }
    if (!e->ptr_set) {
        e->ptr = byte;
        e->ptr_set = true;
        return true;
    }
    if (e->ptr != Z63_RPR_SYS_CTRL && e->ptr != Z63_RPR_MFG_ID &&
        e->ptr != Z63_RPR_PS_DATA_L && e->ptr != Z63_RPR_PS_DATA_H) {
        e->regs[e->ptr] = byte;
    }
    e->ptr++;
    e->i2c_writes++;
    return true;
}

static bool z63_evf_i2c_read(Z63EvfEye *e, uint8_t *byte)
{
    uint16_t ps;
    if (!e->selected) {
        return false;
    }
    ps = z63_evf_ps_data(e);
    if (e->ptr == Z63_RPR_PS_DATA_L) {
        *byte = ps & 0xffu;
    } else if (e->ptr == Z63_RPR_PS_DATA_H) {
        *byte = (ps >> 8) & 0x0fu;
    } else if (e->ptr == Z63_RPR_INT_REG) {
        *byte = e->regs[e->ptr] | (e->eye_near ? 0x80u : 0x00u);
    } else {
        *byte = e->regs[e->ptr];
    }
    e->ptr++;
    e->i2c_reads++;
    return true;
}

static void z63_evf_i2c_stop(Z63EvfEye *e)
{
    e->selected = false;
}

static uint16_t z63_evf_gpio_word(const Z63EvfEye *e, uint16_t value)
{
    /* Active-low: 0 = eye near (EVF), 1 = eye far (Rear LCD). */
    bool level = !e->eye_near;
    return (value & ~(1u << Z63_EYE_GPIO_BIT)) | (level << Z63_EYE_GPIO_BIT);
}

#endif /* HW_ARM_NIKON_Z63_EVF_H */
