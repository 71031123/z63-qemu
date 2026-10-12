/*
 * Nikon Z 6III -- the body's buttons, as the real MCU reads them.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * With mcu-image= the body MCU's own switch service builds the key report
 * the EXPEED decodes (family 2 kind 1, sub_8043C2C; decoded by the EXPEED's
 * sub_41011850 into the ID_SW0/1/2 banks of the name table at 0x42b8b27c).
 * The MCU reads its buttons from two places:
 *
 *   - GPIO pins, through pin tables in its flash (sub_803BA3C / table
 *     0x8057adc, sub_803B914 / 0x8057b0c, sub_803B9F4 / 0x8057b3c), each
 *     entry a pin id ((port << 4) | pin) and an active level (0 for all
 *     used here): the shutter's half press PG1 and full press PG13, the
 *     10-pin remote's PG14/PG15, AF-ON PG2, ISO PC2, AF-ON (vertical) PF6,
 *     the 10-pin Fn PB11;
 *   - the two I2C button expanders (nikon-z63-stm32.h): word 0x200141c0
 *     from one, word 0x200141c4 from the other (sub_803D998, sub_803DA14),
 *     a bit per button, active low.
 *
 * Bit -> switch, followed through the switch service: the 61-row table at
 * 0x8056cf8 turns word bits into per-button bytes (sub_803D6F8), those
 * become the report's bytes (sub_804388C; the two selectors through the
 * direction encoder sub_8044348), and the EXPEED's decoder names each byte.
 * At run time the key task (sub_8044960) maps each expander bit to a key
 * byte through the tables at 0x80578be (0x22) and 0x80578d6 (0x23); for
 * 0x23 those tables, not the power-on words, give the names below (MENU is
 * key byte 37 = 0x23 bit 6, which the report carries at 0x43).
 *
 * Without this every one of those inputs read 0 -- every button held,
 * among them MENU, PLAY, OK, DELETE, i and the movie-record button -- and
 * the shutter fully pressed. The board now holds them released (1) from
 * machine init, and presses them by name: -machine mcu-keys=, qom-set
 * /machine mcu-keys at run time, or the display window's keyboard.
 * mcu-pins= still overrides any pin afterwards.
 */

#ifndef HW_ARM_NIKON_Z63_MCUKEYS_H
#define HW_ARM_NIKON_Z63_MCUKEYS_H

typedef struct Z63McuKey {
    const char *name;
    uint8_t expander;           /* I2C address, or 0 for a GPIO pin */
    uint8_t port, bit;          /* GPIO port 0..10 and pin, or expander bit */
    const char *also;           /* pressed with it ("full" holds "half") */
} Z63McuKey;

static const Z63McuKey z63_mcu_key_map[] = {
    /* GPIO, active low */
    { "half",         0, 6, 1 },            /* PG1  RELEASE_HALF */
    { "full",         0, 6, 13, "half" },   /* PG13 RELEASE_ON */
    { "af-on",        0, 6, 2 },            /* PG2  AF_ON */
    { "iso",          0, 2, 2 },            /* PC2  ISO */
    /* expander 0x23 (word 0x200141c4 at power-on) */
    { "ss-center",    0x23, 0, 0 },
    { "ss-down",      0x23, 0, 1 },
    { "ss-right",     0x23, 0, 2 },
    { "ss-up",        0x23, 0, 3 },
    { "ss-left",      0x23, 0, 4 },
    { "play",         0x23, 0, 5 },
    { "menu",         0x23, 0, 6 },
    { "i",            0x23, 0, 7 },
    { "disp",         0x23, 0, 8 },
    { "release-mode", 0x23, 0, 9 },
    { "ok",           0x23, 0, 11 },
    { "left",         0x23, 0, 12 },
    { "down",         0x23, 0, 13 },
    { "right",        0x23, 0, 14 },
    { "up",           0x23, 0, 15 },
    { "zoom-out",     0x23, 0, 16 },        /* THUMBNAIL */
    { "zoom-in",      0x23, 0, 17 },        /* ZOOM */
    { "delete",       0x23, 0, 18 },
    /* expander 0x22 (word 0x200141c0 at power-on). These names are the
     * power-on path's; the run-time table at 0x80578be sends bits 9..13 to
     * key bytes 63, 36, 35, 9, 45, which have not been followed to the
     * EXPEED's names yet. */
    { "illuminate",   0x22, 0, 2 },
    { "movie",        0x22, 0, 3 },         /* movie-record button */
    { "fn-v",         0x22, 0, 9 },         /* FUNCTION_VPOS */
    { "fn2",          0x22, 0, 10 },
    { "fn",           0x22, 0, 11 },
    { "exp-comp",     0x22, 0, 12 },
};

/* The GPIO inputs that must idle released: the keys above and the 10-pin
 * remote's half/full press and Fn, and the vertical AF-ON. */
static const uint8_t z63_mcu_key_idle_pins[][2] = {
    { 6, 1 }, { 6, 13 }, { 6, 2 }, { 2, 2 },
    { 6, 14 }, { 6, 15 }, { 1, 11 }, { 5, 6 },
};

static void z63_mcukey_drive(Z63Stm32 *m, const Z63McuKey *k, bool down)
{
    if (k->expander) {
        z63_stm32_expander_set(m, k->expander, k->bit, down);
    } else {
        z63_stm32_gpio_drive(&m->gpio[k->port], k->bit, !down);
    }
}

static const Z63McuKey *z63_mcukey_find(const char *name)
{
    for (size_t i = 0; i < ARRAY_SIZE(z63_mcu_key_map); i++) {
        if (!strcmp(z63_mcu_key_map[i].name, name)) {
            return &z63_mcu_key_map[i];
        }
    }
    return NULL;
}

static void z63_mcukeys_init(Z63Stm32 *m)
{
    for (size_t i = 0; i < ARRAY_SIZE(z63_mcu_key_idle_pins); i++) {
        z63_stm32_gpio_drive(&m->gpio[z63_mcu_key_idle_pins[i][0]],
                             z63_mcu_key_idle_pins[i][1], 1);
    }
}

/* Hold exactly the named keys (':'-separated; empty releases all). */
static bool z63_mcukeys_set(Z63Stm32 *m, const char *list, Error **errp)
{
    g_auto(GStrv) names = g_strsplit_set(list ? list : "", ":,", -1);
    bool held[ARRAY_SIZE(z63_mcu_key_map)] = { false };

    for (char **n = names; *n; n++) {
        const Z63McuKey *k;

        if (!**n) {
            continue;
        }
        k = z63_mcukey_find(*n);
        if (!k) {
            error_setg(errp, "mcu-keys: unknown key '%s'", *n);
            return false;
        }
        held[k - z63_mcu_key_map] = true;
        if (k->also) {
            held[z63_mcukey_find(k->also) - z63_mcu_key_map] = true;
        }
    }
    for (size_t i = 0; i < ARRAY_SIZE(z63_mcu_key_map); i++) {
        z63_mcukey_drive(m, &z63_mcu_key_map[i], held[i]);
    }
    error_report("Z63_MCUKEYS: held: %s", list && *list ? list : "(none)");
    return true;
}

/*
 * The shutter button's two contacts reach the EXPEED as well, not only the
 * MCU. The RTOS's runtime line descriptors (0xa02dc3dd8 + 8 * (INTID - 55),
 * installed by sub_40C15DFC) put EXT_INT_4 (INTID 59) on pin 35 = GPIO
 * port 3 bit 4 and EXT_INT_5 (INTID 60) on pin 36 = port 3 bit 5, both
 * mode 2 (each edge, the ISR sub_40C16194.. re-reading the pin) and both
 * with callback sub_40FC7CDC(pin, level). That callback takes the pin in
 * 0xa03d8a910 as the half press -- level 1 starts it, sub_40FC4140(0) --
 * and the pin in 0xa03d8a914 as the full press, which with half already
 * held releases the shutter, sub_40FC4140(1). The MCU's key report alone
 * (family 2 kind 1, SW0 bit 30) shows the press on screen but releases
 * nothing. ../z9-qemu (WonderLantern, GPL-2.0-or-later) drives the same
 * pair on the Z 9 -- bank 3 bits 4 and 5, INTIDs 59 and 60, high while
 * closed -- through its capture-gpio model.
 *
 * DECLARED: that the button closes these alongside the MCU's PG1 and PG13,
 * high while closed (the pin descriptors' active-level byte +12 is 1, and
 * sub_40FC7CDC treats a 1 as pressed). Contact bounce and the order in
 * which the two halves close are not modelled. The contacts follow PG1 and
 * PG13 as driven, so mcu-keys=, the keyboard and mcu-pins= all reach them.
 */
#define Z63_RELEASE_HALF_BIT    4       /* EXPEED port 3, EXT_INT_4 */
#define Z63_RELEASE_FULL_BIT    5       /* EXPEED port 3, EXT_INT_5 */

static uint16_t z63_mcukeys_contacts(Z63Stm32 *m)
{
    Z63Stm32Gpio *g = &m->gpio[6];      /* port G */
    uint16_t closed = g->driven & ~g->level;

    return (((closed >> 1) & 1) << Z63_RELEASE_HALF_BIT) |
           (((closed >> 13) & 1) << Z63_RELEASE_FULL_BIT);
}

/* The display window's keyboard. */
static void z63_mcukeys_kbd(Z63Stm32 *m, int qcode, bool down)
{
    static const struct { int qcode; const char *name; } map[] = {
        { Q_KEY_CODE_UP, "up" }, { Q_KEY_CODE_DOWN, "down" },
        { Q_KEY_CODE_LEFT, "left" }, { Q_KEY_CODE_RIGHT, "right" },
        { Q_KEY_CODE_RET, "ok" }, { Q_KEY_CODE_KP_ENTER, "ok" },
        { Q_KEY_CODE_M, "menu" }, { Q_KEY_CODE_P, "play" },
        { Q_KEY_CODE_BACKSPACE, "delete" }, { Q_KEY_CODE_DELETE, "delete" },
        { Q_KEY_CODE_H, "half" }, { Q_KEY_CODE_SPC, "full" },
        { Q_KEY_CODE_D, "disp" }, { Q_KEY_CODE_I, "i" },
        { Q_KEY_CODE_F1, "fn" }, { Q_KEY_CODE_F2, "fn2" },
        { Q_KEY_CODE_R, "movie" }, { Q_KEY_CODE_A, "af-on" },
        { Q_KEY_CODE_EQUAL, "zoom-in" }, { Q_KEY_CODE_MINUS, "zoom-out" },
        { Q_KEY_CODE_W, "ss-up" }, { Q_KEY_CODE_S, "ss-down" },
        { Q_KEY_CODE_Q, "ss-left" }, { Q_KEY_CODE_E, "ss-right" },
    };

    for (size_t i = 0; i < ARRAY_SIZE(map); i++) {
        if (map[i].qcode == qcode) {
            const Z63McuKey *k = z63_mcukey_find(map[i].name);

            z63_mcukey_drive(m, k, down);
            if (k->also) {
                z63_mcukey_drive(m, z63_mcukey_find(k->also), down);
            }
            return;
        }
    }
}

#endif /* HW_ARM_NIKON_Z63_MCUKEYS_H */
