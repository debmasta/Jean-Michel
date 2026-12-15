/* SPDX-License-Identifier: GPL-3.0-only */
/* Jean-Michel: Bluetooth audio out (A2DP source, SBC) to headphones and speakers, MENU > BT. The same port as PlayLoop
 * FM BT's (debmasta/playloop-fm firmware/playloop/fm1_bta.c) and GR!MM BT's: the stack is Henri David's own Bluetooth
 * stack from Optimist (firmware/bt/br: inquiry, page, Secure Simple Pairing, L2CAP, AVDTP, AOSP's SBC encoder with every
 * 64-bit product through a helper, firmware/bsp/docs/CPU.md in playloop-fm; firmware/bt/ble: the shared radio start-up),
 * as fm1-base carries it (GPL-3.0-only OR MPL-2.0, taken here under GPL-3.0; the SBC encoder Apache-2.0, micro-ecc
 * BSD-2-Clause: firmware/bt/NOTICE.md). The radio's drivers are felucca-bsp's (firmware/upd).
 *
 * The audio interrupt only drops its half (16 bit) into a ring; the main loop encodes it (SBC) and queues the packets.
 * While the headphones play, the FM-1's own output is silent. Kept: our BR/EDR address and up to 4 remembered devices
 * with their link keys, in the flash sector Jean-Michel leaves free (0xFB000). Included by felucca.c after the flash
 * driver. */
#define FELUCCA_BT_AUDIO 1
#define FELUCCA_BT_AFH 1                        /* the channels a headset fails on leave the hopping (bt_afh.c) */
#define FELUCCA_BLE 0                           /* no BLE here: the radio is BR/EDR's (the update's BLE: upd_ble.c) */
#define FELUCCA_BT_DIAG 0
#define FELUCCA_DUAL 0
#define FM1B_BTA_MEM 0
#define BLE_RAW_PIPE 1                          /* (the update's BLE is upd_ble.c's: no stand-ins here) */
#define FM1_BLE_NO_ISR 1                        /* (its interrupt entries are upd_ble.c's too) */
/* the memory: the stack's state and buffers in the SRAM below the RAM (.lowram, app.ld: zeroed at boot) */
#define JB_LOW __attribute__((section(".lowram")))
#define IN_POOL
#define BTI_DMA_ATTR
#define BTA_ATTR JB_LOW
#define BP_MQ_ATTR JB_LOW
#define BP_MQ 24u                               /* (~210 ms of the stream queued) */
#define BTI_RING_ATTR JB_LOW
#define BT_HEAP JB_LOW
#define BTI_RING 12u
#define BA_ATTR JB_LOW
#define SY_TPS_Q8 (24000000u * 256u / 44100u)   /* TIMER4 ticks a sample, Q8 (bt_acl.c's latency figure) */
#ifndef RING_PUBLISH
#define RING_PUBLISH() __asm__ volatile("" ::: "memory")
#endif
#define JB_SEC 0xFB000u                         /* (fm1_flash.h: 0xFB000..0xFBFFF stays free in Jean-Michel) */

static void fm1_irq_unmask(uint32_t n) { FM1_ICFG(n) |= 1u << ((n & 7u) * 4u); }   /* (fm1_irq.h has the mask only) */

/* no console: the stack's prints compile to nothing; its option parser's two helpers */
static void con_puts(const char *s) { (void)s; }
static void con_putc(char c) { (void)c; }
static void con_hex(uint32_t v, uint32_t n) { (void)v, (void)n; }
static void con_dec(uint32_t v) { (void)v; }
static uint32_t con_num(const char **p, int *ok)
{
    const char *s = *p;
    uint32_t v = 0, n = 0;
    while (*s == ' ')
        s++;
    for (; *s >= '0' && *s <= '9'; s++, n++)
        v = v * 10u + (uint32_t)(*s - '0');
    *ok = n > 0;
    *p = s;
    return v;
}
static int con_word(const char **p, const char *w)
{
    const char *s = *p;
    while (*s == ' ')
        s++;
    while (*w && *s == *w)
        s++, w++;
    if (*w || (*s && *s != ' '))
        return 0;
    *p = s;
    return 1;
}

#include "../bt/br/bt_audio.h"
struct ble_rf_trims;
static int jb_trims(struct ble_rf_trims *t);
#define BTI_RADIO_TRIMS jb_trims
#include "../bt/br/bt_inq.c"

/* the SDK board's values for the three constant records (fm1-base RF-CALIBRATION.md §3.1, §3.3, §3.4), as GR!MM BT */
static const struct ble_rf_trims JB_TRIMS = {{0x0B, 0x0B}, {1, 7, 4, 7, 11, 1, 7}, {0}, {0}};
static int jb_trims(struct ble_rf_trims *t)
{
    *t = JB_TRIMS;
    fm1_rf_cal_on = 1;
    return 1;
}

/* ---- the audio ring: the audio interrupt writes, the main loop reads */
#define JB_RN 1536u                             /* ~35 ms: the longest the main loop may stand still */
static int16_t jb_ring[2u * JB_RN] JB_LOW;
static volatile uint32_t jb_rw, jb_rr, jb_drop;
static volatile uint8_t jb_streaming;           /* the headphones play: the FM-1's own output silent */
static volatile uint8_t jb_open;
static inline int16_t jb_s16(int32_t v)         /* a 24-bit word (Q15 << 7) as 16 bit, rounded */
{
    v = (v + 64) >> 7;
    return (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
}
static int jb_feed(const int32_t *o, uint32_t n)   /* the audio interrupt -> 1: streaming (mute the DAC) */
{
    uint32_t w = jb_rw, i, at;
    if (!jb_open)
        return 0;
    if (w - jb_rr + n > JB_RN) {                /* (full: this half left out) */
        jb_drop++;
        return jb_streaming;
    }
    at = w % JB_RN;
    for (i = 0; i < n; i++) {
        jb_ring[2u * at] = jb_s16(o[2u * i]);
        jb_ring[2u * at + 1u] = jb_s16(o[2u * i + 1u]);
        if (++at == JB_RN) at = 0;
    }
    RING_PUBLISH();
    jb_rw = w + n;
    return jb_streaming;
}
/* each stream begins with 300 ms of silence, then a 200 ms fade-in: the link's first packets carry nothing loud */
#define JB_HUSH 13230u
#define JB_RAMP 8820u
static uint32_t jb_hush = JB_HUSH, jb_ramp;
static void jb_pump(void)
{
    int32_t q[64];
    uint32_t i, r;
    jb_open = bta.mode != BTA_OFF;
    if (!jb_open) {
        jb_rr = jb_rw, jb_streaming = 0, jb_hush = JB_HUSH, jb_ramp = 0;
        return;
    }
    for (r = jb_rr; jb_rw - r >= 32u; r += 32u) {
        for (i = 0; i < 32u; i++) {
            uint32_t at = 2u * ((r + i) % JB_RN);
            q[2u * i] = jb_ring[at], q[2u * i + 1u] = jb_ring[at + 1u];
        }
        if (jb_hush) {
            for (i = 0; i < 64u; i++)
                q[i] = 0;
            jb_hush = jb_hush > 32u ? jb_hush - 32u : 0u;
        } else if (jb_ramp < JB_RAMP) {
            int32_t g = (int32_t)(jb_ramp * 256u / JB_RAMP);
            for (i = 0; i < 64u; i++)
                q[i] = q[i] * g >> 8;
            jb_ramp += 32u;
        }
        if (!bt_audio_feed(q, 32u)) {           /* (not streaming: what is waiting dropped; the next stream starts quiet) */
            r = jb_rw;
            jb_streaming = 0, jb_hush = JB_HUSH, jb_ramp = 0;
            break;
        }
        jb_streaming = 1;
    }
    jb_rr = r;
}

/* ---- what is kept: sector JB_SEC, [magic][length][crc32] then the record */
#define JB_MAGIC 0x31414D4Au                    /* "JMA1" */
struct jb_rec {
    uint8_t own[6], own_set, nmem;
    struct bta_mem mem[BTA_MEMS];
};
static struct jb_rec jb_rec JB_LOW;
static uint8_t jb_dirty;
static uint32_t jb_crc(const uint8_t *p, uint32_t n)
{
    uint32_t c = 0xFFFFFFFFu, k;
    while (n--) {
        c ^= *p++;
        for (k = 0; k < 8u; k++)
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}
static uint8_t jb_buf[12 + sizeof(struct jb_rec)] JB_LOW __attribute__((aligned(4)));
static void jb_load(void)                       /* at power-on (a bad or no record: nothing kept) */
{
    uint32_t h[3];
    if (!flash_ok || st_read(JB_SEC, jb_buf, sizeof jb_buf))
        return;
    ble_cpy((uint8_t *)h, jb_buf, sizeof h);
    if (h[0] != JB_MAGIC || h[1] != sizeof jb_rec || jb_crc(jb_buf + 12, h[1]) != h[2])
        return;
    ble_cpy((uint8_t *)&jb_rec, jb_buf + 12, sizeof jb_rec);
    ble_cpy(bta.own, jb_rec.own, sizeof bta.own);
    bta.own_set = jb_rec.own_set;
    ble_cpy((uint8_t *)bta.mem, (const uint8_t *)jb_rec.mem, sizeof bta.mem);
    bta.nmem = jb_rec.nmem <= BTA_MEMS ? jb_rec.nmem : 0u;
}
static int jb_save(void)
{
    uint32_t h[3], took;
    ble_cpy(jb_rec.own, bta.own, sizeof bta.own);
    jb_rec.own_set = bta.own_set;
    ble_cpy((uint8_t *)jb_rec.mem, (const uint8_t *)bta.mem, sizeof jb_rec.mem);
    jb_rec.nmem = bta.nmem;
    h[0] = JB_MAGIC; h[1] = (uint32_t)sizeof jb_rec; h[2] = jb_crc((const uint8_t *)&jb_rec, sizeof jb_rec);
    ble_cpy(jb_buf, (const uint8_t *)h, sizeof h);
    ble_cpy(jb_buf + 12, (const uint8_t *)&jb_rec, sizeof jb_rec);
    if (!flash_ok || fl_erase4k(JB_SEC, &took))
        return -1;
    if (fl_write(JB_SEC + 12u, jb_buf + 12, sizeof jb_rec))
        return -1;
    return fl_write(JB_SEC, jb_buf, 12);        /* the header last: it commits */
}
static int jb_settled(void)                     /* nothing half-way on the radio: a flash window is safe now */
{
    uint32_t st = bta_state();
    return bta.mode == BTA_OFF || !(st == BTA_S_SCANNING || st == BTA_S_PAGING || st == BTA_S_LINKED || st == BTA_S_SETUP);
}

/* ---- the radio's start-up, once: some of its steps leave the flash (XIP) unusable for a moment, and the audio and
 * key interrupts (and the second core's voices, started from the audio's) run from the flash. So: the output silenced,
 * both masked, a moment for the second core to finish its half, the start-up, both back */
/* where Bluetooth was when the FM-1 last reset (.noinit; main.c jb_reset_report shows it at the next boot):
 * 0x7B000000 | step. 1 ON asked, 2 radio start, 3 radio started, 4 back, 5 the stack started, 6 ON done,
 * 7..9 the main loop's polling (7 before the radio's poll, 8 before the audio pump, 9 after) */
uint32_t jb_crumb __attribute__((section(".noinit.jb")));
#define JB_CRUMB(n) (jb_crumb = 0x7B000000u | (uint32_t)(n))
static void jb_radio_up(void)
{
    uint32_t cfg[16], i;
    if (bti_st.rf_up)
        return;
    fm1_irq_mask(FM1_IRQ_ALNK0);               /* (the audio first: the second core's last half done) */
    fm1_delay_ms(10);
    for (i = 0; i < 16u; i++) {                /* every interrupt held while the flash may be off (Jean-Michel runs
                                                * more of them than PlayLoop: the MIDI jack's, USB's..), its priority kept */
        cfg[i] = FM1_ICFG(i * 8u);
        FM1_ICFG(i * 8u) = cfg[i] & ~0x11111111u;
    }
    __asm__ volatile("csync" ::: "memory");
    fm1_ble_step(FM1_BLE_STEP_RF_INIT);         /* (a reset inside it: main.c shows where, at the next boot) */
    JB_CRUMB(2);
    (void)bti_radio_up();
    JB_CRUMB(3);
    fm1_ble_bc.now = 0;
    for (i = 0; i < 16u; i++)
        FM1_ICFG(i * 8u) = cfg[i];
    __asm__ volatile("csync" ::: "memory");
    fm1_irq_unmask(FM1_IRQ_ALNK0);
}

static void jb_radio_boot(void)                 /* the update's boot (upd/jm_upd.c): nothing else runs */
{
    fm1_ble_step(FM1_BLE_STEP_RF_INIT);         /* (a reset inside it: main.c shows where, at the next boot) */
    (void)bti_radio_up();
    fm1_ble_bc.now = 0;
}   /* the update's boot (upd/jm_upd.c): nothing else runs */

/* ---- the main loop: the receptions; after a fresh pairing the link is let go and the device paged again with the
 * new key, up to JB_TRIES pages JB_GAP_MS apart */
#define JB_TRIES 5u
#define JB_GAP_MS 4000u
static uint8_t jb_tries, jb_sel;
static uint32_t jb_t, jb_msg_t;
static const char *jb_msg;                      /* a word for the menu, a few seconds */
static void jb_say(const char *m) { jb_msg = m; jb_msg_t = fm1_ms; }
static int jb_playing(void);
static void jb_poll(void)
{
    uint32_t c = jb_crumb & 0xFFu;
    if (c >= 6u)
        JB_CRUMB(7);
    bti_poll();
    if (c >= 6u)
        JB_CRUMB(8);
    jb_pump();
    if (c >= 6u)
        JB_CRUMB(9);
    if (bta.key_new) {                          /* (our address made, a device bonded or forgotten: kept when quiet) */
        bta.key_new = 0;
        jb_dirty = 1;
    }
    if (jb_dirty && jb_settled() && !song.playing) {
        jb_dirty = 0;
        if (jb_save())
            jb_say("NOT SAVED");
    }
    if (bta.mode == BTA_OFF)
        return;
    if (bta_rejoin()) {
        jb_tries = 1;
        jb_t = fm1_ms;
        jb_say("PAIRED");
        return;
    }
    if (bta_lost())
        jb_say("LOST");
    if (jb_tries && bta_state() == BTA_S_STREAMING)
        jb_tries = 0;
    else if (jb_tries && bta_state() == BTA_S_FAILED && fm1_ms - jb_t >= JB_GAP_MS) {
        if (jb_tries >= JB_TRIES || !bta.nmem) {
            jb_tries = 0;
            jb_say("NO ANSWER");
        } else {
            jb_tries++;
            jb_t = fm1_ms;
            (void)bta_page(bta.mem[0].addr);
        }
    }
}

/* ---- the menu's calls (ui_menu.c, section BT) */
static int jb_found_of_row(uint32_t r)          /* -> the found device's index, -1: a remembered one or none */
{
    uint32_t i, k = bta.nmem;
    if (r < bta.nmem)
        return -1;
    for (i = 0; i < bta.n; i++)
        if (!bta_mem_of(bta.d[i].addr) && k++ == r)
            return (int)i;
    return -1;
}
static uint32_t jb_rows(void)                   /* the remembered devices first (0: the last one used), then the found */
{
    uint32_t n = bta.nmem, i;
    for (i = 0; i < bta.n; i++)
        if (!bta_mem_of(bta.d[i].addr))
            n++;
    return n;
}
static const char *jb_row_name(uint32_t r)      /* row r's name, "*" before a remembered one; "-" none */
{
    static char b[20];
    int f;
    if (r < bta.nmem) {
        b[0] = '*';
        str_cpy(b + 1, bta.mem[r].name, 18u);
    } else if ((f = jb_found_of_row(r)) >= 0)
        str_cpy(b, bta_dev_name((uint32_t)f), 19u);
    else
        str_cpy(b, "-", sizeof b);
    {
        char *p;
        for (p = b; *p; p++) if (*p >= 'a' && *p <= 'z') *p = (char)(*p - 32);   /* (the menu's font: capitals) */
    }
    return b;
}
static void jb_power(int on)
{
    if (on) {
        JB_CRUMB(1);
        jb_radio_up();
        JB_CRUMB(4);
        if (bta.mode == BTA_OFF) {
            bta_start(BTA_MAN);
            JB_CRUMB(5);
            if (bta.nmem && bta_page(bta.mem[0].addr))   /* (the last device used: connected again, a few tries) */
                jb_tries = 1, jb_t = fm1_ms;
        }
        JB_CRUMB(6);
    } else if (bta.mode != BTA_OFF) {
        bta_stop();
        jb_tries = 0;
    }
    if (!on)
        jb_crumb = 0;
}
static void jb_scan(void)
{
    jb_radio_up();
    if (bta.mode == BTA_OFF)
        bta_start(BTA_MAN);
    bta_scan(1);
    jb_sel = 0;
}
static void jb_pick(int d)                      /* DEVICE: the row up / down */
{
    uint32_t n = jb_rows();
    if (!n) { jb_sel = 0; return; }
    jb_sel = (uint8_t)((jb_sel + (d > 0 ? 1u : n - 1u)) % n);
}
static void jb_connect(void)                    /* CONNECT: the row's device; the one playing: hung up */
{
    uint32_t r = jb_sel;
    int f;
    if (jb_playing()) {
        bta_hangup();
        jb_tries = 0;
        return;
    }
    jb_radio_up();
    if (bta.mode == BTA_OFF)
        bta_start(BTA_MAN);
    jb_tries = 0;
    if (r < bta.nmem) {
        if (r)
            bta_front(r);
        jb_sel = 0;
        if (bta_page(bta.mem[0].addr))
            jb_tries = 1, jb_t = fm1_ms;
        return;
    }
    if ((f = jb_found_of_row(r)) >= 0) {
        bta_pick((uint32_t)f);
        jb_sel = 0;
    }
}
static void jb_forget(void)
{
    if (jb_sel < bta.nmem) {
        bta_forget(jb_sel);
        bta.key_new = 1;
        jb_sel = 0;
    }
}
static const char *jb_status(void)              /* a fresh word (a few seconds), else the state */
{
    static const char *const N[13] = {"OFF", "SCANNING", "FOUND", "NONE FOUND", "CONNECTING", "LINKED", "SETTING UP",
                                      "PLAYING", "REFUSED", "NO DEVICE", "FAILED", "READY", "UPDATE"};
    uint32_t st = bta_state();
    if (jb_msg && fm1_ms - jb_msg_t < 3000u)
        return jb_msg;
    return st < 13u ? N[st] : "?";
}
static uint32_t jb_sig(void)                    /* the menu redraws when this moves */
{
    return bta_state() * 7u + jb_rows() * 131u + jb_sel * 1031u + (jb_msg && fm1_ms - jb_msg_t < 3000u) * 7919u;
}
static int jb_playing(void)
{
    uint32_t st = bta_state();
    return st == BTA_S_STREAMING || st == BTA_S_LINKED || st == BTA_S_SETUP || st == BTA_S_PAGING;
}
static int jb_on(void) { return bta.mode != BTA_OFF; }
