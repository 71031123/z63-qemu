/* SPDX-License-Identifier: GPL-2.0-or-later
 * VMState migration/snapshot support for Nikon Z6III machine & embedded devices.
 * Preserves all register files, FIFOs, state machines, and virtual-clock timers
 * so hot snapshots (<0.5s restore) resume LiveView, keys, MENU, and capture
 * with 0 Z63_UNMAPPED and full fidelity.
 */
#ifndef HW_ARM_NIKON_Z63_VMSTATE_H
#define HW_ARM_NIKON_Z63_VMSTATE_H

#include "migration/vmstate.h"
#include "migration/qemu-file.h"

#define Z63_VMSTATE_MAGIC 0x5A363356U
#define Z63_VMSTATE_VER   4U

#define Z63_PUT_POD(f, x) qemu_put_buffer((f), (const uint8_t *)&(x), sizeof(x))
#define Z63_GET_POD(f, x) qemu_get_buffer((f), (uint8_t *)&(x), sizeof(x))

static void z63_vm_put_timer(QEMUFile *f, QEMUTimer *t)
{
    bool active = t && timer_pending(t);
    qemu_put_byte(f, active ? 1 : 0);
    if (active) {
        qemu_put_sbe64(f, timer_expire_time_ns(t));
    }
}

static void z63_vm_get_timer(QEMUFile *f, QEMUTimer *t)
{
    uint8_t active = qemu_get_byte(f);
    if (active) {
        int64_t exp = qemu_get_sbe64(f);
        if (t) {
            timer_mod_ns(t, exp);
        }
    } else if (t) {
        timer_del(t);
    }
}

static void z63_vm_put_regwin(QEMUFile *f, const Z63RegWindow *w)
{
    uint32_t n = (w->words && w->size) ? (w->size / 4) : 0;
    qemu_put_be32(f, n);
    if (n) {
        qemu_put_buffer(f, (const uint8_t *)w->words, (size_t)n * 4);
    }
}

static int z63_vm_get_regwin(QEMUFile *f, Z63RegWindow *w)
{
    uint32_t n = qemu_get_be32(f);
    uint32_t cap = (w->words && w->size) ? (w->size / 4) : 0;
    if (n != cap) {
        return -EINVAL;
    }
    if (n) {
        qemu_get_buffer(f, (uint8_t *)w->words, (size_t)n * 4);
    }
    return 0;
}

static void z63_vm_put_stm32(QEMUFile *f, Z63Stm32 *m)
{
    Z63_PUT_POD(f, m->rcc);
    Z63_PUT_POD(f, m->pwr_cr);
    Z63_PUT_POD(f, m->pwr_csr);
    Z63_PUT_POD(f, m->flash_acr);
    Z63_PUT_POD(f, m->flash_cr);
    Z63_PUT_POD(f, m->flash_sr);
    Z63_PUT_POD(f, m->flash_optcr);
    Z63_PUT_POD(f, m->flash_optcr1);
    Z63_PUT_POD(f, m->flash_key);
    Z63_PUT_POD(f, m->flash_ignored_named);

    for (unsigned p = 0; p < Z63_STM32_GPIO_PORTS; p++) {
        Z63Stm32Gpio *g = &m->gpio[p];
        Z63_PUT_POD(f, g->moder);
        Z63_PUT_POD(f, g->otyper);
        Z63_PUT_POD(f, g->ospeedr);
        Z63_PUT_POD(f, g->pupdr);
        Z63_PUT_POD(f, g->odr);
        Z63_PUT_POD(f, g->lckr);
        Z63_PUT_POD(f, g->afr);
        Z63_PUT_POD(f, g->driven);
        Z63_PUT_POD(f, g->level);
    }

    z63_vm_put_timer(f, m->shutter.timer);
    Z63_PUT_POD(f, m->shutter.pos);
    Z63_PUT_POD(f, m->shutter.dir);
    Z63_PUT_POD(f, m->shutter.driven_ns);
    Z63_PUT_POD(f, m->shutter.steps);
    Z63_PUT_POD(f, m->shutter.curtain_state);
    Z63_PUT_POD(f, m->shutter.actuations);
    Z63_PUT_POD(f, m->shutter.front_curtain_ns);
    Z63_PUT_POD(f, m->shutter.rear_curtain_ns);
    Z63_PUT_POD(f, m->shutter.last_exposure_ns);
    Z63_PUT_POD(f, m->shutter.last_ccr1);
    Z63_PUT_POD(f, m->shutter.last_ccr3);

    Z63_PUT_POD(f, m->syscfg);

    for (unsigned i = 0; i < Z63_STM32_SPI_N; i++) {
        Z63Stm32Spi *sp = &m->spi[i];
        Z63_PUT_POD(f, sp->r);
        Z63_PUT_POD(f, sp->seen);
        Z63_PUT_POD(f, sp->dr);
        Z63_PUT_POD(f, sp->words_out);
        Z63_PUT_POD(f, sp->words_in);
        Z63_PUT_POD(f, sp->enables);
        Z63_PUT_POD(f, sp->tx_owed);
        z63_vm_put_timer(f, sp->tx_timer);
    }

    for (unsigned i = 0; i < ARRAY_SIZE(m->i2c_dev); i++) {
        Z63_PUT_POD(f, m->i2c_dev[i]);
    }
    for (unsigned i = 0; i < ARRAY_SIZE(m->i2c); i++) {
        struct Z63Stm32I2c *ic = &m->i2c[i];
        int32_t dev_idx = ic->dev ? (int32_t)(ic->dev - m->i2c_dev) : -1;
        qemu_put_sbe32(f, dev_idx);
        Z63_PUT_POD(f, ic->last_sent);
        Z63_PUT_POD(f, ic->sh);
        Z63_PUT_POD(f, ic->sh_full);
        Z63_PUT_POD(f, ic->cr1);
        Z63_PUT_POD(f, ic->cr2);
        Z63_PUT_POD(f, ic->oar1);
        Z63_PUT_POD(f, ic->oar2);
        Z63_PUT_POD(f, ic->ccr);
        Z63_PUT_POD(f, ic->trise);
        Z63_PUT_POD(f, ic->fltr);
        Z63_PUT_POD(f, ic->sr1);
        Z63_PUT_POD(f, ic->sr2);
        Z63_PUT_POD(f, ic->dr);
        Z63_PUT_POD(f, ic->addr);
        Z63_PUT_POD(f, ic->sb_seen);
        Z63_PUT_POD(f, ic->addr_seen);
        Z63_PUT_POD(f, ic->selected);
        Z63_PUT_POD(f, ic->reading);
    }
    {
        int32_t dev_idx = m->fmpi2c.dev ? (int32_t)(m->fmpi2c.dev - m->i2c_dev) : -1;
        qemu_put_sbe32(f, dev_idx);
        Z63_PUT_POD(f, m->fmpi2c.cr1);
        Z63_PUT_POD(f, m->fmpi2c.cr2);
        Z63_PUT_POD(f, m->fmpi2c.oar1);
        Z63_PUT_POD(f, m->fmpi2c.oar2);
        Z63_PUT_POD(f, m->fmpi2c.timingr);
        Z63_PUT_POD(f, m->fmpi2c.timeoutr);
        Z63_PUT_POD(f, m->fmpi2c.isr);
        Z63_PUT_POD(f, m->fmpi2c.left);
        Z63_PUT_POD(f, m->fmpi2c.rxdr);
    }
    for (unsigned c = 0; c < 2; c++) {
        Z63_PUT_POD(f, m->dma[c].isr);
        for (unsigned st = 0; st < 8; st++) {
            Z63_PUT_POD(f, m->dma[c].s[st].cr);
            Z63_PUT_POD(f, m->dma[c].s[st].ndtr);
            Z63_PUT_POD(f, m->dma[c].s[st].par);
            Z63_PUT_POD(f, m->dma[c].s[st].m0ar);
            Z63_PUT_POD(f, m->dma[c].s[st].m1ar);
            Z63_PUT_POD(f, m->dma[c].s[st].fcr);
            Z63_PUT_POD(f, m->dma[c].s[st].cur_m);
            Z63_PUT_POD(f, m->dma[c].s[st].cur_p);
            Z63_PUT_POD(f, m->dma[c].s[st].ndtr_init);
            Z63_PUT_POD(f, m->dma[c].s[st].gen);
        }
    }
    Z63_PUT_POD(f, m->adc.r);
    Z63_PUT_POD(f, m->adc.ccr);
    Z63_PUT_POD(f, m->adc.input);

    Z63_PUT_POD(f, m->rtc);
    Z63_PUT_POD(f, m->rtc_base_s);
    Z63_PUT_POD(f, m->rtc_epoch_ns);
    Z63_PUT_POD(f, m->rtc_wpr);
    Z63_PUT_POD(f, m->rtc_running);
    Z63_PUT_POD(f, m->rtc_start_s);
}

static int z63_vm_get_stm32(QEMUFile *f, Z63Stm32 *m, uint32_t ver)
{
    Z63_GET_POD(f, m->rcc);
    Z63_GET_POD(f, m->pwr_cr);
    Z63_GET_POD(f, m->pwr_csr);
    Z63_GET_POD(f, m->flash_acr);
    Z63_GET_POD(f, m->flash_cr);
    Z63_GET_POD(f, m->flash_sr);
    Z63_GET_POD(f, m->flash_optcr);
    Z63_GET_POD(f, m->flash_optcr1);
    Z63_GET_POD(f, m->flash_key);
    Z63_GET_POD(f, m->flash_ignored_named);

    for (unsigned p = 0; p < Z63_STM32_GPIO_PORTS; p++) {
        Z63Stm32Gpio *g = &m->gpio[p];
        Z63_GET_POD(f, g->moder);
        Z63_GET_POD(f, g->otyper);
        Z63_GET_POD(f, g->ospeedr);
        Z63_GET_POD(f, g->pupdr);
        Z63_GET_POD(f, g->odr);
        Z63_GET_POD(f, g->lckr);
        Z63_GET_POD(f, g->afr);
        Z63_GET_POD(f, g->driven);
        Z63_GET_POD(f, g->level);
    }

    z63_vm_get_timer(f, m->shutter.timer);
    Z63_GET_POD(f, m->shutter.pos);
    Z63_GET_POD(f, m->shutter.dir);
    Z63_GET_POD(f, m->shutter.driven_ns);
    Z63_GET_POD(f, m->shutter.steps);
    Z63_GET_POD(f, m->shutter.curtain_state);
    Z63_GET_POD(f, m->shutter.actuations);
    Z63_GET_POD(f, m->shutter.front_curtain_ns);
    Z63_GET_POD(f, m->shutter.rear_curtain_ns);
    Z63_GET_POD(f, m->shutter.last_exposure_ns);
    Z63_GET_POD(f, m->shutter.last_ccr1);
    Z63_GET_POD(f, m->shutter.last_ccr3);
    m->shutter.saw_cycle_pos1 = false;
    m->shutter.curtain_done_until_ns = 0;

    Z63_GET_POD(f, m->syscfg);

    for (unsigned i = 0; i < Z63_STM32_SPI_N; i++) {
        Z63Stm32Spi *sp = &m->spi[i];
        Z63_GET_POD(f, sp->r);
        Z63_GET_POD(f, sp->seen);
        Z63_GET_POD(f, sp->dr);
        Z63_GET_POD(f, sp->words_out);
        Z63_GET_POD(f, sp->words_in);
        Z63_GET_POD(f, sp->enables);
        Z63_GET_POD(f, sp->tx_owed);
        z63_vm_get_timer(f, sp->tx_timer);
    }

    for (unsigned i = 0; i < ARRAY_SIZE(m->i2c_dev); i++) {
        Z63_GET_POD(f, m->i2c_dev[i]);
    }
    for (unsigned i = 0; i < ARRAY_SIZE(m->i2c); i++) {
        struct Z63Stm32I2c *ic = &m->i2c[i];
        int32_t dev_idx = qemu_get_sbe32(f);
        ic->dev = (dev_idx >= 0 && dev_idx < (int32_t)ARRAY_SIZE(m->i2c_dev))
                  ? &m->i2c_dev[dev_idx] : NULL;
        Z63_GET_POD(f, ic->last_sent);
        Z63_GET_POD(f, ic->sh);
        Z63_GET_POD(f, ic->sh_full);
        Z63_GET_POD(f, ic->cr1);
        Z63_GET_POD(f, ic->cr2);
        Z63_GET_POD(f, ic->oar1);
        Z63_GET_POD(f, ic->oar2);
        Z63_GET_POD(f, ic->ccr);
        Z63_GET_POD(f, ic->trise);
        Z63_GET_POD(f, ic->fltr);
        Z63_GET_POD(f, ic->sr1);
        Z63_GET_POD(f, ic->sr2);
        Z63_GET_POD(f, ic->dr);
        Z63_GET_POD(f, ic->addr);
        ic->addr &= 0x7fu;
        Z63_GET_POD(f, ic->sb_seen);
        Z63_GET_POD(f, ic->addr_seen);
        Z63_GET_POD(f, ic->selected);
        Z63_GET_POD(f, ic->reading);
    }
    {
        int32_t dev_idx = qemu_get_sbe32(f);
        m->fmpi2c.dev = (dev_idx >= 0 && dev_idx < (int32_t)ARRAY_SIZE(m->i2c_dev))
                        ? &m->i2c_dev[dev_idx] : NULL;
        Z63_GET_POD(f, m->fmpi2c.cr1);
        Z63_GET_POD(f, m->fmpi2c.cr2);
        Z63_GET_POD(f, m->fmpi2c.oar1);
        Z63_GET_POD(f, m->fmpi2c.oar2);
        Z63_GET_POD(f, m->fmpi2c.timingr);
        Z63_GET_POD(f, m->fmpi2c.timeoutr);
        Z63_GET_POD(f, m->fmpi2c.isr);
        Z63_GET_POD(f, m->fmpi2c.left);
        Z63_GET_POD(f, m->fmpi2c.rxdr);
    }
    for (unsigned c = 0; c < 2; c++) {
        Z63_GET_POD(f, m->dma[c].isr);
        for (unsigned st = 0; st < 8; st++) {
            Z63_GET_POD(f, m->dma[c].s[st].cr);
            Z63_GET_POD(f, m->dma[c].s[st].ndtr);
            Z63_GET_POD(f, m->dma[c].s[st].par);
            Z63_GET_POD(f, m->dma[c].s[st].m0ar);
            Z63_GET_POD(f, m->dma[c].s[st].m1ar);
            Z63_GET_POD(f, m->dma[c].s[st].fcr);
            Z63_GET_POD(f, m->dma[c].s[st].cur_m);
            Z63_GET_POD(f, m->dma[c].s[st].cur_p);
            Z63_GET_POD(f, m->dma[c].s[st].ndtr_init);
            if (ver >= 3U) {
                Z63_GET_POD(f, m->dma[c].s[st].gen);
            } else {
                m->dma[c].s[st].gen = 0;
            }
        }
    }
    for (unsigned i = 0; i < Z63_STM32_SPI_N; i++) {
        Z63Stm32Spi *sp = &m->spi[i];
        if (sp->tx_owed) {
            uint32_t par = z63_stm32_spi_base[i] + Z63_SPI_DR;
            sp->tx_gen = z63_stm32_dma_tx_gen(m, par);
            if (!sp->tx_gen) {
                sp->tx_owed = 0;
                if (sp->tx_timer) {
                    timer_del(sp->tx_timer);
                }
            }
        } else {
            sp->tx_gen = 0;
        }
    }
    Z63_GET_POD(f, m->adc.r);
    Z63_GET_POD(f, m->adc.ccr);
    Z63_GET_POD(f, m->adc.input);

    Z63_GET_POD(f, m->rtc);
    Z63_GET_POD(f, m->rtc_base_s);
    Z63_GET_POD(f, m->rtc_epoch_ns);
    Z63_GET_POD(f, m->rtc_wpr);
    Z63_GET_POD(f, m->rtc_running);
    Z63_GET_POD(f, m->rtc_start_s);
    return 0;
}

static int z63_vmstate_put(QEMUFile *f, void *pv, size_t size,
                           const VMStateField *field, JSONWriter *vmdesc)
{
    NikonZ63State *s = pv;

    qemu_put_be32(f, Z63_VMSTATE_MAGIC);
    qemu_put_be32(f, Z63_VMSTATE_VER);

    /* Core SoC register banks & scalars */
    Z63_PUT_POD(f, s->uart_reg);
    Z63_PUT_POD(f, s->uart_rx);
    Z63_PUT_POD(f, s->uart_rx_head);
    Z63_PUT_POD(f, s->uart_rx_count);
    Z63_PUT_POD(f, s->li_ready);
    Z63_PUT_POD(f, s->adc_control);
    Z63_PUT_POD(f, s->adc_timing);
    Z63_PUT_POD(f, s->adc_config);
    Z63_PUT_POD(f, s->adc_status);
    Z63_PUT_POD(f, s->adc_samples);
    Z63_PUT_POD(f, s->adc_input);
    Z63_PUT_POD(f, s->adc_threshold);
    Z63_PUT_POD(f, s->battery_level);
    Z63_PUT_POD(f, s->usb_pd);
    Z63_PUT_POD(f, s->dma_regs);
    Z63_PUT_POD(f, s->int_latch_value);
    Z63_PUT_POD(f, s->counter_value);
    Z63_PUT_POD(f, s->release_status);
    Z63_PUT_POD(f, s->reset_word);
    Z63_PUT_POD(f, s->cpustat_last);
    Z63_PUT_POD(f, s->gpio_config);
    Z63_PUT_POD(f, s->gpio_input_level);
    Z63_PUT_POD(f, s->gpio_input_level_set);
    Z63_PUT_POD(f, s->top_words);
    Z63_PUT_POD(f, s->cgn_words);
    Z63_PUT_POD(f, s->pctl_words);
    Z63_PUT_POD(f, s->seq_words);
    Z63_PUT_POD(f, s->seq_done);
    Z63_PUT_POD(f, s->cfg7_words);
    Z63_PUT_POD(f, s->emio_e0_words);
    Z63_PUT_POD(f, s->emio_e1_words);
    Z63_PUT_POD(f, s->emio_e2_words);
    Z63_PUT_POD(f, s->pair_a_words);
    Z63_PUT_POD(f, s->pair_b_words);
    Z63_PUT_POD(f, s->vpipe);
    Z63_PUT_POD(f, s->sib);
    Z63_PUT_POD(f, s->ddr_req_busy);
    Z63_PUT_POD(f, s->upk);
    Z63_PUT_POD(f, s->i2c_target);
    Z63_PUT_POD(f, s->evf_eye);
    Z63_PUT_POD(f, s->wires);
    Z63_PUT_POD(f, s->n_wires);
    Z63_PUT_POD(f, s->wires_parsed);
    Z63_PUT_POD(f, s->pwr.rails);
    Z63_PUT_POD(f, s->pwr.resume);
    Z63_PUT_POD(f, s->pwr.standby);
    Z63_PUT_POD(f, s->pwr.cycles);
    Z63_PUT_POD(f, s->pwr.standby_pending);
    Z63_PUT_POD(f, s->pwr.boot_settled);
    z63_vm_put_timer(f, s->pwr.settle_timer);
    z63_vm_put_timer(f, s->mcu_f1r3_timer);
    Z63_PUT_POD(f, s->mcu_f1r3_due_ns);
    Z63_PUT_POD(f, s->mcu_f1r3_frames);
    Z63_PUT_POD(f, s->mcu_f1r3_skip);
    z63_vm_put_timer(f, s->li_wait_timer);

    /* All Z63RegWindow backing arrays */
    z63_vm_put_regwin(f, &s->sensorif);
    z63_vm_put_regwin(f, &s->isp_apb_1a0);
    z63_vm_put_regwin(f, &s->wlsd_vendor);
    z63_vm_put_regwin(f, &s->top_sel);
    z63_vm_put_regwin(f, &s->stream154c);
    z63_vm_put_regwin(f, &s->dev199);
    z63_vm_put_regwin(f, &s->yuvcomp);
    z63_vm_put_regwin(f, &s->codecdec);
    for (unsigned i = 0; i < ARRAY_SIZE(s->ispfam); i++) {
        z63_vm_put_regwin(f, &s->ispfam[i]);
    }
    z63_vm_put_regwin(f, &s->aux);
    z63_vm_put_regwin(f, &s->vpipe_ctl);
    z63_vm_put_regwin(f, &s->exs1784);
    z63_vm_put_regwin(f, &s->blk15d8);
    for (unsigned i = 0; i < ARRAY_SIZE(s->dsp1c80); i++) {
        z63_vm_put_regwin(f, &s->dsp1c80[i]);
    }
    z63_vm_put_regwin(f, &s->dsp1b80);
    z63_vm_put_regwin(f, &s->blkfam);
    for (unsigned i = 0; i < ARRAY_SIZE(s->ispband); i++) {
        z63_vm_put_regwin(f, &s->ispband[i]);
    }
    z63_vm_put_regwin(f, &s->blk1524);
    z63_vm_put_regwin(f, &s->dev1cf);
    z63_vm_put_regwin(f, &s->codec);
    for (unsigned i = 0; i < ARRAY_SIZE(s->dev1cc); i++) {
        z63_vm_put_regwin(f, &s->dev1cc[i]);
    }
    z63_vm_put_regwin(f, &s->dev184);
    z63_vm_put_regwin(f, &s->rszhist);

    /* SIO & McuSpiLink */
    z63_vm_put_regwin(f, &s->sio.win);
    Z63_PUT_POD(f, s->sio.pio);
    Z63_PUT_POD(f, s->sio.sink_words);
    for (unsigned i = 0; i < Z63_SPI_INST; i++) {
        z63_vm_put_timer(f, s->sio.sink_timer[i]);
    }
    qemu_put_byte(f, s->mcu_spi_link ? 1 : 0);
    if (s->mcu_spi_link) {
        for (unsigned i = 0; i < Z63_STM32_SPI_N; i++) {
            Z63_PUT_POD(f, s->mcu_spi_link[i].words);
            Z63_PUT_POD(f, s->mcu_spi_link[i].frame);
            Z63_PUT_POD(f, s->mcu_spi_link[i].at);
            Z63_PUT_POD(f, s->mcu_spi_link[i].f1r3_seen);
            Z63_PUT_POD(f, s->mcu_spi_link[i].tx_gen);
        }
    }

    /* Real STM32 MCU */
    qemu_put_byte(f, s->real_mcu_built ? 1 : 0);
    if (s->real_mcu_built) {
        z63_vm_put_stm32(f, &s->real_mcu);
    }

    /* ExtInt */
    Z63_PUT_POD(f, s->extint.mask);
    Z63_PUT_POD(f, s->extint.r04);
    Z63_PUT_POD(f, s->extint.pending);
    Z63_PUT_POD(f, s->extint.r0c);
    Z63_PUT_POD(f, s->extint.polarity);
    Z63_PUT_POD(f, s->extint.edge);
    Z63_PUT_POD(f, s->extint.level);
    Z63_PUT_POD(f, s->extint.configured);

    /* Display & Scanout */
    Z63_PUT_POD(f, s->display.cplx_regs);
    Z63_PUT_POD(f, s->display.unit_regs);
    z63_vm_put_timer(f, s->scanout.timer);
    Z63_PUT_POD(f, s->scanout.width);
    Z63_PUT_POD(f, s->scanout.height);
    Z63_PUT_POD(f, s->scanout.unit);
    Z63_PUT_POD(f, s->scanout.evf_frames);
    Z63_PUT_POD(f, s->scanout.lcd_frames);
    Z63_PUT_POD(f, s->scanout.frames);
    Z63_PUT_POD(f, s->scanout.frames_fetched);
    Z63_PUT_POD(f, s->scanout.frames_video);
    Z63_PUT_POD(f, s->scanout.layer);
    Z63_PUT_POD(f, s->scanout.latched);
    Z63_PUT_POD(f, s->scanout.bank);

    /* GFX */
    Z63_PUT_POD(f, s->gfx.enable);
    Z63_PUT_POD(f, s->gfx.pending);
    Z63_PUT_POD(f, s->gfx.mode);
    Z63_PUT_POD(f, s->gfx.ring_base);
    Z63_PUT_POD(f, s->gfx.ring_size);
    Z63_PUT_POD(f, s->gfx.ring_on);
    Z63_PUT_POD(f, s->gfx.idle_regs);
    Z63_PUT_POD(f, s->gfx.header);
    Z63_PUT_POD(f, s->gfx.need);
    Z63_PUT_POD(f, s->gfx.got);
    Z63_PUT_POD(f, s->gfx.trailer);
    Z63_PUT_POD(f, s->gfx.payload);
    Z63_PUT_POD(f, s->gfx.bank);
    Z63_PUT_POD(f, s->gfx.written48);
    Z63_PUT_POD(f, s->gfx.selector);
    Z63_PUT_POD(f, s->gfx.set_up);
    Z63_PUT_POD(f, s->gfx.image_control);
    Z63_PUT_POD(f, s->gfx.stroke_cap);
    Z63_PUT_POD(f, s->gfx.stroke_join);
    Z63_PUT_POD(f, s->gfx.table_address);
    Z63_PUT_POD(f, s->gfx.tables);
    Z63_PUT_POD(f, s->gfx.color_tables);
    Z63_PUT_POD(f, s->gfx.color_written);
    Z63_PUT_POD(f, s->gfx.image_geometry);
    Z63_PUT_POD(f, s->gfx.image_matrix);
    Z63_PUT_POD(f, s->gfx.image_pending);
    Z63_PUT_POD(f, s->gfx.path_direction);
    Z63_PUT_POD(f, s->gfx.path_matrix);
    Z63_PUT_POD(f, s->gfx.path_paint_matrix);
    Z63_PUT_POD(f, s->gfx.path_paint_mask);
    Z63_PUT_POD(f, s->gfx.path_paint_valid);
    Z63_PUT_POD(f, s->gfx.glyph_translation);
    Z63_PUT_POD(f, s->gfx.path_controls);
    Z63_PUT_POD(f, s->gfx.path_glyph);
    Z63_PUT_POD(f, s->gfx.path_pending);
    Z63_PUT_POD(f, s->gfx.stroke_cap_valid);
    Z63_PUT_POD(f, s->gfx.stroke_join_valid);
    Z63_PUT_POD(f, s->gfx.inline_path_phase);
    Z63_PUT_POD(f, s->gfx.inline_path_end);
    Z63_PUT_POD(f, s->gfx.path_kind);
    Z63_PUT_POD(f, s->gfx.path_program);
    Z63_PUT_POD(f, s->gfx.clear_phase);
    Z63_PUT_POD(f, s->gfx.clear_geometry);
    Z63_PUT_POD(f, s->gfx.clear_color);
    Z63_PUT_POD(f, s->gfx.b_header);
    Z63_PUT_POD(f, s->gfx.b_reg);
    Z63_PUT_POD(f, s->gfx.b_pairs);
    Z63_PUT_POD(f, s->gfx.b_phase);
    Z63_PUT_POD(f, s->gfx.b_trailer);
    Z63_PUT_POD(f, s->gfx.b_regs);
    Z63_PUT_POD(f, s->gfx.ring_head);
    Z63_PUT_POD(f, s->gfx.descriptors);

    /* HDMAC */
    z63_vm_put_timer(f, s->hdmac.audio_timer);
    Z63_PUT_POD(f, s->hdmac.audio_blocks);
    Z63_PUT_POD(f, s->hdmac.audio_rx_bytes);
    Z63_PUT_POD(f, s->hdmac.audio_tx_blocks);
    Z63_PUT_POD(f, s->hdmac.audio_tx_bytes);
    Z63_PUT_POD(f, s->hdmac.audio_sine_pos);
    Z63_PUT_POD(f, s->hdmac.audio_wav_pos);
    z63_vm_put_timer(f, s->hdmac.lens_sync_timer);
    Z63_PUT_POD(f, s->hdmac.lens_sync_pkt_idx);
    Z63_PUT_POD(f, s->hdmac.lens_sio4_stream_on);

    /* IPU */
    z63_vm_put_timer(f, s->ipu.reply_timer);
    Z63_PUT_POD(f, s->ipu.fifo_ctrl);
    Z63_PUT_POD(f, s->ipu.thresh);
    Z63_PUT_POD(f, s->ipu.irq_status);
    Z63_PUT_POD(f, s->ipu.irq_mask);
    Z63_PUT_POD(f, s->ipu.timeout);
    Z63_PUT_POD(f, s->ipu.reset_ctl);
    Z63_PUT_POD(f, s->ipu.win0_hi);
    Z63_PUT_POD(f, s->ipu.win0_lo);
    Z63_PUT_POD(f, s->ipu.win0_sz);
    Z63_PUT_POD(f, s->ipu.win1_hi);
    Z63_PUT_POD(f, s->ipu.win1_lo);
    Z63_PUT_POD(f, s->ipu.win1_sz);
    Z63_PUT_POD(f, s->ipu.tx_buf);
    Z63_PUT_POD(f, s->ipu.tx_idx);
    Z63_PUT_POD(f, s->ipu.rx_q);
    Z63_PUT_POD(f, s->ipu.rx_head);
    Z63_PUT_POD(f, s->ipu.rx_count);
    Z63_PUT_POD(f, s->ipu.rx_word_idx);
    Z63_PUT_POD(f, s->ipu.pending_q);
    Z63_PUT_POD(f, s->ipu.pending_head);
    Z63_PUT_POD(f, s->ipu.pending_count);
    Z63_PUT_POD(f, s->ipu.booted);
    Z63_PUT_POD(f, s->ipu.ready);
    Z63_PUT_POD(f, s->ipu.tx_cmds);
    Z63_PUT_POD(f, s->ipu.tx_acks);
    Z63_PUT_POD(f, s->ipu.infer_jobs);

    /* I2C + IMU + Touch + EVF */
    for (unsigned b = 0; b < Z63_I2C_BANKS; b++) {
        Z63I2cBlock *blk = &s->i2c.blocks[b];
        z63_vm_put_timer(f, blk->timer);
        Z63_PUT_POD(f, blk->control);
        Z63_PUT_POD(f, blk->address);
        Z63_PUT_POD(f, blk->slave_pause);
        Z63_PUT_POD(f, blk->timeout);
        Z63_PUT_POD(f, blk->isr);
        Z63_PUT_POD(f, blk->imr);
        Z63_PUT_POD(f, blk->receive_left);
        Z63_PUT_POD(f, blk->tx);
        Z63_PUT_POD(f, blk->rx);
        Z63_PUT_POD(f, blk->tx_head);
        Z63_PUT_POD(f, blk->tx_count);
        Z63_PUT_POD(f, blk->rx_head);
        Z63_PUT_POD(f, blk->rx_count);
        Z63_PUT_POD(f, blk->active);
        Z63_PUT_POD(f, blk->address_pending);
        Z63_PUT_POD(f, blk->bus_started);
        Z63_PUT_POD(f, blk->repeated);
        Z63_PUT_POD(f, blk->segment_done);
        Z63_PUT_POD(f, blk->irq_level);
        Z63_PUT_POD(f, blk->step_due);
    }
    Z63_PUT_POD(f, s->imu);
    z63_vm_put_timer(f, s->touch.timer);
    z63_vm_put_timer(f, s->touch.gesture_timer);
    Z63_PUT_POD(f, s->touch.selected);
    Z63_PUT_POD(f, s->touch.receive);
    Z63_PUT_POD(f, s->touch.pointer_set);
    Z63_PUT_POD(f, s->touch.pointer);
    Z63_PUT_POD(f, s->touch.regs);
    Z63_PUT_POD(f, s->touch.rx);
    Z63_PUT_POD(f, s->touch.rx_len);
    Z63_PUT_POD(f, s->touch.rx_pos);
    Z63_PUT_POD(f, s->touch.powered);
    Z63_PUT_POD(f, s->touch.boot_pending);
    Z63_PUT_POD(f, s->touch.booted);
    Z63_PUT_POD(f, s->touch.int_low);
    Z63_PUT_POD(f, s->touch.fingers);
    Z63_PUT_POD(f, s->touch.x);
    Z63_PUT_POD(f, s->touch.y);
    Z63_PUT_POD(f, s->evf);

    /* Lens, IBIS, Hotshoe, Audio, TopLCD, HDMI */
    z63_vm_put_timer(f, s->lens.word_timer);
    z63_vm_put_timer(f, s->lens.rdy_timer);
    Z63_PUT_POD(f, s->lens.powered);
    Z63_PUT_POD(f, s->lens.awake);
    Z63_PUT_POD(f, s->lens.req);
    Z63_PUT_POD(f, s->lens.rdy);
    Z63_PUT_POD(f, s->lens.optics_valid);
    Z63_PUT_POD(f, s->lens.aperture_av12);
    Z63_PUT_POD(f, s->lens.focal_mm);
    Z63_PUT_POD(f, s->lens.focal_now_code);
    Z63_PUT_POD(f, s->lens.ap_now_av12);
    Z63_PUT_POD(f, s->lens.af_enabled);
    Z63_PUT_POD(f, s->lens.vr_active);
    Z63_PUT_POD(f, s->lens.vr_mode);
    Z63_PUT_POD(f, s->lens.focus_pos);
    Z63_PUT_POD(f, s->lens.focus_target);
    Z63_PUT_POD(f, s->lens.focus_distance_code);
    Z63_PUT_POD(f, s->lens.focus_moving);
    Z63_PUT_POD(f, s->lens.focus_locked);
    Z63_PUT_POD(f, s->lens.phase);
    Z63_PUT_POD(f, s->lens.swap);
    Z63_PUT_POD(f, s->lens.hdr);
    Z63_PUT_POD(f, s->lens.hdr_at);
    Z63_PUT_POD(f, s->lens.code);
    Z63_PUT_POD(f, s->lens.len);
    Z63_PUT_POD(f, s->lens.at);
    Z63_PUT_POD(f, s->lens.dphase);
    Z63_PUT_POD(f, s->lens.out);
    Z63_PUT_POD(f, s->lens.in);
    Z63_PUT_POD(f, s->lens.frames);

    z63_vm_put_timer(f, s->ibis.timer);
    Z63_PUT_POD(f, s->ibis.power_on);
    Z63_PUT_POD(f, s->ibis.locked);
    Z63_PUT_POD(f, s->ibis.mode);
    Z63_PUT_POD(f, s->ibis.pitch_um);
    Z63_PUT_POD(f, s->ibis.yaw_um);
    Z63_PUT_POD(f, s->ibis.roll_mdeg);
    Z63_PUT_POD(f, s->ibis.word_idx);
    Z63_PUT_POD(f, s->hotshoe);

    z63_vm_put_timer(f, s->audio.timer);
    Z63_PUT_POD(f, s->audio.selected);
    Z63_PUT_POD(f, s->audio.state);
    Z63_PUT_POD(f, s->audio.reg);
    Z63_PUT_POD(f, s->audio.last_reg);
    Z63_PUT_POD(f, s->audio.last_val);
    Z63_PUT_POD(f, s->audio.regs);

    z63_vm_put_timer(f, s->toplcd.ready_timer);
    Z63_PUT_POD(f, s->toplcd.scs);
    Z63_PUT_POD(f, s->toplcd.disp);
    Z63_PUT_POD(f, s->toplcd.state);
    Z63_PUT_POD(f, s->toplcd.line);
    Z63_PUT_POD(f, s->toplcd.at);
    Z63_PUT_POD(f, s->toplcd.row);
    Z63_PUT_POD(f, s->toplcd.mem);

    Z63_PUT_POD(f, s->hdmi.regs);
    Z63_PUT_POD(f, s->hdmi.hpd);
    Z63_PUT_POD(f, s->hdmi.connected);
    Z63_PUT_POD(f, s->hdmi.initialized);
    Z63_PUT_POD(f, s->hdmi.scdc);

    /* USB + DWC3 */
    Z63_PUT_POD(f, s->usb.exs_regs);
    Z63_PUT_POD(f, s->usb.phy_regs);
    Z63_PUT_POD(f, s->usb.assist_regs);
    Z63_PUT_POD(f, s->usb.assist_is);
    Z63_PUT_POD(f, s->usb.cfexpress_card_out);
    Z63_PUT_POD(f, s->usb.sd_card_present);
    qemu_put_byte(f, s->usb.ctl ? 1 : 0);
    if (s->usb.ctl) {
        Z63_PUT_POD(f, s->usb.ctl->regs);
        Z63_PUT_POD(f, s->usb.ctl->evt);
        Z63_PUT_POD(f, s->usb.ctl->dctl);
        Z63_PUT_POD(f, s->usb.ctl->dsts);
        Z63_PUT_POD(f, s->usb.ctl->dalepena);
        Z63_PUT_POD(f, s->usb.ctl->ep);
        Z63_PUT_POD(f, s->usb.ctl->on_bus);
    }

    /* Storage wrapper, NAND, NOR, TENC/TDEC */
    for (unsigned i = 0; i < Z63_SD_FILES; i++) {
        Z63_PUT_POD(f, s->storage.file[i].words);
        Z63_PUT_POD(f, s->storage.file[i].written);
    }
    Z63_PUT_POD(f, s->nand.regs);
    Z63_PUT_POD(f, s->nand.features);

    Z63_PUT_POD(f, s->nor.regs);
    z63_vm_put_timer(f, s->nor.cmd_timer);
    z63_vm_put_timer(f, s->nor.media_timer);
    Z63_PUT_POD(f, s->nor.wel);
    Z63_PUT_POD(f, s->nor.busy);
    Z63_PUT_POD(f, s->nor.program_active);
    Z63_PUT_POD(f, s->nor.flags);
    Z63_PUT_POD(f, s->nor.response);
    Z63_PUT_POD(f, s->nor.command);
    Z63_PUT_POD(f, s->nor.cmd_address);
    Z63_PUT_POD(f, s->nor.offset);
    Z63_PUT_POD(f, s->nor.length);
    Z63_PUT_POD(f, s->nor.received);
    Z63_PUT_POD(f, s->nor.erase_length);
    Z63_PUT_POD(f, s->nor.program);

    Z63_PUT_POD(f, s->mov_tenc.words);
    Z63_PUT_POD(f, s->mov_tenc.secondary_words);
    Z63_PUT_POD(f, s->mov_tenc.pending);
    Z63_PUT_POD(f, s->mov_tenc.interrupt_mask);
    Z63_PUT_POD(f, s->mov_tenc.fifo);
    Z63_PUT_POD(f, s->mov_tenc.fifo_count);
    Z63_PUT_POD(f, s->mov_tenc.gate);
    Z63_PUT_POD(f, s->mov_tenc.core_enabled);
    Z63_PUT_POD(f, s->mov_tenc.reset_asserted);
    Z63_PUT_POD(f, s->mov_tenc.start_armed);
    Z63_PUT_POD(f, s->mov_tenc.stream_armed);
    Z63_PUT_POD(f, s->mov_tenc.secondary_started);
    Z63_PUT_POD(f, s->mov_tenc.command_active);
    Z63_PUT_POD(f, s->mov_tenc.completion_owned);

    Z63_PUT_POD(f, s->mov_tdec.words);
    Z63_PUT_POD(f, s->mov_tdec.secondary_words);
    Z63_PUT_POD(f, s->mov_tdec.pending);
    Z63_PUT_POD(f, s->mov_tdec.interrupt_mask);
    Z63_PUT_POD(f, s->mov_tdec.gate);
    Z63_PUT_POD(f, s->mov_tdec.core_enabled);
    Z63_PUT_POD(f, s->mov_tdec.reset_asserted);
    Z63_PUT_POD(f, s->mov_tdec.start_armed);
    Z63_PUT_POD(f, s->mov_tdec.stream_armed);
    Z63_PUT_POD(f, s->mov_tdec.secondary_started);
    Z63_PUT_POD(f, s->mov_tdec.command_active);
    Z63_PUT_POD(f, s->mov_tdec.completion_owned);

    /* Static DSP IPCU globals (z63_dspipc[0..2] & z63_tl4_ipc) */
    for (unsigned i = 0; i < ARRAY_SIZE(z63_dspipc); i++) {
        Z63_PUT_POD(f, z63_dspipc[i].regs);
        z63_vm_put_timer(f, z63_dspipc[i].boot_timer);
        Z63_PUT_POD(f, z63_dspipc[i].booted);
        Z63_PUT_POD(f, z63_dspipc[i].run);
        Z63_PUT_POD(f, z63_dspipc[i].state);
        Z63_PUT_POD(f, z63_dspipc[i].reply);
        Z63_PUT_POD(f, z63_dspipc[i].reply_head);
        Z63_PUT_POD(f, z63_dspipc[i].reply_count);
    }
    Z63_PUT_POD(f, z63_tl4_ipc.regs);
    z63_vm_put_timer(f, z63_tl4_ipc.boot_timer);
    Z63_PUT_POD(f, z63_tl4_ipc.audio_mode);
    Z63_PUT_POD(f, z63_tl4_ipc.audio_src_bus);
    Z63_PUT_POD(f, z63_tl4_ipc.audio_dst_bus);
    Z63_PUT_POD(f, z63_tl4_ipc.boots);
    Z63_PUT_POD(f, z63_tl4_ipc.packs);
    Z63_PUT_POD(f, z63_tl4_ipc.pack_bytes);
    Z63_PUT_POD(f, z63_tl4_ipc.reply);
    Z63_PUT_POD(f, z63_tl4_ipc.reply_len);
    Z63_PUT_POD(f, z63_tl4_ipc.reply_head);
    Z63_PUT_POD(f, z63_tl4_ipc.reply_count);

    /* v2 additions: IBIS 5-axis, Lens profile/AF/VR, HDMAC rec state, IPCU, LiNet */
    Z63_PUT_POD(f, s->ibis.shift_x_um);
    Z63_PUT_POD(f, s->ibis.shift_y_um);
    Z63_PUT_POD(f, s->ibis.last_cmd);
    Z63_PUT_POD(f, s->ibis.last_sub);
    Z63_PUT_POD(f, s->ibis.frames);
    Z63_PUT_POD(f, s->ibis.words);

    Z63_PUT_POD(f, s->lens.mount_present);
    Z63_PUT_POD(f, s->lens.profile_active);
    Z63_PUT_POD(f, s->lens.profile_name);
    Z63_PUT_POD(f, s->lens.focal_min_code);
    Z63_PUT_POD(f, s->lens.focal_max_code);
    Z63_PUT_POD(f, s->lens.focal_min_mm);
    Z63_PUT_POD(f, s->lens.focal_max_mm);
    Z63_PUT_POD(f, s->lens.ap_wide_av12);
    Z63_PUT_POD(f, s->lens.ap_tele_av12);
    Z63_PUT_POD(f, s->lens.proto_level);
    Z63_PUT_POD(f, s->lens.vr_capable);
    Z63_PUT_POD(f, s->lens.ring_capable);
    Z63_PUT_POD(f, s->lens.ring_seq);
    Z63_PUT_POD(f, s->lens.ring_delta);
    Z63_PUT_POD(f, s->lens.ring_events);
    Z63_PUT_POD(f, s->lens.focus_max);
    Z63_PUT_POD(f, s->lens.fw_motor_cmds);
    Z63_PUT_POD(f, s->lens.host_motor_cmds);
    Z63_PUT_POD(f, s->lens.motor_steps_total);
    Z63_PUT_POD(f, s->lens.last_motor_cmd);
    Z63_PUT_POD(f, s->lens.vr_cmds);
    Z63_PUT_POD(f, s->lens.ctrl_cmds);
    Z63_PUT_POD(f, s->lens.last_sharpness);
    Z63_PUT_POD(f, s->lens.best_sharpness);
    Z63_PUT_POD(f, s->lens.best_focus_pos);
    Z63_PUT_POD(f, s->lens.last_frame_idx);
    Z63_PUT_POD(f, s->lens.last_frame_count);
    Z63_PUT_POD(f, s->lens.af_sweeps);

    Z63_PUT_POD(f, s->hdmac.audio_rec_active);
    Z63_PUT_POD(f, s->hdmac.audio_rec_rx_blocks);
    Z63_PUT_POD(f, s->hdmac.audio_rec_last_w5_pics);
    Z63_PUT_POD(f, s->hdmac.audio_arm_seq);
    Z63_PUT_POD(f, s->hdmac.audio_arm_counter);

    Z63_PUT_POD(f, s->ipcu.mb);
    Z63_PUT_POD(f, s->ipcu.tx_count);
    Z63_PUT_POD(f, s->ipcu.ack_count);

    Z63_PUT_POD(f, s->linet.enabled);
    Z63_PUT_POD(f, s->linet.guest_up);
    Z63_PUT_POD(f, s->linet.l2_mode);
    Z63_PUT_POD(f, s->linet.guest_mac);
    Z63_PUT_POD(f, s->linet.tx_head);
    Z63_PUT_POD(f, s->linet.tx_tail);
    Z63_PUT_POD(f, s->linet.rx_head);
    Z63_PUT_POD(f, s->linet.rx_tail);
    Z63_PUT_POD(f, s->linet.tx_pkts);
    Z63_PUT_POD(f, s->linet.rx_pkts);
    Z63_PUT_POD(f, s->linet.tcp_accepts);
    Z63_PUT_POD(f, s->linet.udp_fwds);
    Z63_PUT_POD(f, s->linet.next_ephemeral);
    Z63_PUT_POD(f, s->linet.ip_ident);
    Z63_PUT_POD(f, s->linet.last_peer_ip);

    /* v4: LiveView AE runtime state (widget pointers re-scan on load) */
    Z63_PUT_POD(f, s->ae.initialized);
    Z63_PUT_POD(f, s->ae.last_rot_main);
    Z63_PUT_POD(f, s->ae.last_rot_sub);
    Z63_PUT_POD(f, s->ae.rot_synced);
    Z63_PUT_POD(f, s->ae.tv24);
    Z63_PUT_POD(f, s->ae.av24);
    Z63_PUT_POD(f, s->ae.sv192);
    Z63_PUT_POD(f, s->ae.last_touch_tv24);
    Z63_PUT_POD(f, s->ae.last_iso_set);
    Z63_PUT_POD(f, s->ae.last_mode);
    Z63_PUT_POD(f, s->ae.updates);
    Z63_PUT_POD(f, s->ae.last_pub_tv192);
    Z63_PUT_POD(f, s->ae.last_pub_av192);
    Z63_PUT_POD(f, s->ae.last_pub_sv192);
    Z63_PUT_POD(f, s->ae.pub_valid);
    Z63_PUT_POD(f, s->ae.iso_was_held);
    Z63_PUT_POD(f, s->ae.iso_grace_ticks);
    Z63_PUT_POD(f, s->ae.kick_budget);
    Z63_PUT_POD(f, s->ae.osd_init_guard);
    Z63_PUT_POD(f, s->ae.cold_boot_done);
    Z63_PUT_POD(f, s->ae.widgets_pending);
    Z63_PUT_POD(f, s->ae.iso_pre_man_sv192);
    Z63_PUT_POD(f, s->ae.user_base_sv192);
    z63_vm_put_timer(f, s->ae.timer);

    qemu_put_be32(f, Z63_VMSTATE_MAGIC ^ 0xFFFFFFFFU);
    return 0;
}

static int z63_vmstate_get(QEMUFile *f, void *pv, size_t size,
                           const VMStateField *field)
{
    NikonZ63State *s = pv;
    uint32_t magic = qemu_get_be32(f);
    uint32_t ver = qemu_get_be32(f);
    if (magic != Z63_VMSTATE_MAGIC || ver < 1U || ver > Z63_VMSTATE_VER) {
        return -EINVAL;
    }

    Z63_GET_POD(f, s->uart_reg);
    Z63_GET_POD(f, s->uart_rx);
    Z63_GET_POD(f, s->uart_rx_head);
    Z63_GET_POD(f, s->uart_rx_count);
    Z63_GET_POD(f, s->li_ready);
    Z63_GET_POD(f, s->adc_control);
    Z63_GET_POD(f, s->adc_timing);
    Z63_GET_POD(f, s->adc_config);
    Z63_GET_POD(f, s->adc_status);
    Z63_GET_POD(f, s->adc_samples);
    Z63_GET_POD(f, s->adc_input);
    Z63_GET_POD(f, s->adc_threshold);
    Z63_GET_POD(f, s->battery_level);
    Z63_GET_POD(f, s->usb_pd);
    Z63_GET_POD(f, s->dma_regs);
    Z63_GET_POD(f, s->int_latch_value);
    Z63_GET_POD(f, s->counter_value);
    Z63_GET_POD(f, s->release_status);
    Z63_GET_POD(f, s->reset_word);
    Z63_GET_POD(f, s->cpustat_last);
    Z63_GET_POD(f, s->gpio_config);
    Z63_GET_POD(f, s->gpio_input_level);
    Z63_GET_POD(f, s->gpio_input_level_set);
    Z63_GET_POD(f, s->top_words);
    Z63_GET_POD(f, s->cgn_words);
    Z63_GET_POD(f, s->pctl_words);
    Z63_GET_POD(f, s->seq_words);
    Z63_GET_POD(f, s->seq_done);
    Z63_GET_POD(f, s->cfg7_words);
    Z63_GET_POD(f, s->emio_e0_words);
    Z63_GET_POD(f, s->emio_e1_words);
    Z63_GET_POD(f, s->emio_e2_words);
    Z63_GET_POD(f, s->pair_a_words);
    Z63_GET_POD(f, s->pair_b_words);
    Z63_GET_POD(f, s->vpipe);
    Z63_GET_POD(f, s->sib);
    Z63_GET_POD(f, s->ddr_req_busy);
    Z63_GET_POD(f, s->upk);
    Z63_GET_POD(f, s->i2c_target);
    Z63_GET_POD(f, s->evf_eye);
    Z63_GET_POD(f, s->wires);
    Z63_GET_POD(f, s->n_wires);
    Z63_GET_POD(f, s->wires_parsed);
    Z63_GET_POD(f, s->pwr.rails);
    Z63_GET_POD(f, s->pwr.resume);
    Z63_GET_POD(f, s->pwr.standby);
    Z63_GET_POD(f, s->pwr.cycles);
    Z63_GET_POD(f, s->pwr.standby_pending);
    Z63_GET_POD(f, s->pwr.boot_settled);
    z63_vm_get_timer(f, s->pwr.settle_timer);
    z63_vm_get_timer(f, s->mcu_f1r3_timer);
    Z63_GET_POD(f, s->mcu_f1r3_due_ns);
    Z63_GET_POD(f, s->mcu_f1r3_frames);
    Z63_GET_POD(f, s->mcu_f1r3_skip);
    z63_vm_get_timer(f, s->li_wait_timer);

    if (z63_vm_get_regwin(f, &s->sensorif) ||
        z63_vm_get_regwin(f, &s->isp_apb_1a0) ||
        z63_vm_get_regwin(f, &s->wlsd_vendor) ||
        z63_vm_get_regwin(f, &s->top_sel) ||
        z63_vm_get_regwin(f, &s->stream154c) ||
        z63_vm_get_regwin(f, &s->dev199) ||
        z63_vm_get_regwin(f, &s->yuvcomp) ||
        z63_vm_get_regwin(f, &s->codecdec)) {
        return -EINVAL;
    }
    for (unsigned i = 0; i < ARRAY_SIZE(s->ispfam); i++) {
        if (z63_vm_get_regwin(f, &s->ispfam[i])) { return -EINVAL; }
    }
    if (z63_vm_get_regwin(f, &s->aux) ||
        z63_vm_get_regwin(f, &s->vpipe_ctl) ||
        z63_vm_get_regwin(f, &s->exs1784) ||
        z63_vm_get_regwin(f, &s->blk15d8)) {
        return -EINVAL;
    }
    for (unsigned i = 0; i < ARRAY_SIZE(s->dsp1c80); i++) {
        if (z63_vm_get_regwin(f, &s->dsp1c80[i])) { return -EINVAL; }
    }
    if (z63_vm_get_regwin(f, &s->dsp1b80) ||
        z63_vm_get_regwin(f, &s->blkfam)) {
        return -EINVAL;
    }
    for (unsigned i = 0; i < ARRAY_SIZE(s->ispband); i++) {
        if (z63_vm_get_regwin(f, &s->ispband[i])) { return -EINVAL; }
    }
    if (z63_vm_get_regwin(f, &s->blk1524) ||
        z63_vm_get_regwin(f, &s->dev1cf) ||
        z63_vm_get_regwin(f, &s->codec)) {
        return -EINVAL;
    }
    for (unsigned i = 0; i < ARRAY_SIZE(s->dev1cc); i++) {
        if (z63_vm_get_regwin(f, &s->dev1cc[i])) { return -EINVAL; }
    }
    if (z63_vm_get_regwin(f, &s->dev184) ||
        z63_vm_get_regwin(f, &s->rszhist)) {
        return -EINVAL;
    }

    if (z63_vm_get_regwin(f, &s->sio.win)) {
        return -EINVAL;
    }
    Z63_GET_POD(f, s->sio.pio);
    Z63_GET_POD(f, s->sio.sink_words);
    for (unsigned i = 0; i < Z63_SPI_INST; i++) {
        z63_vm_get_timer(f, s->sio.sink_timer[i]);
    }
    if (qemu_get_byte(f)) {
        if (!s->mcu_spi_link) { return -EINVAL; }
        for (unsigned i = 0; i < Z63_STM32_SPI_N; i++) {
            Z63_GET_POD(f, s->mcu_spi_link[i].words);
            Z63_GET_POD(f, s->mcu_spi_link[i].frame);
            Z63_GET_POD(f, s->mcu_spi_link[i].at);
            Z63_GET_POD(f, s->mcu_spi_link[i].f1r3_seen);
            if (ver >= 3U) {
                Z63_GET_POD(f, s->mcu_spi_link[i].tx_gen);
            } else {
                s->mcu_spi_link[i].tx_gen = 0;
            }
        }
    }

    if (qemu_get_byte(f)) {
        if (!s->real_mcu_built) { return -EINVAL; }
        if (z63_vm_get_stm32(f, &s->real_mcu, ver)) { return -EINVAL; }
    }
    if (ver < 3U && s->mcu_spi_link && s->real_mcu_built) {
        /* Legacy v1/v2 snapshots have zeroed tx_gen; reconstruct the tagged
         * DMA generation for any in-progress SPI frame so remaining words
         * continue consuming the restored TX stream instead of zero-filling. */
        for (unsigned i = 0; i < Z63_STM32_SPI_N; i++) {
            Z63McuSpiLink *l = &s->mcu_spi_link[i];
            if (l->at > 0) {
                uint32_t par = z63_stm32_spi_base[l->spi_inst] + 0x0c;
                l->tx_gen = z63_stm32_dma_tx_gen(l->mcu, par);
            }
        }
    }

    Z63_GET_POD(f, s->extint.mask);
    Z63_GET_POD(f, s->extint.r04);
    Z63_GET_POD(f, s->extint.pending);
    Z63_GET_POD(f, s->extint.r0c);
    Z63_GET_POD(f, s->extint.polarity);
    Z63_GET_POD(f, s->extint.edge);
    Z63_GET_POD(f, s->extint.level);
    Z63_GET_POD(f, s->extint.configured);

    Z63_GET_POD(f, s->display.cplx_regs);
    Z63_GET_POD(f, s->display.unit_regs);
    z63_vm_get_timer(f, s->scanout.timer);
    Z63_GET_POD(f, s->scanout.width);
    Z63_GET_POD(f, s->scanout.height);
    if (s->scanout.width > 4096 || s->scanout.height > 4096) {
        return -EINVAL;
    }
    if (s->scanout.con && s->scanout.width > 0 && s->scanout.height > 0) {
        DisplaySurface *surf = qemu_console_surface(s->scanout.con);
        if (!surf ||
            (unsigned)surface_width(surf) != s->scanout.width ||
            (unsigned)surface_height(surf) != s->scanout.height) {
            qemu_console_resize(s->scanout.con,
                                s->scanout.width, s->scanout.height);
        }
    }
    Z63_GET_POD(f, s->scanout.unit);
    Z63_GET_POD(f, s->scanout.evf_frames);
    Z63_GET_POD(f, s->scanout.lcd_frames);
    Z63_GET_POD(f, s->scanout.frames);
    Z63_GET_POD(f, s->scanout.frames_fetched);
    Z63_GET_POD(f, s->scanout.frames_video);
    Z63_GET_POD(f, s->scanout.layer);
    Z63_GET_POD(f, s->scanout.latched);
    Z63_GET_POD(f, s->scanout.bank);
    s->scanout.last_mode_valid = false;
    s->scanout.lv_stall_ticks = 0;
    s->scanout.lv_stall_raw_frames = 0;
    s->scanout.evf_lv_recoveries = 0;

    Z63_GET_POD(f, s->gfx.enable);
    Z63_GET_POD(f, s->gfx.pending);
    Z63_GET_POD(f, s->gfx.mode);
    Z63_GET_POD(f, s->gfx.ring_base);
    Z63_GET_POD(f, s->gfx.ring_size);
    Z63_GET_POD(f, s->gfx.ring_on);
    Z63_GET_POD(f, s->gfx.idle_regs);
    Z63_GET_POD(f, s->gfx.header);
    Z63_GET_POD(f, s->gfx.need);
    Z63_GET_POD(f, s->gfx.got);
    Z63_GET_POD(f, s->gfx.trailer);
    Z63_GET_POD(f, s->gfx.payload);
    Z63_GET_POD(f, s->gfx.bank);
    Z63_GET_POD(f, s->gfx.written48);
    Z63_GET_POD(f, s->gfx.selector);
    Z63_GET_POD(f, s->gfx.set_up);
    Z63_GET_POD(f, s->gfx.image_control);
    Z63_GET_POD(f, s->gfx.stroke_cap);
    Z63_GET_POD(f, s->gfx.stroke_join);
    Z63_GET_POD(f, s->gfx.table_address);
    Z63_GET_POD(f, s->gfx.tables);
    Z63_GET_POD(f, s->gfx.color_tables);
    Z63_GET_POD(f, s->gfx.color_written);
    Z63_GET_POD(f, s->gfx.image_geometry);
    Z63_GET_POD(f, s->gfx.image_matrix);
    Z63_GET_POD(f, s->gfx.image_pending);
    Z63_GET_POD(f, s->gfx.path_direction);
    Z63_GET_POD(f, s->gfx.path_matrix);
    Z63_GET_POD(f, s->gfx.path_paint_matrix);
    Z63_GET_POD(f, s->gfx.path_paint_mask);
    Z63_GET_POD(f, s->gfx.path_paint_valid);
    Z63_GET_POD(f, s->gfx.glyph_translation);
    Z63_GET_POD(f, s->gfx.path_controls);
    Z63_GET_POD(f, s->gfx.path_glyph);
    Z63_GET_POD(f, s->gfx.path_pending);
    Z63_GET_POD(f, s->gfx.stroke_cap_valid);
    Z63_GET_POD(f, s->gfx.stroke_join_valid);
    Z63_GET_POD(f, s->gfx.inline_path_phase);
    Z63_GET_POD(f, s->gfx.inline_path_end);
    Z63_GET_POD(f, s->gfx.path_kind);
    Z63_GET_POD(f, s->gfx.path_program);
    Z63_GET_POD(f, s->gfx.clear_phase);
    Z63_GET_POD(f, s->gfx.clear_geometry);
    Z63_GET_POD(f, s->gfx.clear_color);
    Z63_GET_POD(f, s->gfx.b_header);
    Z63_GET_POD(f, s->gfx.b_reg);
    Z63_GET_POD(f, s->gfx.b_pairs);
    Z63_GET_POD(f, s->gfx.b_phase);
    Z63_GET_POD(f, s->gfx.b_trailer);
    Z63_GET_POD(f, s->gfx.b_regs);
    Z63_GET_POD(f, s->gfx.ring_head);
    Z63_GET_POD(f, s->gfx.descriptors);

    z63_vm_get_timer(f, s->hdmac.audio_timer);
    Z63_GET_POD(f, s->hdmac.audio_blocks);
    Z63_GET_POD(f, s->hdmac.audio_rx_bytes);
    Z63_GET_POD(f, s->hdmac.audio_tx_blocks);
    Z63_GET_POD(f, s->hdmac.audio_tx_bytes);
    Z63_GET_POD(f, s->hdmac.audio_sine_pos);
    Z63_GET_POD(f, s->hdmac.audio_wav_pos);
    z63_vm_get_timer(f, s->hdmac.lens_sync_timer);
    Z63_GET_POD(f, s->hdmac.lens_sync_pkt_idx);
    Z63_GET_POD(f, s->hdmac.lens_sio4_stream_on);

    z63_vm_get_timer(f, s->ipu.reply_timer);
    Z63_GET_POD(f, s->ipu.fifo_ctrl);
    Z63_GET_POD(f, s->ipu.thresh);
    Z63_GET_POD(f, s->ipu.irq_status);
    Z63_GET_POD(f, s->ipu.irq_mask);
    Z63_GET_POD(f, s->ipu.timeout);
    Z63_GET_POD(f, s->ipu.reset_ctl);
    Z63_GET_POD(f, s->ipu.win0_hi);
    Z63_GET_POD(f, s->ipu.win0_lo);
    Z63_GET_POD(f, s->ipu.win0_sz);
    Z63_GET_POD(f, s->ipu.win1_hi);
    Z63_GET_POD(f, s->ipu.win1_lo);
    Z63_GET_POD(f, s->ipu.win1_sz);
    Z63_GET_POD(f, s->ipu.tx_buf);
    Z63_GET_POD(f, s->ipu.tx_idx);
    Z63_GET_POD(f, s->ipu.rx_q);
    Z63_GET_POD(f, s->ipu.rx_head);
    Z63_GET_POD(f, s->ipu.rx_count);
    Z63_GET_POD(f, s->ipu.rx_word_idx);
    Z63_GET_POD(f, s->ipu.pending_q);
    Z63_GET_POD(f, s->ipu.pending_head);
    Z63_GET_POD(f, s->ipu.pending_count);
    Z63_GET_POD(f, s->ipu.booted);
    Z63_GET_POD(f, s->ipu.ready);
    Z63_GET_POD(f, s->ipu.tx_cmds);
    Z63_GET_POD(f, s->ipu.tx_acks);
    Z63_GET_POD(f, s->ipu.infer_jobs);

    for (unsigned b = 0; b < Z63_I2C_BANKS; b++) {
        Z63I2cBlock *blk = &s->i2c.blocks[b];
        z63_vm_get_timer(f, blk->timer);
        Z63_GET_POD(f, blk->control);
        Z63_GET_POD(f, blk->address);
        Z63_GET_POD(f, blk->slave_pause);
        Z63_GET_POD(f, blk->timeout);
        Z63_GET_POD(f, blk->isr);
        Z63_GET_POD(f, blk->imr);
        Z63_GET_POD(f, blk->receive_left);
        Z63_GET_POD(f, blk->tx);
        Z63_GET_POD(f, blk->rx);
        Z63_GET_POD(f, blk->tx_head);
        Z63_GET_POD(f, blk->tx_count);
        Z63_GET_POD(f, blk->rx_head);
        Z63_GET_POD(f, blk->rx_count);
        Z63_GET_POD(f, blk->active);
        Z63_GET_POD(f, blk->address_pending);
        Z63_GET_POD(f, blk->bus_started);
        Z63_GET_POD(f, blk->repeated);
        Z63_GET_POD(f, blk->segment_done);
        Z63_GET_POD(f, blk->irq_level);
        Z63_GET_POD(f, blk->step_due);
    }
    Z63_GET_POD(f, s->imu);
    z63_vm_get_timer(f, s->touch.timer);
    z63_vm_get_timer(f, s->touch.gesture_timer);
    Z63_GET_POD(f, s->touch.selected);
    Z63_GET_POD(f, s->touch.receive);
    Z63_GET_POD(f, s->touch.pointer_set);
    Z63_GET_POD(f, s->touch.pointer);
    Z63_GET_POD(f, s->touch.regs);
    Z63_GET_POD(f, s->touch.rx);
    Z63_GET_POD(f, s->touch.rx_len);
    Z63_GET_POD(f, s->touch.rx_pos);
    Z63_GET_POD(f, s->touch.powered);
    Z63_GET_POD(f, s->touch.boot_pending);
    Z63_GET_POD(f, s->touch.booted);
    Z63_GET_POD(f, s->touch.int_low);
    Z63_GET_POD(f, s->touch.fingers);
    Z63_GET_POD(f, s->touch.x);
    Z63_GET_POD(f, s->touch.y);
    Z63_GET_POD(f, s->evf);

    z63_vm_get_timer(f, s->lens.word_timer);
    z63_vm_get_timer(f, s->lens.rdy_timer);
    Z63_GET_POD(f, s->lens.powered);
    Z63_GET_POD(f, s->lens.awake);
    Z63_GET_POD(f, s->lens.req);
    Z63_GET_POD(f, s->lens.rdy);
    Z63_GET_POD(f, s->lens.optics_valid);
    Z63_GET_POD(f, s->lens.aperture_av12);
    Z63_GET_POD(f, s->lens.focal_mm);
    Z63_GET_POD(f, s->lens.focal_now_code);
    Z63_GET_POD(f, s->lens.ap_now_av12);
    Z63_GET_POD(f, s->lens.af_enabled);
    Z63_GET_POD(f, s->lens.vr_active);
    Z63_GET_POD(f, s->lens.vr_mode);
    Z63_GET_POD(f, s->lens.focus_pos);
    Z63_GET_POD(f, s->lens.focus_target);
    Z63_GET_POD(f, s->lens.focus_distance_code);
    Z63_GET_POD(f, s->lens.focus_moving);
    Z63_GET_POD(f, s->lens.focus_locked);
    Z63_GET_POD(f, s->lens.phase);
    Z63_GET_POD(f, s->lens.swap);
    Z63_GET_POD(f, s->lens.hdr);
    Z63_GET_POD(f, s->lens.hdr_at);
    Z63_GET_POD(f, s->lens.code);
    Z63_GET_POD(f, s->lens.len);
    Z63_GET_POD(f, s->lens.at);
    Z63_GET_POD(f, s->lens.dphase);
    Z63_GET_POD(f, s->lens.out);
    Z63_GET_POD(f, s->lens.in);
    Z63_GET_POD(f, s->lens.frames);

    z63_vm_get_timer(f, s->ibis.timer);
    Z63_GET_POD(f, s->ibis.power_on);
    Z63_GET_POD(f, s->ibis.locked);
    Z63_GET_POD(f, s->ibis.mode);
    Z63_GET_POD(f, s->ibis.pitch_um);
    Z63_GET_POD(f, s->ibis.yaw_um);
    Z63_GET_POD(f, s->ibis.roll_mdeg);
    Z63_GET_POD(f, s->ibis.word_idx);
    Z63_GET_POD(f, s->hotshoe);
    s->hotshoe.model[sizeof(s->hotshoe.model) - 1] = '\0';

    z63_vm_get_timer(f, s->audio.timer);
    Z63_GET_POD(f, s->audio.selected);
    Z63_GET_POD(f, s->audio.state);
    Z63_GET_POD(f, s->audio.reg);
    Z63_GET_POD(f, s->audio.last_reg);
    Z63_GET_POD(f, s->audio.last_val);
    Z63_GET_POD(f, s->audio.regs);

    z63_vm_get_timer(f, s->toplcd.ready_timer);
    Z63_GET_POD(f, s->toplcd.scs);
    Z63_GET_POD(f, s->toplcd.disp);
    Z63_GET_POD(f, s->toplcd.state);
    Z63_GET_POD(f, s->toplcd.line);
    Z63_GET_POD(f, s->toplcd.at);
    Z63_GET_POD(f, s->toplcd.row);
    Z63_GET_POD(f, s->toplcd.mem);

    Z63_GET_POD(f, s->hdmi.regs);
    Z63_GET_POD(f, s->hdmi.hpd);
    Z63_GET_POD(f, s->hdmi.connected);
    Z63_GET_POD(f, s->hdmi.initialized);
    Z63_GET_POD(f, s->hdmi.scdc);

    Z63_GET_POD(f, s->usb.exs_regs);
    Z63_GET_POD(f, s->usb.phy_regs);
    Z63_GET_POD(f, s->usb.assist_regs);
    Z63_GET_POD(f, s->usb.assist_is);
    Z63_GET_POD(f, s->usb.cfexpress_card_out);
    Z63_GET_POD(f, s->usb.sd_card_present);
    s->storage.card_present = s->usb.sd_card_present;
    if (qemu_get_byte(f)) {
        if (!s->usb.ctl) { return -EINVAL; }
        Z63_GET_POD(f, s->usb.ctl->regs);
        Z63_GET_POD(f, s->usb.ctl->evt);
        Z63_GET_POD(f, s->usb.ctl->dctl);
        Z63_GET_POD(f, s->usb.ctl->dsts);
        Z63_GET_POD(f, s->usb.ctl->dalepena);
        Z63_GET_POD(f, s->usb.ctl->ep);
        Z63_GET_POD(f, s->usb.ctl->on_bus);
    }

    for (unsigned i = 0; i < Z63_SD_FILES; i++) {
        Z63_GET_POD(f, s->storage.file[i].words);
        Z63_GET_POD(f, s->storage.file[i].written);
    }
    Z63_GET_POD(f, s->nand.regs);
    Z63_GET_POD(f, s->nand.features);

    Z63_GET_POD(f, s->nor.regs);
    z63_vm_get_timer(f, s->nor.cmd_timer);
    z63_vm_get_timer(f, s->nor.media_timer);
    Z63_GET_POD(f, s->nor.wel);
    Z63_GET_POD(f, s->nor.busy);
    Z63_GET_POD(f, s->nor.program_active);
    Z63_GET_POD(f, s->nor.flags);
    Z63_GET_POD(f, s->nor.response);
    Z63_GET_POD(f, s->nor.command);
    Z63_GET_POD(f, s->nor.cmd_address);
    Z63_GET_POD(f, s->nor.offset);
    Z63_GET_POD(f, s->nor.length);
    Z63_GET_POD(f, s->nor.received);
    Z63_GET_POD(f, s->nor.erase_length);
    Z63_GET_POD(f, s->nor.program);

    Z63_GET_POD(f, s->mov_tenc.words);
    Z63_GET_POD(f, s->mov_tenc.secondary_words);
    Z63_GET_POD(f, s->mov_tenc.pending);
    Z63_GET_POD(f, s->mov_tenc.interrupt_mask);
    Z63_GET_POD(f, s->mov_tenc.fifo);
    Z63_GET_POD(f, s->mov_tenc.fifo_count);
    Z63_GET_POD(f, s->mov_tenc.gate);
    Z63_GET_POD(f, s->mov_tenc.core_enabled);
    Z63_GET_POD(f, s->mov_tenc.reset_asserted);
    Z63_GET_POD(f, s->mov_tenc.start_armed);
    Z63_GET_POD(f, s->mov_tenc.stream_armed);
    Z63_GET_POD(f, s->mov_tenc.secondary_started);
    Z63_GET_POD(f, s->mov_tenc.command_active);
    Z63_GET_POD(f, s->mov_tenc.completion_owned);

    Z63_GET_POD(f, s->mov_tdec.words);
    Z63_GET_POD(f, s->mov_tdec.secondary_words);
    Z63_GET_POD(f, s->mov_tdec.pending);
    Z63_GET_POD(f, s->mov_tdec.interrupt_mask);
    Z63_GET_POD(f, s->mov_tdec.gate);
    Z63_GET_POD(f, s->mov_tdec.core_enabled);
    Z63_GET_POD(f, s->mov_tdec.reset_asserted);
    Z63_GET_POD(f, s->mov_tdec.start_armed);
    Z63_GET_POD(f, s->mov_tdec.stream_armed);
    Z63_GET_POD(f, s->mov_tdec.secondary_started);
    Z63_GET_POD(f, s->mov_tdec.command_active);
    Z63_GET_POD(f, s->mov_tdec.completion_owned);

    for (unsigned i = 0; i < ARRAY_SIZE(z63_dspipc); i++) {
        Z63_GET_POD(f, z63_dspipc[i].regs);
        z63_vm_get_timer(f, z63_dspipc[i].boot_timer);
        Z63_GET_POD(f, z63_dspipc[i].booted);
        Z63_GET_POD(f, z63_dspipc[i].run);
        Z63_GET_POD(f, z63_dspipc[i].state);
        Z63_GET_POD(f, z63_dspipc[i].reply);
        Z63_GET_POD(f, z63_dspipc[i].reply_head);
        Z63_GET_POD(f, z63_dspipc[i].reply_count);
    }
    Z63_GET_POD(f, z63_tl4_ipc.regs);
    z63_vm_get_timer(f, z63_tl4_ipc.boot_timer);
    Z63_GET_POD(f, z63_tl4_ipc.audio_mode);
    Z63_GET_POD(f, z63_tl4_ipc.audio_src_bus);
    Z63_GET_POD(f, z63_tl4_ipc.audio_dst_bus);
    Z63_GET_POD(f, z63_tl4_ipc.boots);
    Z63_GET_POD(f, z63_tl4_ipc.packs);
    Z63_GET_POD(f, z63_tl4_ipc.pack_bytes);
    Z63_GET_POD(f, z63_tl4_ipc.reply);
    Z63_GET_POD(f, z63_tl4_ipc.reply_len);
    Z63_GET_POD(f, z63_tl4_ipc.reply_head);
    Z63_GET_POD(f, z63_tl4_ipc.reply_count);

    if (ver >= 2U) {
        Z63_GET_POD(f, s->ibis.shift_x_um);
        Z63_GET_POD(f, s->ibis.shift_y_um);
        Z63_GET_POD(f, s->ibis.last_cmd);
        Z63_GET_POD(f, s->ibis.last_sub);
        Z63_GET_POD(f, s->ibis.frames);
        Z63_GET_POD(f, s->ibis.words);

        Z63_GET_POD(f, s->lens.mount_present);
        Z63_GET_POD(f, s->lens.profile_active);
        Z63_GET_POD(f, s->lens.profile_name);
        s->lens.profile_name[sizeof(s->lens.profile_name) - 1] = '\0';
        Z63_GET_POD(f, s->lens.focal_min_code);
        Z63_GET_POD(f, s->lens.focal_max_code);
        Z63_GET_POD(f, s->lens.focal_min_mm);
        Z63_GET_POD(f, s->lens.focal_max_mm);
        Z63_GET_POD(f, s->lens.ap_wide_av12);
        Z63_GET_POD(f, s->lens.ap_tele_av12);
        Z63_GET_POD(f, s->lens.proto_level);
        Z63_GET_POD(f, s->lens.vr_capable);
        Z63_GET_POD(f, s->lens.ring_capable);
        Z63_GET_POD(f, s->lens.ring_seq);
        Z63_GET_POD(f, s->lens.ring_delta);
        Z63_GET_POD(f, s->lens.ring_events);
        Z63_GET_POD(f, s->lens.focus_max);
        Z63_GET_POD(f, s->lens.fw_motor_cmds);
        Z63_GET_POD(f, s->lens.host_motor_cmds);
        Z63_GET_POD(f, s->lens.motor_steps_total);
        Z63_GET_POD(f, s->lens.last_motor_cmd);
        Z63_GET_POD(f, s->lens.vr_cmds);
        Z63_GET_POD(f, s->lens.ctrl_cmds);
        Z63_GET_POD(f, s->lens.last_sharpness);
        Z63_GET_POD(f, s->lens.best_sharpness);
        Z63_GET_POD(f, s->lens.best_focus_pos);
        Z63_GET_POD(f, s->lens.last_frame_idx);
        Z63_GET_POD(f, s->lens.last_frame_count);
        Z63_GET_POD(f, s->lens.af_sweeps);

        Z63_GET_POD(f, s->hdmac.audio_rec_active);
        Z63_GET_POD(f, s->hdmac.audio_rec_rx_blocks);
        Z63_GET_POD(f, s->hdmac.audio_rec_last_w5_pics);
        Z63_GET_POD(f, s->hdmac.audio_arm_seq);
        Z63_GET_POD(f, s->hdmac.audio_arm_counter);

        Z63_GET_POD(f, s->ipcu.mb);
        Z63_GET_POD(f, s->ipcu.tx_count);
        Z63_GET_POD(f, s->ipcu.ack_count);

        if (s->linet.enabled) {
            for (unsigned i = 0; i < Z63_LINET_MAX_CONNS; i++) {
                if (s->linet.conns[i].fd > 0) {
                    z63_linet_tcp_close(&s->linet.conns[i]);
                }
            }
        }
        Z63_GET_POD(f, s->linet.enabled);
        Z63_GET_POD(f, s->linet.guest_up);
        Z63_GET_POD(f, s->linet.l2_mode);
        Z63_GET_POD(f, s->linet.guest_mac);
        Z63_GET_POD(f, s->linet.tx_head);
        Z63_GET_POD(f, s->linet.tx_tail);
        Z63_GET_POD(f, s->linet.rx_head);
        Z63_GET_POD(f, s->linet.rx_tail);
        Z63_GET_POD(f, s->linet.tx_pkts);
        Z63_GET_POD(f, s->linet.rx_pkts);
        Z63_GET_POD(f, s->linet.tcp_accepts);
        Z63_GET_POD(f, s->linet.udp_fwds);
        Z63_GET_POD(f, s->linet.next_ephemeral);
        Z63_GET_POD(f, s->linet.ip_ident);
        Z63_GET_POD(f, s->linet.last_peer_ip);
    }

    if (ver >= 4U) {
        Z63_GET_POD(f, s->ae.initialized);
        Z63_GET_POD(f, s->ae.last_rot_main);
        Z63_GET_POD(f, s->ae.last_rot_sub);
        Z63_GET_POD(f, s->ae.rot_synced);
        Z63_GET_POD(f, s->ae.tv24);
        Z63_GET_POD(f, s->ae.av24);
        Z63_GET_POD(f, s->ae.sv192);
        Z63_GET_POD(f, s->ae.last_touch_tv24);
        Z63_GET_POD(f, s->ae.last_iso_set);
        Z63_GET_POD(f, s->ae.last_mode);
        Z63_GET_POD(f, s->ae.updates);
        Z63_GET_POD(f, s->ae.last_pub_tv192);
        Z63_GET_POD(f, s->ae.last_pub_av192);
        Z63_GET_POD(f, s->ae.last_pub_sv192);
        Z63_GET_POD(f, s->ae.pub_valid);
        Z63_GET_POD(f, s->ae.iso_was_held);
        Z63_GET_POD(f, s->ae.iso_grace_ticks);
        Z63_GET_POD(f, s->ae.kick_budget);
        Z63_GET_POD(f, s->ae.osd_init_guard);
        Z63_GET_POD(f, s->ae.cold_boot_done);
        Z63_GET_POD(f, s->ae.widgets_pending);
        Z63_GET_POD(f, s->ae.iso_pre_man_sv192);
        Z63_GET_POD(f, s->ae.user_base_sv192);
        z63_vm_get_timer(f, s->ae.timer);
        s->ae.wtbl_scanned = false;
        s->ae.n_tv_w = s->ae.n_ap_w = s->ae.n_iso_w = 0;
        s->ae.next_full_tick_ms = 0;
        s->ae.clamp_boost_until_ms = 0;
    } else {
        /* Legacy v1-v3 snapshots: pre_load cleared stale AE state; mark warm
         * LiveView snapshots cold_boot_done so cold_vis_init is not replayed. */
        if (s->scanout.frames_video >= 2 && s->scanout.frames_fetched >= 2) {
            s->ae.cold_boot_done = true;
        }
        if (s->ae.enabled && s->ae.timer) {
            timer_mod(s->ae.timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 80);
        }
    }

    uint32_t tail = qemu_get_be32(f);
    if (tail != (Z63_VMSTATE_MAGIC ^ 0xFFFFFFFFU)) {
        return -EINVAL;
    }

    /* Rebuild NoC Group 12 SDIO dma_ext_alias[0..3] windows from restored vpipe */
    for (unsigned idx = 0; idx < 4; idx++) {
        uint32_t *we = &s->vpipe[(0x9c040 + (8 + idx * 2) * 0x20) / 4];
        uint32_t *wo = &s->vpipe[(0x9c040 + (9 + idx * 2) * 0x20) / 4];
        uint64_t r_reg = (uint64_t)we[4] | ((uint64_t)we[5] << 32);
        uint64_t w_reg = (uint64_t)wo[4] | ((uint64_t)wo[5] << 32);
        if (r_reg && w_reg && r_reg != w_reg) {
            z63_storage_reset_ext_window(&s->storage, idx);
        } else {
            uint64_t target_reg = w_reg ? w_reg : r_reg;
            if (target_reg == 0) {
                z63_storage_reset_ext_window(&s->storage, idx);
            } else {
                uint64_t pa = 0x800000000ULL + (target_reg & 0xfffffffc0ULL);
                z63_storage_sync_ext_window(&s->storage, idx, pa);
            }
        }
    }

    /* Re-assert device-level IRQ outputs from restored register state */
    z63_ipu_update_irq(&s->ipu);
    z63_ipcu_update_irqs(&s->ipcu);
    for (unsigned c = 0; c < Z63_HDMAC_CHANS; c++) {
        z63_hdmac_irq(&s->hdmac, c);
    }

    /* Schedule an immediate scanout refresh on resume so live.bin & frame.ppm
     * present the restored LiveView image within milliseconds of cont. */
    s->scanout.frames = (s->scanout.frames + 29) / 30 * 30;
    if (s->scanout.timer) {
        timer_mod_ns(s->scanout.timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    }
    return 0;
}

static const VMStateInfo z63_vmstate_info = {
    .name = "nikon-z63-state",
    .get = z63_vmstate_get,
    .put = z63_vmstate_put,
};

static int z63_vmstate_pre_load(void *opaque)
{
    NikonZ63State *s = opaque;
    /* Cancel any in-flight command dial timer and clear stale host AE state
     * before restoring a snapshot. */
    z63_mcuin_reset_dials();
    z63_ae_reset(&s->ae);
    z63_scanout_fc_invalidate(&s->scanout, true);
    return 0;
}

static const VMStateDescription vmstate_nikon_z63 = {
    .name = "nikon-z63-machine",
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_load = z63_vmstate_pre_load,
    .fields = (const VMStateField[]) {
        {
            .name = "state",
            .size = sizeof(NikonZ63State),
            .info = &z63_vmstate_info,
            .flags = VMS_SINGLE,
            .offset = 0,
        },
        VMSTATE_END_OF_LIST()
    }
};

#endif /* HW_ARM_NIKON_Z63_VMSTATE_H */
