/*
 * Status screen for the Corne Bluetooth -> USB receiver (HID Remapper running on
 * a nice!nano v2, with an MSP1503 128x128 OLED).
 *
 * HID Remapper forwards the keys. This file only adds the screen:
 *  - layer, batteries, modifiers and WPM come from the status advertisements
 *    the Corne's left half sends (prospector-zmk-module), which we pick up with
 *    a passive scan listener;
 *  - the link state (paired / pairing / no keyboard) comes from two hooks in
 *    HID Remapper's main.cc.
 *
 *   +------------------------------+
 *   | Corne                    BT3 |
 *   |------------------------------|
 *   |           NUM-NAV            |
 *   |  (bongo cat)   WPM      74   |
 *   |                     max 92   |
 *   |  .:|||:. .:||:.   (WPM 5min) |
 *   | L [####  ] 85  R [###  ] 62  |
 *   | [CTL][OPT][CMD][SFT]         |
 *   |      USB <- Corne  OK        |
 *   +------------------------------+
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <string.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/device.h>
#include <zephyr/drivers/display.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/util.h>

#include <lvgl.h>
#include <lvgl_zephyr.h>

LOG_MODULE_REGISTER(receiver_screen, LOG_LEVEL_INF);

/* Full layer names (the advertisement only carries 4 characters). */
static const char *const layer_names[] = {"QWERTY", "NUM-NAV", "SYMBOLS", "FUNCTION"};

/* Blank the OLED after this long without any change, to avoid burn-in. */
#define IDLE_BLANK_MS (5 * 60 * 1000)
/* Forget the keyboard's status after this long without an advertisement. */
#define ADV_TIMEOUT_MS (30 * 1000)
#define TICK_MS 50

/* ---- Status advertisement (prospector-zmk-module v2.x, 26 bytes) ---- */

struct status_adv {
    uint8_t manufacturer_id[2]; /* 0xFF 0xFF */
    uint8_t service_uuid[2];    /* 0xAB 0xCD */
    uint8_t version;
    uint8_t battery_level; /* central (left) half */
    uint8_t active_layer;
    uint8_t profile_slot; /* [2:0] = BT profile */
    uint8_t connection_count;
    uint8_t status_flags;
    uint8_t device_role;
    uint8_t device_index;
    uint8_t peripheral_battery[3]; /* [0] = right half */
    char layer_name[4];
    uint8_t keyboard_id[4];
    uint8_t modifier_flags;
    uint8_t wpm_value;
    uint8_t channel;
} __packed;

BUILD_ASSERT(sizeof(struct status_adv) == 26);

#define FLAG_USB_HID_READY BIT(3)
#define FLAG_BLE_CONNECTED BIT(4)
#define ROLE_PERIPHERAL 2

#define MOD_LCTL BIT(0)
#define MOD_LSFT BIT(1)
#define MOD_LALT BIT(2)
#define MOD_LGUI BIT(3)
#define MOD_RCTL BIT(4)
#define MOD_RSFT BIT(5)
#define MOD_RALT BIT(6)
#define MOD_RGUI BIT(7)

struct kb_state {
    bool valid;
    int layer;
    char layer_name[5];
    int profile;
    bool usb_ready;
    bool ble_connected;
    uint8_t bat[2];
    uint8_t modifiers;
    uint8_t wpm;
};

static struct k_spinlock lock;
static struct kb_state latest;   /* written from the BT RX thread */
static int64_t latest_at;
static uint32_t latest_seq;
static int link_count;           /* connected Bluetooth keyboards */
static bool link_pairing;        /* HID Remapper is in pairing mode */

static void on_scan_recv(const struct bt_le_scan_recv_info *info, struct net_buf_simple *ad) {
    struct net_buf_simple buf = *ad;

    while (buf.len > 1) {
        uint8_t len = net_buf_simple_pull_u8(&buf);
        if (len == 0 || len > buf.len) {
            return;
        }
        uint8_t type = net_buf_simple_pull_u8(&buf);
        len--;
        const uint8_t *data = net_buf_simple_pull_mem(&buf, len);

        if (type != BT_DATA_MANUFACTURER_DATA || len < sizeof(struct status_adv)) {
            continue;
        }
        const struct status_adv *d = (const struct status_adv *)data;
        if (d->manufacturer_id[0] != 0xFF || d->manufacturer_id[1] != 0xFF ||
            d->service_uuid[0] != 0xAB || d->service_uuid[1] != 0xCD ||
            d->device_role == ROLE_PERIPHERAL) {
            continue;
        }

        struct kb_state s = {
            .valid = true,
            .layer = d->active_layer,
            .profile = d->profile_slot & 0x07,
            .usb_ready = (d->status_flags & FLAG_USB_HID_READY) != 0,
            .ble_connected = (d->status_flags & FLAG_BLE_CONNECTED) != 0,
            .bat = {d->battery_level, d->peripheral_battery[0]},
            .modifiers = d->modifier_flags,
            .wpm = d->wpm_value,
        };
        memcpy(s.layer_name, d->layer_name, 4);
        s.layer_name[4] = '\0';

        k_spinlock_key_t key = k_spin_lock(&lock);
        latest = s;
        latest_at = k_uptime_get();
        latest_seq++;
        k_spin_unlock(&lock, key);
        return;
    }
}

static struct bt_le_scan_cb scan_listener = {
    .recv = on_scan_recv,
};

/* Hooks called from HID Remapper (declared weak there). */
void receiver_screen_connections(int count) {
    k_spinlock_key_t key = k_spin_lock(&lock);
    link_count = count;
    k_spin_unlock(&lock, key);
}

void receiver_screen_pairing(bool pairing) {
    k_spinlock_key_t key = k_spin_lock(&lock);
    link_pairing = pairing;
    k_spin_unlock(&lock, key);
}

/* ---- Screen ---- */

static struct kb_state state;
static int shown_links = -1;
static bool shown_pairing;
static uint32_t shown_seq;

LV_IMAGE_DECLARE(bongo_cat_none);
LV_IMAGE_DECLARE(bongo_cat_left1);
LV_IMAGE_DECLARE(bongo_cat_left2);
LV_IMAGE_DECLARE(bongo_cat_right1);
LV_IMAGE_DECLARE(bongo_cat_right2);
LV_IMAGE_DECLARE(bongo_cat_both1);
LV_IMAGE_DECLARE(bongo_cat_both1_open);
LV_IMAGE_DECLARE(bongo_cat_both2);

/* Same frame sequences and speeds as englmaxi/zmk-dongle-display. */
static const lv_image_dsc_t *const idle_imgs[] = {&bongo_cat_both1_open, &bongo_cat_both1_open,
                                                  &bongo_cat_both1_open, &bongo_cat_both1};
static const lv_image_dsc_t *const slow_imgs[] = {
    &bongo_cat_left1,  &bongo_cat_both1, &bongo_cat_both1, &bongo_cat_right1, &bongo_cat_both1,
    &bongo_cat_both1, &bongo_cat_left1, &bongo_cat_both1, &bongo_cat_both1};
static const lv_image_dsc_t *const mid_imgs[] = {&bongo_cat_left2,  &bongo_cat_left1,
                                                 &bongo_cat_none,   &bongo_cat_right2,
                                                 &bongo_cat_right1, &bongo_cat_none};
static const lv_image_dsc_t *const fast_imgs[] = {&bongo_cat_both2, &bongo_cat_both1,
                                                  &bongo_cat_none, &bongo_cat_none};

struct anim_seq {
    const lv_image_dsc_t *const *frames;
    uint8_t count;
    uint16_t cycle_ms;
};

static const struct anim_seq anims[] = {
    {idle_imgs, ARRAY_SIZE(idle_imgs), 10000},
    {slow_imgs, ARRAY_SIZE(slow_imgs), 2000},
    {mid_imgs, ARRAY_SIZE(mid_imgs), 500},
    {fast_imgs, ARRAY_SIZE(fast_imgs), 200},
};

static const struct device *display_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));

static lv_obj_t *lbl_name, *lbl_output, *lbl_layer, *lbl_wpm, *lbl_wpm_max, *lbl_footer;
static lv_obj_t *cat;
static lv_obj_t *bat_fill[2], *bat_pct[2];
static lv_obj_t *mod_box[4], *mod_lbl[4];

static int anim_idx = -1;
static uint8_t frame;
static uint32_t frame_elapsed;
static int64_t last_change;
static bool blanked;

#define BAT_W 26

/* WPM history graph: one bar every GRAPH_SAMPLE_MS, newest on the right. */
#define GRAPH_BARS 32
#define GRAPH_SAMPLE_MS 10000
#define GRAPH_Y 62
#define GRAPH_H 24
#define GRAPH_MIN_SCALE 40

static lv_obj_t *graph_bar[GRAPH_BARS];
static uint8_t graph_wpm[GRAPH_BARS];
static uint32_t graph_elapsed;
static int wpm_max;
static lv_style_t bar_style;

static void graph_redraw(void) {
    int scale = GRAPH_MIN_SCALE;
    for (int i = 0; i < GRAPH_BARS; i++) {
        scale = MAX(scale, graph_wpm[i]);
    }
    for (int i = 0; i < GRAPH_BARS; i++) {
        int h = graph_wpm[i] * GRAPH_H / scale;
        if (graph_wpm[i] > 0 && h == 0) {
            h = 1;
        }
        lv_obj_set_height(graph_bar[i], h);
        lv_obj_set_y(graph_bar[i], GRAPH_Y + GRAPH_H - h);
    }
}

static void graph_push(int wpm) {
    memmove(&graph_wpm[0], &graph_wpm[1], GRAPH_BARS - 1);
    graph_wpm[GRAPH_BARS - 1] = CLAMP(wpm, 0, 255);
    graph_redraw();
}

static void graph_clear(void) {
    memset(graph_wpm, 0, sizeof(graph_wpm));
    wpm_max = 0;
    graph_redraw();
}

static lv_obj_t *make_label(lv_obj_t *parent, const lv_font_t *font) {
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_white(), 0);
    lv_label_set_text(l, "");
    return l;
}

static lv_obj_t *make_box(lv_obj_t *parent, int x, int y, int w, int h, bool filled) {
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(o, filled ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_color(o, lv_color_white(), 0);
    lv_obj_set_style_border_width(o, filled ? 0 : 1, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

static void set_blank(bool blank) {
    if (blank == blanked || !device_is_ready(display_dev)) {
        return;
    }
    blanked = blank;
    if (blank) {
        display_blanking_on(display_dev);
    } else {
        display_blanking_off(display_dev);
    }
}

static int anim_for_wpm(int wpm) {
    if (wpm < 5) {
        return 0;
    } else if (wpm < 30) {
        return 1;
    } else if (wpm < 70) {
        return 2;
    }
    return 3;
}

static void render_state(void) {
    static char buf[24];

    if (shown_pairing) {
        lv_label_set_text(lbl_footer, "Emparejando...");
    } else if (shown_links > 0) {
        lv_label_set_text(lbl_footer, "USB <- Corne OK");
    } else {
        lv_label_set_text(lbl_footer, "Sin teclado");
    }

    if (!state.valid) {
        lv_label_set_text(lbl_output, "");
        lv_label_set_text(lbl_layer, "---");
        lv_label_set_text(lbl_wpm, "");
        lv_label_set_text(lbl_wpm_max, "");
        for (int i = 0; i < 2; i++) {
            lv_obj_set_width(bat_fill[i], 0);
            lv_label_set_text(bat_pct[i], "--");
        }
        for (int i = 0; i < 4; i++) {
            lv_obj_set_style_bg_opa(mod_box[i], LV_OPA_TRANSP, 0);
            lv_obj_set_style_text_color(mod_lbl[i], lv_color_white(), 0);
        }
        return;
    }

    if (state.usb_ready) {
        lv_label_set_text(lbl_output, "USB");
    } else {
        snprintf(buf, sizeof(buf), "BT%d%s", state.profile + 1, state.ble_connected ? "" : " x");
        lv_label_set_text(lbl_output, buf);
    }

    if (state.layer >= 0 && state.layer < (int)ARRAY_SIZE(layer_names)) {
        lv_label_set_text(lbl_layer, layer_names[state.layer]);
    } else {
        lv_label_set_text(lbl_layer, state.layer_name[0] ? state.layer_name : "?");
    }

    snprintf(buf, sizeof(buf), "%d", state.wpm);
    lv_label_set_text(lbl_wpm, buf);
    wpm_max = MAX(wpm_max, state.wpm);
    snprintf(buf, sizeof(buf), "max %d", wpm_max);
    lv_label_set_text(lbl_wpm_max, buf);

    for (int i = 0; i < 2; i++) {
        int lvl = CLAMP(state.bat[i], 0, 100);
        lv_obj_set_width(bat_fill[i], (BAT_W - 4) * lvl / 100);
        if (lvl > 0) {
            snprintf(buf, sizeof(buf), "%d", lvl);
        } else {
            snprintf(buf, sizeof(buf), "--");
        }
        lv_label_set_text(bat_pct[i], buf);
    }

    static const uint8_t masks[4] = {MOD_LCTL | MOD_RCTL, MOD_LALT | MOD_RALT,
                                     MOD_LGUI | MOD_RGUI, MOD_LSFT | MOD_RSFT};
    for (int i = 0; i < 4; i++) {
        bool on = state.modifiers & masks[i];
        lv_obj_set_style_bg_opa(mod_box[i], on ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
        lv_obj_set_style_text_color(mod_lbl[i], on ? lv_color_black() : lv_color_white(), 0);
    }
}

static void tick_cb(lv_timer_t *timer) {
    int64_t now = k_uptime_get();
    struct kb_state next;
    uint32_t seq;
    int links;
    bool pairing;

    k_spinlock_key_t key = k_spin_lock(&lock);
    next = latest;
    seq = latest_seq;
    links = link_count;
    pairing = link_pairing;
    if (next.valid && now - latest_at > ADV_TIMEOUT_MS) {
        latest.valid = false;
        next.valid = false;
    }
    k_spin_unlock(&lock, key);

    bool changed = links != shown_links || pairing != shown_pairing || next.valid != state.valid ||
                   (next.valid && (next.layer != state.layer || next.wpm != state.wpm ||
                                   next.modifiers != state.modifiers ||
                                   next.profile != state.profile ||
                                   next.usb_ready != state.usb_ready ||
                                   next.ble_connected != state.ble_connected));

    if (seq != shown_seq || changed) {
        if (state.valid && !next.valid) {
            graph_clear();
        }
        shown_seq = seq;
        shown_links = links;
        shown_pairing = pairing;
        state = next;
        render_state();
    }
    if (changed) {
        last_change = now;
    }

    /* Screen off when nothing is connected or nothing changed for a while. */
    bool active = state.valid || shown_links > 0 || shown_pairing;
    set_blank(!active || (now - last_change) > IDLE_BLANK_MS);

    /* WPM history */
    graph_elapsed += TICK_MS;
    if (graph_elapsed >= GRAPH_SAMPLE_MS) {
        graph_elapsed = 0;
        graph_push(state.valid ? state.wpm : 0);
    }

    /* Bongo cat animation, speed driven by WPM. */
    int a = anim_for_wpm(state.valid ? state.wpm : 0);
    if (a != anim_idx) {
        anim_idx = a;
        frame = 0;
        frame_elapsed = 0;
        lv_image_set_src(cat, anims[a].frames[0]);
    } else {
        frame_elapsed += TICK_MS;
        uint32_t per_frame = anims[a].cycle_ms / anims[a].count;
        if (frame_elapsed >= per_frame) {
            frame_elapsed = 0;
            frame = (frame + 1) % anims[a].count;
            lv_image_set_src(cat, anims[a].frames[frame]);
        }
    }
}

static void build_screen(void) {
    lv_obj_t *screen = lv_screen_active();
    lv_obj_set_style_bg_color(screen, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);

    /* Header */
    lbl_name = make_label(screen, &lv_font_unscii_8);
    lv_label_set_text(lbl_name, "Corne");
    lv_obj_align(lbl_name, LV_ALIGN_TOP_LEFT, 0, 0);
    lbl_output = make_label(screen, &lv_font_unscii_8);
    lv_obj_align(lbl_output, LV_ALIGN_TOP_RIGHT, 0, 0);
    make_box(screen, 0, 10, 128, 1, true);

    /* Layer */
    lbl_layer = make_label(screen, &lv_font_unscii_16);
    lv_obj_set_width(lbl_layer, 128);
    lv_obj_set_style_text_align(lbl_layer, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(lbl_layer, LV_ALIGN_TOP_MID, 0, 14);

    /* Bongo cat + WPM */
    cat = lv_image_create(screen);
    lv_obj_set_pos(cat, 0, 32);
    lv_image_set_src(cat, &bongo_cat_both1_open);
    lv_obj_t *wpm_caption = make_label(screen, &lv_font_unscii_8);
    lv_label_set_text(wpm_caption, "WPM");
    lv_obj_set_pos(wpm_caption, 56, 38);
    lbl_wpm = make_label(screen, &lv_font_unscii_16);
    lv_obj_set_width(lbl_wpm, 48);
    lv_obj_set_style_text_align(lbl_wpm, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_align(lbl_wpm, LV_ALIGN_TOP_RIGHT, 0, 33);
    lbl_wpm_max = make_label(screen, &lv_font_unscii_8);
    lv_obj_set_width(lbl_wpm_max, 72);
    lv_obj_set_style_text_align(lbl_wpm_max, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_align(lbl_wpm_max, LV_ALIGN_TOP_RIGHT, 0, 51);

    /* WPM graph (bars share one style to keep LVGL memory low) */
    lv_style_init(&bar_style);
    lv_style_set_bg_color(&bar_style, lv_color_white());
    lv_style_set_bg_opa(&bar_style, LV_OPA_COVER);
    lv_style_set_border_width(&bar_style, 0);
    lv_style_set_radius(&bar_style, 0);
    lv_style_set_pad_all(&bar_style, 0);
    for (int i = 0; i < GRAPH_BARS; i++) {
        graph_bar[i] = lv_obj_create(screen);
        lv_obj_remove_style_all(graph_bar[i]);
        lv_obj_add_style(graph_bar[i], &bar_style, 0);
        lv_obj_set_pos(graph_bar[i], i * 4, GRAPH_Y + GRAPH_H);
        lv_obj_set_size(graph_bar[i], 3, 0);
    }
    make_box(screen, 0, GRAPH_Y + GRAPH_H, 128, 1, true);

    /* Batteries: left half (central) and right half, one row */
    static const char *const sides[2] = {"L", "R"};
    for (int i = 0; i < 2; i++) {
        int x = i * 66;
        int y = 90;
        lv_obj_t *sl = make_label(screen, &lv_font_unscii_8);
        lv_label_set_text(sl, sides[i]);
        lv_obj_set_pos(sl, x, y);
        make_box(screen, x + 9, y, BAT_W, 9, false);
        bat_fill[i] = make_box(screen, x + 11, y + 2, 0, 5, true);
        bat_pct[i] = make_label(screen, &lv_font_unscii_8);
        lv_obj_set_pos(bat_pct[i], x + 9 + BAT_W + 2, y);
    }

    /* Modifiers (macOS names) */
    static const char *const mods[4] = {"CTL", "OPT", "CMD", "SFT"};
    for (int i = 0; i < 4; i++) {
        mod_box[i] = make_box(screen, i * 32, 103, 31, 12, false);
        mod_lbl[i] = make_label(mod_box[i], &lv_font_unscii_8);
        lv_label_set_text(mod_lbl[i], mods[i]);
        lv_obj_center(mod_lbl[i]);
    }

    /* Footer: receiver link state */
    lbl_footer = make_label(screen, &lv_font_unscii_8);
    lv_obj_set_width(lbl_footer, 128);
    lv_obj_set_style_text_align(lbl_footer, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(lbl_footer, LV_ALIGN_BOTTOM_MID, 0, 0);

    last_change = k_uptime_get();
    render_state();
    lv_timer_create(tick_cb, TICK_MS, NULL);
}

static int receiver_screen_init(void) {
    bt_le_scan_cb_register(&scan_listener);

    if (!device_is_ready(display_dev)) {
        LOG_ERR("display not ready");
        return 0;
    }

    lvgl_lock();
    build_screen();
    lvgl_unlock();
    display_blanking_off(display_dev);
    return 0;
}

/* After LVGL's own init (LV_Z_INIT_PRIORITY at APPLICATION level). */
SYS_INIT(receiver_screen_init, APPLICATION, 99);
