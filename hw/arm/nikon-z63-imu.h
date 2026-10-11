/*
 * Nikon Z 6III -- the posture sensor on I2C bank 3, and the bus's router.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The posture service (task POSTSERV, 0x40c8945c) reads the body's
 * orientation. Its constructor (sub_40C8A214) takes bus handle 7 -- bank 3,
 * 0x00030080 -- and sets 0xa02f84e1c = 1, which selects the second of the
 * two sensors the code supports: slave 0x68, read as "write 0x1f, repeated
 * START, read six bytes" (sub_40C8ACA4), three big-endian 16-bit axes
 * scaled by 1/16384 g. The other branch, slave 0x1d with 1/1024 g, is the
 * MMA8452Q path ../n-research/z8-qemu modelled on the Z 8, where a strap
 * GPIO chose between them; this image hard-codes the 0x68 one. Before
 * sampling, the task writes its configuration one register at a time
 * through sub_40C8C798 (bank select 0x76, then 0x7c, 0x7a, 0x13, 0x11,
 * 0x4c, 3, 4, 5, 0x51..0x53, 0x50, 0x4e), and it only needs each write
 * ACKed. Those addresses and the 0x1f data block are an InvenSense
 * ICM-426xx's bank-0 map, so that is what this answers to.
 *
 * What is modelled -- a declared, compatible subset, not the body's part:
 * a 128-byte register file per bank (0x76 selects among eight), writes
 * stored with a pointer that auto-increments, reads returning the file,
 * and the accelerometer block at 0x1f..0x24 filled from a milligravity
 * input, converted at 16384 LSB/g. The default input, like the Z 8 model's,
 * is a body at rest with 1 g along Z (-machine imu-mg=x:y:z to change it;
 * qom-set works at run time). WHO_AM_I (0x75) answers 0x47, the ICM-42688-P
 * value, which nothing has been seen to read. No interrupt, FIFO, gyro or
 * self-test behaviour.
 *
 * Every other bank/address NACKs, as an empty bus does, and is named once.
 */

#ifndef HW_ARM_NIKON_Z63_IMU_H
#define HW_ARM_NIKON_Z63_IMU_H

#define Z63_IMU_BANK      3
#define Z63_IMU_ADDRESS   0x68
#define Z63_IMU_LSB_PER_G 16384

typedef struct Z63Imu {
    uint8_t regs[8][128];
    unsigned bank_sel;
    uint8_t pointer;
    bool selected, receive, pointer_set;
    int32_t mg[3];
    bool mg_set;                    /* -machine imu-mg= given */
    uint64_t writes, reads;
    uint8_t nack_reported[Z63_I2C_BANKS][128 / 8];
} Z63Imu;

static void z63_imu_fill(Z63Imu *m)
{
    for (unsigned i = 0; i < 3; i++) {
        int64_t v = (int64_t)m->mg[i] * Z63_IMU_LSB_PER_G / 1000;
        int16_t s = v > INT16_MAX ? INT16_MAX : v < INT16_MIN ? INT16_MIN : v;

        m->regs[0][0x1f + 2 * i] = (uint16_t)s >> 8;
        m->regs[0][0x20 + 2 * i] = (uint16_t)s;
    }
}

static bool z63_imu_start(void *opaque, unsigned bank, uint16_t address,
                          bool receive, bool repeated)
{
    Z63Imu *m = opaque;

    if (bank != Z63_IMU_BANK || address != Z63_IMU_ADDRESS) {
        if (address < 128 &&
            !(m->nack_reported[bank][address / 8] & (1u << (address % 8)))) {
            m->nack_reported[bank][address / 8] |= 1u << (address % 8);
            error_report("Z63_I2C: bank %u, address 0x%02x: no device -- "
                         "NACK (see nikon-z63-imu.h)", bank, address);
        }
        return false;
    }
    m->selected = true;
    m->receive = receive;
    if (!receive) {
        m->pointer_set = false;
    }
    if (receive) {
        z63_imu_fill(m);
    }
    return true;
}

static bool z63_imu_write(void *opaque, unsigned bank, uint8_t byte)
{
    Z63Imu *m = opaque;

    if (!m->selected) {
        return false;
    }
    if (!m->pointer_set) {
        m->pointer = byte & 0x7f;
        m->pointer_set = true;
        return true;
    }
    if (m->pointer == 0x76) {
        m->bank_sel = byte & 7;
    }
    m->regs[m->pointer == 0x76 ? 0 : m->bank_sel][m->pointer] = byte;
    m->pointer = (m->pointer + 1) & 0x7f;
    m->writes++;
    return true;
}

static bool z63_imu_read(void *opaque, unsigned bank, uint8_t *byte)
{
    Z63Imu *m = opaque;

    if (!m->selected) {
        return false;
    }
    *byte = m->regs[m->bank_sel][m->pointer];
    m->pointer = (m->pointer + 1) & 0x7f;
    m->reads++;
    return true;
}

static void z63_imu_stop(void *opaque, unsigned bank)
{
    Z63Imu *m = opaque;

    m->selected = false;
}

/* "x:y:z" in milligravity. */
static bool z63_imu_set_mg(Z63Imu *m, const char *text, Error **errp)
{
    g_auto(GStrv) parts = g_strsplit_set(text ? text : "", ":,", -1);
    int64_t v[3];

    if (g_strv_length(parts) != 3) {
        error_setg(errp, "imu-mg wants x:y:z in milligravity");
        return false;
    }
    for (unsigned i = 0; i < 3; i++) {
        if (qemu_strtoi64(parts[i], NULL, 0, &v[i]) ||
            v[i] < -16000 || v[i] > 16000) {
            error_setg(errp, "imu-mg: '%s' is not a value in -16000..16000",
                       parts[i]);
            return false;
        }
    }
    for (unsigned i = 0; i < 3; i++) {
        m->mg[i] = v[i];
    }
    m->mg_set = true;
    z63_imu_fill(m);
    return true;
}

static const Z63I2cEndpoint z63_imu_endpoint = {
    .start = z63_imu_start,
    .write = z63_imu_write,
    .read = z63_imu_read,
    .stop = z63_imu_stop,
};

static void z63_imu_init(Z63Imu *m)
{
    m->regs[0][0x75] = 0x47;
    if (!m->mg_set) {
        m->mg[2] = 1000;
    }
    z63_imu_fill(m);
}

#endif /* HW_ARM_NIKON_Z63_IMU_H */
