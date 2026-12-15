/* SPDX-License-Identifier: GPL-3.0-only */
/* The update from a phone over Bluetooth LE, the firmware's side (included by felucca.c, after the flash driver):
 * MENU > SYS > PHONE UPDATE resets into a boot of its own; the screen and the keys until the install starts. What
 * keeps running while the flash is written over (the radio, Optimist's BLE stack, the frames, the writes) is
 * upd_ble.c, a unit the linker puts first in the flash (app.ld .upd_text); this side hands it the flash driver's RAM
 * functions, free RAM (the wavetables' band-limited copies: unused in this boot) and the write of the last sectors
 * (RAM code, then a reset). The page: debmasta.github.io/playloop-fm/nuage-maj/ (NUAGE's, PlayLoop's: the same). */
#include "upd_ble.h"

volatile uint32_t upd_flag __attribute__((section(".noinit")));

/* the P33 port's "or" with nothing called (fm1_sys.h's, inline): RAM code while the flash is busy */
FM1_INLINE void upd_p33_xfer_inl(uint8_t b)
{
    uint32_t n = 100000u;
    FM1_P33_DAT = b;
    FM1_P33_CON |= 1u << 4;
    (void)FM1_P33_CON;
    while ((FM1_P33_CON & (1u << 1)) && --n)
        ;
}
FM1_INLINE void upd_p33_or_inl(uint32_t a, uint8_t d)
{
    FM1_P33_CON &= ~(1u << 8);
    FM1_P33_CON |= 1u << 0;
    upd_p33_xfer_inl((uint8_t)((1u << 5) | ((a >> 8) & 3u)));
    upd_p33_xfer_inl((uint8_t)a);
    upd_p33_xfer_inl(d);
    FM1_P33_CON &= ~((1u << 0) | (1u << 8));
}

/* ---- the last sectors (the head, upd_ble.c's own): RAM code only, the interrupts off, then the reset */
static RAMFN void upd_write_ram(const struct upd_job *job, uint32_t n, uint8_t *chk)
{
    uint32_t j, took, t0;
    fl_app_open = 1;                           /* (the RAM driver may write the app area: FL_RANGE_OK) */
    for (j = 0; j < n; j++) {
        uint32_t off = job[j].off, tries, p, i;
        const uint8_t *src = job[j].src;
        for (tries = 0; tries < 3u; tries++) {
            int bad = 0;
            upd_p33_or_inl(FM1_P3_WDT_CON, 0x40);
            if (fl_erase4k_ram(off, &took)) bad = 1;
            for (p = 0; p < 4096u && !bad; p += 256u)
                if (fl_prog_ram(off + p, src + p, 256u, &took)) bad = 1;
            upd_p33_or_inl(FM1_P3_WDT_CON, 0x40);
            for (p = 0; p < 4096u && !bad; p += 256u) {
                (void)fl_read_ram(off + p, chk, 256u);
                for (i = 0; i < 256u; i++) if (chk[i] != src[p + i]) bad = 1;
            }
            if (!bad) break;
        }
    }
    t0 = FM1_T4_CNT;
    while ((uint32_t)(FM1_T4_CNT - t0) < 20000u * FM1_TICKS_PER_US) ;
    upd_p33_or_inl(FM1_P3_PR_PWR, 0x10);       /* (fm1_reboot) */
    for (;;) ;                                 /* (the watchdog, if the reset did not come) */
}

/* ---- the screen: a few lines, redrawn when they change */
static void upd_line(uint32_t y, const char *s, uint16_t c) { draw_text_box(0, y, 240, &FONT_S, s, c, 1); }

static void upd_main(void)
{
    static struct upd_hw hw;
    uint32_t prev = 0, sig = 0xFFFFFFFFu, blink = 0;
    {
        uint32_t f = irq_save(), id = FL_FAR(fl_jedec_ram)();
        flash_ok = FL_JEDEC_OK(id);
        irq_restore(f);
    }
    lcd_init();
    lcd_fill(0, 0, 240, 240, C_BLACK);
    fm1_input_init();
    bootguard.pending = 0;                     /* (this boot is not a loop: HOME or a power-off ends it) */
    hw.erase = fl_erase4k_ram;
    hw.prog = fl_prog_ram;
    hw.read = fl_read_ram;
    hw.finish = upd_write_ram;
#if JM_BTA
    hw.radio_up = jb_radio_boot;                /* (Bluetooth audio's start-up: one copy of it in the firmware) */
#endif
    hw.mem[0] = (uint8_t *)wt_mip;
    hw.len[0] = sizeof wt_mip;
    upd_ble_start(&hw, 0, 0);
    fm1_guard_lock_top();
    fm1_irq_enable_all();
    upd_ble_irqs(1);
    for (;;) {
        const struct upd_info *u = upd_get();
        uint32_t m = fm1_ticks() / (1000u * FM1_TICKS_PER_US), b, down, s;
        fm1_wdt_feed();
        upd_service();
        fm1_input_scan();
        b = fm1_in.buttons;
        down = b & ~prev;
        prev = b;
        if ((down >> panel.btn[B_HOME]) & 1u) {
            upd_say('q');
            fm1_delay_ms(100);
            fm1_reboot();
        }
        if (((down >> panel.btn[B_PLAY]) & 1u) && u->st == UPD_ASK) {
            lcd_fill(0, 0, 240, 240, C_BLACK);
            upd_line(60, "INSTALLING", C_WHITE);
            upd_line(96, "DO NOT TURN OFF", C_HI);
            upd_line(118, "IT RESTARTS BY ITSELF", C_HI);
            upd_line(210, "RED: LINK LOST, PAGE AGAIN", C_HI);
            fl_app_open = 1;                   /* (the RAM driver may write the app area from now on) */
            upd_stream();                      /* (never comes back: from here only upd_ble.c and RAM code run) */
        }
        blink = (m / 500u) & 1u;
        s = u->st * 7u + u->link * 3u + (u->link ? 0 : blink) + u->want * 131u;
        if (s != sig) {
            char t[40];
            sig = s;
            lcd_fill(0, 0, 240, 240, C_BLACK);
            upd_line(10, "JEAN-MICHEL UPDATE", C_WHITE);
            upd_line(40, "BLUETOOTH LE", C_HI);
            str_cpy(t, upd_name(), sizeof t);
            upd_line(64, t, C_HI);
            upd_line(96, u->link ? "PHONE CONNECTED" : blink ? "WAITING FOR THE PHONE" : "", C_WHITE);
            if (u->st == UPD_ASK) {
                upd_line(150, "PLAY: INSTALL", C_WHITE);
            }
            upd_line(214, "HOME: BACK", C_HI);
        }
    }
}

/* MENU > SYS > PHONE UPDATE: the work kept, then a reset into the update */
UI_SMALL static void jm_upd_enter(void)
{
    fm1_audio_stop();
#if FELUCCA_ARRANGER
    persist_flush_now();                       /* (live sections, song, project: RAM-only so far) */
#endif
    lcd_fill(0, 0, 240, 240, C_BLACK);
    draw_text_box(0, 100, 240, &FONT_S, "PHONE UPDATE", C_WHITE, 1);
    upd_flag = UPD_MAGIC;
    bootguard.pending = 0;
    fm1_delay_ms(30);
    fm1_reboot();
}
