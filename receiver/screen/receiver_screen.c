/*
 * "Radar" status screen for the Corne Bluetooth -> USB receiver (HID Remapper on a
 * nice!nano v2, with an MSP1503 128x128 OLED).
 *
 * A radar sweep turns over three range rings. The two halves of the Corne are
 * two contacts on the scope: L (left) and R (right). The farther a contact is
 * from the centre, the more battery that half has. A small caption at the
 * bottom shows when the receiver is pairing or has no keyboard.
 *
 * HID Remapper forwards the keys. This file only adds the screen:
 *  - the batteries come from the status advertisements the Corne's left half
 *    sends (prospector-zmk-module), picked up with a passive scan listener;
 *  - the link state comes from two hooks in HID Remapper's main.cc.
 *
 * The scope is drawn into a 1-bit canvas, and only the part that changed is
 * sent to the display (the I2C link manages ~5 full frames per second).
 *
 * SPDX-License-Identifier: MIT
 */

#include <math.h>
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

/* Blank the OLED after this long without typing or a change on the keyboard. */
#define IDLE_BLANK_MS (5 * 60 * 1000)
/* Forget the keyboard's status after this long without an advertisement. */
#define ADV_TIMEOUT_MS (30 * 1000)
#define TICK_MS 80
#define PI_F 3.14159265f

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

/* ---- Radar ---- */

#define SZ 128
#define CX 64
#define CY 64
#define RADIUS 60
#define SWEEP_STEP 6   /* degrees per tick: one turn every ~4.8 s */
#define TRAIL 40       /* degrees of fading trail behind the beam */
#define MIN_DIST 8     /* a contact never sits on the centre */

/* Contact angles (0 = right, clockwise because y grows downwards). */
static const int contact_angle[2] = {150, 25};
static const char *const contact_name[2] = {"L", "R"};

static const struct device *display_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));

#define STRIDE (SZ / 8)
static uint8_t canvas_buf[LV_CANVAS_BUF_SIZE(SZ, SZ, 1, LV_DRAW_BUF_STRIDE_ALIGN)]
    __aligned(LV_DRAW_BUF_ALIGN);
static uint8_t scope_bg[STRIDE * SZ]; /* rings and spokes, drawn once */
static uint8_t prev[STRIDE * SZ];
static uint8_t *pix;                  /* pixel data inside canvas_buf */
static uint32_t pix_stride;

static lv_obj_t *canvas;
static lv_obj_t *lbl_contact[2];
static lv_obj_t *lbl_status;

static struct kb_state state;
static int shown_links = -1;
static bool shown_pairing;
static uint32_t shown_seq;
static int sweep;
static int64_t last_change;
static bool blanked;

static int16_t sin_q12[360];

static inline int icos(int a) { return sin_q12[((a % 360) + 450) % 360]; }
static inline int isin(int a) { return sin_q12[((a % 360) + 360) % 360]; }

static inline void px(uint8_t *b, uint32_t stride, int x, int y) {
    if (x >= 0 && x < SZ && y >= 0 && y < SZ) {
        b[y * stride + x / 8] |= 0x80 >> (x % 8);
    }
}

/* Point at angle a (degrees) and distance d from the centre. */
static inline int polar_x(int a, int d) { return CX + ((d * icos(a)) >> 12); }
static inline int polar_y(int a, int d) { return CY + ((d * isin(a)) >> 12); }

static void ring(uint8_t *b, uint32_t stride, int r, int step) {
    for (int a = 0; a < 360; a += step) {
        px(b, stride, CX + (int)lroundf(r * cosf(a * PI_F / 180)),
           CY + (int)lroundf(r * sinf(a * PI_F / 180)));
    }
}

static void draw_background(void) {
    memset(scope_bg, 0, sizeof(scope_bg));
    ring(scope_bg, STRIDE, 20, 3);
    ring(scope_bg, STRIDE, 40, 3);
    ring(scope_bg, STRIDE, RADIUS, 1);
    for (int a = 0; a < 360; a += 45) {
        for (int d = 0; d < RADIUS; d += 4) {
            px(scope_bg, STRIDE, polar_x(a, d), polar_y(a, d));
        }
    }
}

static int contact_dist(int i) {
    int lvl = CLAMP(state.bat[i], 0, 100);
    return MIN_DIST + (RADIUS - 4 - MIN_DIST) * lvl / 100;
}

static void draw_frame(void) {
    for (int y = 0; y < SZ; y++) {
        memcpy(&pix[y * pix_stride], &scope_bg[y * STRIDE], STRIDE);
    }

    /* Beam and its dithered trail: denser near the beam, sparser behind. */
    for (int k = 0; k < TRAIL; k += 2) {
        int a = sweep - k;
        int step = (k == 0) ? 1 : 2 + k / 8;
        for (int d = 0; d < RADIUS; d += step) {
            px(pix, pix_stride, polar_x(a, d), polar_y(a, d));
        }
    }

    /* Contacts: a solid square, with a ring that grows when the beam hits it. */
    if (state.valid) {
        for (int i = 0; i < 2; i++) {
            int bx = polar_x(contact_angle[i], contact_dist(i));
            int by = polar_y(contact_angle[i], contact_dist(i));
            int age = ((sweep - contact_angle[i]) % 360 + 360) % 360;
            /* Fades out (blinks) during the last part of the turn. */
            if (age < 200 || (age < 300 && (sweep / SWEEP_STEP) % 2)) {
                for (int y = -2; y <= 2; y++) {
                    for (int x = -2; x <= 2; x++) {
                        px(pix, pix_stride, bx + x, by + y);
                    }
                }
            }
            if (age < 40) {
                int r = 4 + age / 8;
                for (int a = 0; a < 360; a += 12) {
                    px(pix, pix_stride, bx + ((r * icos(a)) >> 12), by + ((r * isin(a)) >> 12));
                }
            }
        }
    }
}

/* Only send the rows/columns that changed since the last frame. */
static void invalidate_changes(void) {
    int x0 = SZ, x1 = -1, y0 = SZ, y1 = -1;
    for (int y = 0; y < SZ; y++) {
        const uint8_t *row = &pix[y * pix_stride];
        uint8_t *old = &prev[y * STRIDE];
        for (int c = 0; c < STRIDE; c++) {
            if (row[c] != old[c]) {
                x0 = MIN(x0, c * 8);
                x1 = MAX(x1, c * 8 + 7);
                y0 = MIN(y0, y);
                y1 = MAX(y1, y);
                old[c] = row[c];
            }
        }
    }
    if (x1 >= 0) {
        lv_area_t area = {.x1 = x0, .y1 = y0, .x2 = x1, .y2 = y1};
        lv_obj_invalidate_area(canvas, &area);
    }
}

static void place_labels(void) {
    static char buf[2][8];
    for (int i = 0; i < 2; i++) {
        if (!state.valid) {
            lv_obj_add_flag(lbl_contact[i], LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        int lvl = CLAMP(state.bat[i], 0, 100);
        if (lvl > 0) {
            snprintf(buf[i], sizeof(buf[i]), "%s%d", contact_name[i], lvl);
        } else {
            snprintf(buf[i], sizeof(buf[i]), "%s?", contact_name[i]);
        }
        lv_label_set_text_static(lbl_contact[i], buf[i]);
        lv_obj_update_layout(lbl_contact[i]);
        int w = lv_obj_get_width(lbl_contact[i]);
        int bx = polar_x(contact_angle[i], contact_dist(i));
        int by = polar_y(contact_angle[i], contact_dist(i));
        int x = (bx < 90) ? bx + 5 : bx - 5 - w;
        lv_obj_set_pos(lbl_contact[i], CLAMP(x, 0, SZ - w), CLAMP(by - 5, 0, SZ - 10));
        lv_obj_remove_flag(lbl_contact[i], LV_OBJ_FLAG_HIDDEN);
    }

    const char *status = NULL;
    if (shown_pairing) {
        status = "EMPAREJANDO";
    } else if (shown_links == 0) {
        status = "SIN TECLADO";
    }
    if (status) {
        lv_label_set_text_static(lbl_status, status);
        lv_obj_remove_flag(lbl_status, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(lbl_status, LV_OBJ_FLAG_HIDDEN);
    }
}

static void set_blank(bool blank) {
    if (blank == blanked) {
        return;
    }
    blanked = blank;
    if (blank) {
        display_blanking_on(display_dev);
    } else {
        display_blanking_off(display_dev);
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

    /* Typing, a layer/modifier change or a link change keeps the screen on. */
    bool activity = links != shown_links || pairing != shown_pairing ||
                    next.valid != state.valid ||
                    (next.valid && (next.wpm > 0 || next.layer != state.layer ||
                                    next.modifiers != state.modifiers));
    bool relabel = links != shown_links || pairing != shown_pairing ||
                   next.valid != state.valid || next.bat[0] != state.bat[0] ||
                   next.bat[1] != state.bat[1];

    shown_seq = seq;
    shown_links = links;
    shown_pairing = pairing;
    state = next;
    if (activity) {
        last_change = now;
    }
    if (relabel) {
        place_labels();
    }

    bool active = state.valid || shown_links > 0 || shown_pairing;
    set_blank(!active || (now - last_change) > IDLE_BLANK_MS);
    if (blanked) {
        return;
    }

    sweep = (sweep + SWEEP_STEP) % 360;
    draw_frame();
    invalidate_changes();
}

static lv_obj_t *make_label(lv_obj_t *parent) {
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, &lv_font_unscii_8, 0);
    lv_obj_set_style_text_color(l, lv_color_white(), 0);
    /* Black box behind the text so the beam never runs through it. */
    lv_obj_set_style_bg_color(l, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(l, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(l, 1, 0);
    lv_obj_add_flag(l, LV_OBJ_FLAG_HIDDEN);
    return l;
}

static void build_screen(void) {
    for (int a = 0; a < 360; a++) {
        sin_q12[a] = (int16_t)lroundf(4096.0f * sinf(a * PI_F / 180.0f));
    }
    draw_background();

    lv_obj_t *screen = lv_screen_active();
    lv_obj_set_style_bg_color(screen, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);

    canvas = lv_canvas_create(screen);
    lv_canvas_set_buffer(canvas, canvas_buf, SZ, SZ, LV_COLOR_FORMAT_I1);
    lv_canvas_set_palette(canvas, 0, lv_color_to_32(lv_color_black(), LV_OPA_COVER));
    lv_canvas_set_palette(canvas, 1, lv_color_to_32(lv_color_white(), LV_OPA_COVER));
    lv_obj_set_pos(canvas, 0, 0);

    lv_draw_buf_t *db = lv_canvas_get_draw_buf(canvas);
    pix_stride = db->header.stride;
    pix = db->data + 8; /* after the 2-colour palette */
    memset(pix, 0, pix_stride * SZ);
    memset(prev, 0, sizeof(prev));

    for (int i = 0; i < 2; i++) {
        lbl_contact[i] = make_label(screen);
    }
    lbl_status = make_label(screen);
    lv_obj_align(lbl_status, LV_ALIGN_BOTTOM_MID, 0, 0);

    last_change = k_uptime_get();
    place_labels();
    draw_frame();
    invalidate_changes();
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
