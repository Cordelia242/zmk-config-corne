/*
 * Corne screen: 128x128 monochrome status screen for the "listen only" display
 * (nice!nano v2 + MSP1503). Data comes from prospector-zmk-module's scanner
 * core, which decodes the status advertisements sent by the Corne's left half.
 *
 *   +------------------------------+
 *   | Corne                    BT1 |
 *   |------------------------------|
 *   |           NUM-NAV            |
 *   |  (bongo cat)   WPM      74   |
 *   |                     max 92   |
 *   |  .:|||:. .:||:.   (WPM 5min) |
 *   | L [####  ] 85%  R [###  ] 62%|
 *   | [CTL][OPT][CMD][SFT]         |
 *   |        -58 dBm               |
 *   +------------------------------+
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/display.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <lvgl.h>

#include <zmk/scanner_core.h>
#include <zmk/status_advertisement.h>

LOG_MODULE_REGISTER(corne_screen, CONFIG_ZMK_LOG_LEVEL);

/* Full layer names (the advertisement only carries 4 characters). */
static const char *const layer_names[] = {"QWERTY", "NUM-NAV", "SYMBOLS", "FUNCTION"};

/* Blank the OLED after this long without any change, to avoid burn-in. */
#define IDLE_BLANK_MS (5 * 60 * 1000)
#define TICK_MS 50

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

static struct pending_display_data state;
static bool have_data;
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

    if (!have_data || state.no_keyboards) {
        lv_label_set_text(lbl_output, "");
        lv_label_set_text(lbl_layer, "---");
        lv_label_set_text(lbl_wpm, "");
        lv_label_set_text(lbl_wpm_max, "");
        lv_label_set_text(lbl_footer, "Buscando teclado");
        for (int i = 0; i < 2; i++) {
            lv_obj_set_width(bat_fill[i], 0);
            lv_label_set_text(bat_pct[i], "--");
        }
        return;
    }

    lv_label_set_text(lbl_name, state.device_name[0] ? state.device_name : "Corne");

    if (state.usb_ready) {
        lv_label_set_text(lbl_output, "USB");
    } else {
        snprintf(buf, sizeof(buf), "BT%d%s", state.profile + 1, state.ble_connected ? "" : " x");
        lv_label_set_text(lbl_output, buf);
    }

    if (state.layer >= 0 && state.layer < (int)ARRAY_SIZE(layer_names)) {
        lv_label_set_text(lbl_layer, layer_names[state.layer]);
    } else {
        char short_name[5] = {0};
        memcpy(short_name, state.layer_name, 4);
        lv_label_set_text(lbl_layer, short_name[0] ? short_name : "?");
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

    static const uint8_t masks[4] = {
        ZMK_MOD_FLAG_LCTL | ZMK_MOD_FLAG_RCTL, ZMK_MOD_FLAG_LALT | ZMK_MOD_FLAG_RALT,
        ZMK_MOD_FLAG_LGUI | ZMK_MOD_FLAG_RGUI, ZMK_MOD_FLAG_LSFT | ZMK_MOD_FLAG_RSFT};
    for (int i = 0; i < 4; i++) {
        bool on = state.modifiers & masks[i];
        lv_obj_set_style_bg_opa(mod_box[i], on ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
        lv_obj_set_style_text_color(mod_lbl[i], on ? lv_color_black() : lv_color_white(), 0);
    }

    snprintf(buf, sizeof(buf), "%d dBm", state.rssi);
    lv_label_set_text(lbl_footer, buf);
}

static void tick_cb(lv_timer_t *timer) {
    struct pending_display_data next;
    int64_t now = k_uptime_get();

    if (scanner_get_pending_update(&next)) {
        bool changed = !have_data || next.no_keyboards != state.no_keyboards ||
                       next.layer != state.layer || next.wpm != state.wpm ||
                       next.modifiers != state.modifiers || next.profile != state.profile ||
                       next.usb_ready != state.usb_ready ||
                       next.ble_connected != state.ble_connected;
        if (next.no_keyboards && !state.no_keyboards) {
            graph_clear();
        }
        state = next;
        have_data = true;
        render_state();
        if (changed) {
            last_change = now;
        }
    }

    /* Screen off when no keyboard is around or nothing changed for a while. */
    bool idle = !have_data || state.no_keyboards || (now - last_change) > IDLE_BLANK_MS;
    set_blank(idle && have_data);

    /* WPM history */
    graph_elapsed += TICK_MS;
    if (graph_elapsed >= GRAPH_SAMPLE_MS) {
        graph_elapsed = 0;
        graph_push(have_data && !state.no_keyboards ? state.wpm : 0);
    }

    /* Bongo cat animation, speed driven by WPM. */
    int a = anim_for_wpm(have_data && !state.no_keyboards ? state.wpm : 0);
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

lv_obj_t *zmk_display_status_screen(void) {
    lv_obj_t *screen = lv_obj_create(NULL);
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

    /* Footer: signal strength or "searching" */
    lbl_footer = make_label(screen, &lv_font_unscii_8);
    lv_obj_set_width(lbl_footer, 128);
    lv_obj_set_style_text_align(lbl_footer, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(lbl_footer, LV_ALIGN_BOTTOM_MID, 0, 0);

    last_change = k_uptime_get();
    render_state();
    lv_timer_create(tick_cb, TICK_MS, NULL);

    return screen;
}
