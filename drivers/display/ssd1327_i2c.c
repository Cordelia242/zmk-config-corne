/*
 * Minimal SSD1327 (128x128, 4-bit grayscale) OLED driver over I2C.
 *
 * Zephyr's in-tree SSD1327 driver only talks MIPI-DBI (SPI), but the MSP1503
 * module is I2C-only. ZMK renders with LVGL in 1 bit per pixel, so this driver
 * accepts PIXEL_FORMAT_MONO10 buffers (horizontal, MSB first) and expands every
 * bit to a 4-bit gray nibble before sending it to the controller.
 *
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT solomon_ssd1327_i2c_zmk

#include <string.h>
#include <zephyr/device.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(ssd1327_i2c, CONFIG_DISPLAY_LOG_LEVEL);

#define SSD1327_CTRL_CMD 0x00
#define SSD1327_CTRL_DATA 0x40

#define SSD1327_SET_COLUMN_ADDR 0x15
#define SSD1327_SET_ROW_ADDR 0x75
#define SSD1327_SET_CONTRAST 0x81
#define SSD1327_SET_REMAP 0xA0
#define SSD1327_SET_START_LINE 0xA1
#define SSD1327_SET_DISPLAY_OFFSET 0xA2
#define SSD1327_DISPLAY_NORMAL 0xA4
#define SSD1327_SET_MULTIPLEX 0xA8
#define SSD1327_FUNCTION_SEL_A 0xAB
#define SSD1327_DISPLAY_OFF 0xAE
#define SSD1327_DISPLAY_ON 0xAF
#define SSD1327_SET_PHASE_LENGTH 0xB1
#define SSD1327_SET_CLOCK 0xB3
#define SSD1327_SET_PRECHARGE2 0xB6
#define SSD1327_LINEAR_GRAY 0xB9
#define SSD1327_SET_PRECHARGE_V 0xBC
#define SSD1327_SET_VCOMH 0xBE
#define SSD1327_FUNCTION_SEL_B 0xD5

/* Largest row is 128 px = 64 bytes, plus the control byte. */
#define SSD1327_MAX_ROW_BYTES 64

struct ssd1327_config {
    struct i2c_dt_spec bus;
    uint16_t width;
    uint16_t height;
    uint8_t remap;
    uint8_t display_offset;
    uint8_t start_line;
    uint8_t contrast;
    uint8_t gray;
    bool inversion;
};

struct ssd1327_data {
    uint8_t row[SSD1327_MAX_ROW_BYTES + 1];
};

static int ssd1327_cmd(const struct device *dev, const uint8_t *cmds, size_t len) {
    const struct ssd1327_config *cfg = dev->config;
    uint8_t buf[8];

    if (len + 1 > sizeof(buf)) {
        return -EINVAL;
    }
    buf[0] = SSD1327_CTRL_CMD;
    memcpy(&buf[1], cmds, len);
    return i2c_write_dt(&cfg->bus, buf, len + 1);
}

#define CMD(dev, ...)                                                                              \
    ({                                                                                             \
        const uint8_t _c[] = {__VA_ARGS__};                                                        \
        ssd1327_cmd(dev, _c, sizeof(_c));                                                          \
    })

static int ssd1327_set_window(const struct device *dev, uint16_t x0, uint16_t y0, uint16_t x1,
                              uint16_t y1) {
    int err = CMD(dev, SSD1327_SET_COLUMN_ADDR, x0 / 2, x1 / 2);

    if (err) {
        return err;
    }
    return CMD(dev, SSD1327_SET_ROW_ADDR, y0, y1);
}

static int ssd1327_write(const struct device *dev, const uint16_t x, const uint16_t y,
                         const struct display_buffer_descriptor *desc, const void *buf) {
    const struct ssd1327_config *cfg = dev->config;
    struct ssd1327_data *data = dev->data;
    const uint8_t *src = buf;
    const uint8_t on = cfg->gray & 0x0F;
    int err;

    if (desc->width == 0 || desc->height == 0) {
        return 0;
    }
    /* LVGL's mono rounder aligns x to multiples of 8, so x and width are even. */
    if ((x & 1) || (desc->width & 1) || x + desc->width > cfg->width ||
        y + desc->height > cfg->height) {
        LOG_ERR("Unsupported area x=%u y=%u w=%u h=%u", x, y, desc->width, desc->height);
        return -EINVAL;
    }

    err = ssd1327_set_window(dev, x, y, x + desc->width - 1, y + desc->height - 1);
    if (err) {
        return err;
    }

    const uint16_t src_stride = desc->pitch / 8U;
    const uint16_t out_len = desc->width / 2U;

    data->row[0] = SSD1327_CTRL_DATA;
    for (uint16_t row = 0; row < desc->height; row++) {
        const uint8_t *line = src + row * src_stride;

        for (uint16_t col = 0; col < desc->width; col += 2) {
            bool p0 = line[col / 8] & BIT(7 - (col % 8));
            bool p1 = line[(col + 1) / 8] & BIT(7 - ((col + 1) % 8));

            if (cfg->inversion) {
                p0 = !p0;
                p1 = !p1;
            }
            /* With column remap (A[0]=1) the even pixel lives in the high nibble. */
            data->row[1 + col / 2] = (p0 ? (on << 4) : 0) | (p1 ? on : 0);
        }
        err = i2c_write_dt(&cfg->bus, data->row, out_len + 1);
        if (err) {
            LOG_ERR("I2C write failed (%d)", err);
            return err;
        }
    }
    return 0;
}

static int ssd1327_read(const struct device *dev, const uint16_t x, const uint16_t y,
                        const struct display_buffer_descriptor *desc, void *buf) {
    return -ENOTSUP;
}

static void *ssd1327_get_framebuffer(const struct device *dev) { return NULL; }

static int ssd1327_blanking_on(const struct device *dev) {
    return CMD(dev, SSD1327_DISPLAY_OFF);
}

static int ssd1327_blanking_off(const struct device *dev) {
    return CMD(dev, SSD1327_DISPLAY_ON);
}

static int ssd1327_set_brightness(const struct device *dev, const uint8_t brightness) {
    return CMD(dev, SSD1327_SET_CONTRAST, brightness);
}

static int ssd1327_set_contrast(const struct device *dev, const uint8_t contrast) {
    return CMD(dev, SSD1327_SET_CONTRAST, contrast);
}

static void ssd1327_get_capabilities(const struct device *dev,
                                     struct display_capabilities *caps) {
    const struct ssd1327_config *cfg = dev->config;

    memset(caps, 0, sizeof(*caps));
    caps->x_resolution = cfg->width;
    caps->y_resolution = cfg->height;
    caps->supported_pixel_formats = PIXEL_FORMAT_MONO10;
    caps->current_pixel_format = PIXEL_FORMAT_MONO10;
    caps->screen_info = SCREEN_INFO_MONO_MSB_FIRST;
    caps->current_orientation = DISPLAY_ORIENTATION_NORMAL;
}

static int ssd1327_set_pixel_format(const struct device *dev,
                                    const enum display_pixel_format pf) {
    return pf == PIXEL_FORMAT_MONO10 ? 0 : -ENOTSUP;
}

static int ssd1327_set_orientation(const struct device *dev,
                                   const enum display_orientation orientation) {
    return orientation == DISPLAY_ORIENTATION_NORMAL ? 0 : -ENOTSUP;
}

static int ssd1327_clear(const struct device *dev) {
    const struct ssd1327_config *cfg = dev->config;
    struct ssd1327_data *data = dev->data;
    int err = ssd1327_set_window(dev, 0, 0, cfg->width - 1, cfg->height - 1);

    if (err) {
        return err;
    }
    memset(data->row, 0, sizeof(data->row));
    data->row[0] = SSD1327_CTRL_DATA;
    for (uint16_t row = 0; row < cfg->height; row++) {
        err = i2c_write_dt(&cfg->bus, data->row, cfg->width / 2 + 1);
        if (err) {
            return err;
        }
    }
    return 0;
}

static int ssd1327_init(const struct device *dev) {
    const struct ssd1327_config *cfg = dev->config;
    int err;

    if (!i2c_is_ready_dt(&cfg->bus)) {
        LOG_ERR("I2C bus not ready");
        return -ENODEV;
    }

    /* Give the panel's charge pump time to settle after power-up. */
    k_msleep(10);

    /* Same sequence as Adafruit/u8g2 for 128x128 SSD1327 modules. */
    err = CMD(dev, SSD1327_DISPLAY_OFF);
    err = err ?: CMD(dev, SSD1327_SET_CONTRAST, cfg->contrast);
    err = err ?: CMD(dev, SSD1327_SET_REMAP, cfg->remap);
    err = err ?: CMD(dev, SSD1327_SET_START_LINE, cfg->start_line);
    err = err ?: CMD(dev, SSD1327_SET_DISPLAY_OFFSET, cfg->display_offset);
    err = err ?: CMD(dev, SSD1327_DISPLAY_NORMAL);
    err = err ?: CMD(dev, SSD1327_SET_MULTIPLEX, cfg->height - 1);
    err = err ?: CMD(dev, SSD1327_FUNCTION_SEL_A, 0x01); /* internal VDD regulator */
    err = err ?: CMD(dev, SSD1327_SET_PHASE_LENGTH, 0x51);
    err = err ?: CMD(dev, SSD1327_SET_CLOCK, 0x01);
    err = err ?: CMD(dev, SSD1327_LINEAR_GRAY);
    err = err ?: CMD(dev, SSD1327_SET_PRECHARGE2, 0x01);
    err = err ?: CMD(dev, SSD1327_SET_PRECHARGE_V, 0x08);
    err = err ?: CMD(dev, SSD1327_SET_VCOMH, 0x07);
    err = err ?: CMD(dev, SSD1327_FUNCTION_SEL_B, 0x62);
    err = err ?: ssd1327_clear(dev);
    err = err ?: CMD(dev, SSD1327_DISPLAY_ON);
    if (err) {
        LOG_ERR("Init failed (%d). Check wiring and I2C address.", err);
    }
    return err;
}

static const struct display_driver_api ssd1327_api = {
    .blanking_on = ssd1327_blanking_on,
    .blanking_off = ssd1327_blanking_off,
    .write = ssd1327_write,
    .read = ssd1327_read,
    .get_framebuffer = ssd1327_get_framebuffer,
    .set_brightness = ssd1327_set_brightness,
    .set_contrast = ssd1327_set_contrast,
    .get_capabilities = ssd1327_get_capabilities,
    .set_pixel_format = ssd1327_set_pixel_format,
    .set_orientation = ssd1327_set_orientation,
};

#define SSD1327_DEFINE(inst)                                                                       \
    BUILD_ASSERT(DT_INST_PROP(inst, width) <= 2 * SSD1327_MAX_ROW_BYTES, "width too large");      \
    static struct ssd1327_data ssd1327_data_##inst;                                                \
    static const struct ssd1327_config ssd1327_config_##inst = {                                  \
        .bus = I2C_DT_SPEC_INST_GET(inst),                                                         \
        .width = DT_INST_PROP(inst, width),                                                        \
        .height = DT_INST_PROP(inst, height),                                                      \
        .remap = DT_INST_PROP(inst, remap_value),                                                  \
        .display_offset = DT_INST_PROP(inst, display_offset),                                      \
        .start_line = DT_INST_PROP(inst, start_line),                                              \
        .contrast = DT_INST_PROP(inst, contrast),                                                  \
        .gray = DT_INST_PROP(inst, gray_level),                                                    \
        .inversion = DT_INST_PROP(inst, inversion_on),                                             \
    };                                                                                             \
    DEVICE_DT_INST_DEFINE(inst, ssd1327_init, NULL, &ssd1327_data_##inst,                         \
                          &ssd1327_config_##inst, POST_KERNEL, CONFIG_DISPLAY_INIT_PRIORITY,       \
                          &ssd1327_api);

DT_INST_FOREACH_STATUS_OKAY(SSD1327_DEFINE)
