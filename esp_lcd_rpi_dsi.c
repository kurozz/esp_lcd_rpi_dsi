/*
 * SPDX-FileCopyrightText: 2026 Kuro
 *
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * One-call bring-up: PHY power, DSI bus, I2C, panel, touch.
 */

#include "soc/soc_caps.h"

#if SOC_MIPI_DSI_SUPPORTED
#include <stdlib.h>
#include "esp_check.h"
#include "esp_idf_version.h"
#include "esp_log.h"
#include "esp_ldo_regulator.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_rpi_dsi_panel.h"
#include "esp_lcd_io_i2c.h"
#include "esp_lcd_touch_ft5x06.h"

static const char *TAG = "rpi_dsi";

struct esp_lcd_rpi_dsi_t {
    esp_ldo_channel_handle_t ldo;
    i2c_master_bus_handle_t i2c_bus;
    bool owns_i2c_bus;
    esp_lcd_dsi_bus_handle_t dsi_bus;
    esp_lcd_panel_io_handle_t dbi_io;
    esp_lcd_panel_handle_t panel;
    bool dma2d_enabled;  // through esp_lcd_dpi_panel_enable_dma2d(), which has to be undone before deleting the panel
    esp_lcd_panel_io_handle_t touch_io;
    esp_lcd_touch_handle_t touch;
};

/* The touch controller is an ordinary FT5x06 on the same bus, so it is left to
 * espressif/esp_lcd_touch_ft5x06 rather than reimplemented here. Its reset line is
 * the one thing that is ours: PC_RST_TP_N on the ATTINY, released by the panel's
 * power-on sequence, so this has to run after the panel is up. */
static esp_err_t rpi_dsi_touch_start(esp_lcd_rpi_dsi_handle_t disp, uint16_t h_res, uint16_t v_res)
{
    esp_lcd_panel_io_i2c_config_t io_config = ESP_LCD_TOUCH_IO_I2C_FT5x06_CONFIG();
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_i2c(disp->i2c_bus, &io_config, &disp->touch_io), TAG,
                        "creating the touch panel IO failed");

    esp_lcd_touch_config_t touch_config = {
        .x_max = h_res,
        .y_max = v_res,
        .rst_gpio_num = GPIO_NUM_NC, // held by the ATTINY, not by a GPIO of ours
        .int_gpio_num = GPIO_NUM_NC,
        .flags = {
            .swap_xy = CONFIG_ESP_LCD_RPI_DSI_TOUCH_SWAP_XY_VAL,
            .mirror_x = CONFIG_ESP_LCD_RPI_DSI_TOUCH_INVERT_X_VAL,
            .mirror_y = CONFIG_ESP_LCD_RPI_DSI_TOUCH_INVERT_Y_VAL,
        },
    };
    return esp_lcd_touch_new_i2c_ft5x06(disp->touch_io, &touch_config, &disp->touch);
}

esp_err_t esp_lcd_rpi_dsi_start(const esp_lcd_rpi_dsi_config_t *config,
                                esp_lcd_rpi_dsi_handle_t *ret_handle)
{
    ESP_RETURN_ON_FALSE(config && ret_handle, ESP_ERR_INVALID_ARG, TAG, "invalid arguments");
    ESP_RETURN_ON_FALSE(config->num_fbs <= 3, ESP_ERR_INVALID_ARG, TAG,
                        "num_fbs %d not within [0,3]", (int)config->num_fbs);

    esp_err_t ret = ESP_OK;
    esp_lcd_rpi_dsi_handle_t disp = calloc(1, sizeof(struct esp_lcd_rpi_dsi_t));
    ESP_RETURN_ON_FALSE(disp, ESP_ERR_NO_MEM, TAG, "no mem for the display");

    ESP_LOGI(TAG, "%dx%d, 1 lane @ %g Mbps, DPI clock %g MHz",
             (int)config->timing.h_size, (int)config->timing.v_size,
             (double)config->lane_bit_rate_mbps, (double)config->dpi_clock_freq_mhz);
    ESP_LOGI(TAG, "timing: hsync=%d hbp=%d hfp=%d / vsync=%d vbp=%d vfp=%d",
             (int)config->timing.hsync_pulse_width, (int)config->timing.hsync_back_porch,
             (int)config->timing.hsync_front_porch, (int)config->timing.vsync_pulse_width,
             (int)config->timing.vsync_back_porch, (int)config->timing.vsync_front_porch);
    ESP_LOGI(TAG, "flags: continuous_clock=%d non_burst=%d disable_lp=%d touch=%d fbs=%d",
             config->flags.continuous_clock, config->flags.non_burst_video,
             config->flags.disable_lp, config->flags.enable_touch,
             config->num_fbs ? (int)config->num_fbs : 1);

    // VDD_MIPI_DPHY, without which the PHY never leaves its "no power" state
    if (config->ldo_chan >= 0) {
        esp_ldo_channel_config_t ldo_config = {
            .chan_id = config->ldo_chan,
            .voltage_mv = config->ldo_voltage_mv ? config->ldo_voltage_mv : 2500,
        };
        ESP_GOTO_ON_ERROR(esp_ldo_acquire_channel(&ldo_config, &disp->ldo), err, TAG,
                          "powering the MIPI DSI PHY failed");
    }

    if (config->i2c.bus) {
        disp->i2c_bus = config->i2c.bus;
    } else {
        i2c_master_bus_config_t i2c_config = {
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .i2c_port = -1,
            .sda_io_num = config->i2c.sda_gpio,
            .scl_io_num = config->i2c.scl_gpio,
            .glitch_ignore_cnt = 7,
            .flags.enable_internal_pullup = true,
        };
        ESP_GOTO_ON_ERROR(i2c_new_master_bus(&i2c_config, &disp->i2c_bus), err, TAG,
                          "creating the I2C bus on SDA=%d SCL=%d failed",
                          config->i2c.sda_gpio, config->i2c.scl_gpio);
        disp->owns_i2c_bus = true;
    }

    esp_lcd_dsi_bus_config_t bus_config = {
        .bus_id = config->dsi_bus_id,
        .num_data_lanes = 1,
        .lane_bit_rate_mbps = config->lane_bit_rate_mbps,
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 5, 5)
        // the bridge makes its pixel clock out of the DSI clock lane, so that lane
        // cannot be parked in low-power between packets
        .flags.clock_lane_force_hs = config->flags.continuous_clock,
#else
        // ESP-IDF before v5.5.5 has no clock_lane_force_hs; the panel pins the clock
        // lane to HS itself, see esp_lcd_rpi_dsi_vendor_config_t::flags.continuous_clock
#endif
    };
    ESP_GOTO_ON_ERROR(esp_lcd_new_dsi_bus(&bus_config, &disp->dsi_bus), err, TAG, "creating the DSI bus failed");

    // No DCS command is ever sent through this, but creating it is what switches
    // the host's generic packet path to low-power mode, which the bridge needs
    esp_lcd_dbi_io_config_t dbi_config = {
        .virtual_channel = 0,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    ESP_GOTO_ON_ERROR(esp_lcd_new_panel_io_dbi(disp->dsi_bus, &dbi_config, &disp->dbi_io), err, TAG,
                      "creating the DBI IO failed");

    esp_lcd_dpi_panel_config_t dpi_config = {
        .virtual_channel = 0,
        .dpi_clk_src = MIPI_DSI_DPI_CLK_SRC_DEFAULT,
        .dpi_clock_freq_mhz = config->dpi_clock_freq_mhz,
        .in_color_format = LCD_COLOR_FMT_RGB888,
        .num_fbs = config->num_fbs,
        .video_timing = config->timing,
        .flags.disable_lp = config->flags.disable_lp,
#if ESP_IDF_VERSION < ESP_IDF_VERSION_VAL(6, 0, 0)
        // ESP-IDF 5.x enables DMA2D through the panel config, not esp_lcd_dpi_panel_enable_dma2d()
        .flags.use_dma2d = config->flags.use_dma2d,
#endif
    };
    esp_lcd_rpi_dsi_vendor_config_t vendor_config = {
        .mipi_config = {
            .dsi_bus = disp->dsi_bus,
            .dpi_config = &dpi_config,
        },
        .i2c_bus = disp->i2c_bus,
        .brightness = config->brightness,
        .flags.non_burst_video = config->flags.non_burst_video,
        .flags.continuous_clock = config->flags.continuous_clock,
    };
    esp_lcd_panel_dev_config_t panel_dev_config = {
        .reset_gpio_num = -1,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 24,
        .vendor_config = &vendor_config,
    };
    ESP_GOTO_ON_ERROR(esp_lcd_new_panel_rpi_dsi(disp->dbi_io, &panel_dev_config, &disp->panel), err, TAG,
                      "creating the panel failed");

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
    if (config->flags.use_dma2d) {
        ESP_GOTO_ON_ERROR(esp_lcd_dpi_panel_enable_dma2d(disp->panel), err, TAG, "enabling DMA2D failed");
        disp->dma2d_enabled = true;
    }
#endif

    ESP_GOTO_ON_ERROR(esp_lcd_panel_reset(disp->panel), err, TAG, "panel reset failed");
    ESP_GOTO_ON_ERROR(esp_lcd_panel_init(disp->panel), err, TAG, "panel init failed");

    if (config->flags.enable_touch) {
        // Non-fatal: a display with a dead or absent touch controller is still a display
        if (rpi_dsi_touch_start(disp, config->timing.h_size, config->timing.v_size) != ESP_OK) {
            ESP_LOGW(TAG, "no touch controller found, continuing without it");
            disp->touch = NULL;
        }
    }

    *ret_handle = disp;
    return ESP_OK;

err:
    // There is no handle to give back, so whatever this cannot release stays allocated
    if (esp_lcd_rpi_dsi_stop(disp) != ESP_OK) {
        ESP_LOGE(TAG, "cleaning up after the failed start failed, its resources stay allocated");
    }
    return ret;
}

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
/* esp_lcd_panel_draw_bitmap() only starts the DMA2D copy into the frame buffer,
 * which goes on after the call returns and takes about 8 ms for a whole frame.
 * DMA2D is disabled once no copy is left. */
static esp_err_t rpi_dsi_disable_dma2d(esp_lcd_panel_handle_t panel)
{
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
    /* 6.1 refuses with ESP_ERR_INVALID_STATE while copies are pending, and logs two
     * errors each time ("pending transactions exist", "uninstall DMA2D failed")
     * that are expected here. The refused call has already taken DMA2D off the
     * draw path, so no copy is added, and a later call goes through once the
     * queue has drained: 8 copies at most, of 7.5 ms each, 12 ms with the other
     * core busy on PSRAM, so about 100 ms. The same error also means that DMA2D is
     * not enabled at all, hence the bound, with room to spare. */
    const TickType_t start = xTaskGetTickCount();
    esp_err_t err;
    while ((err = esp_lcd_dpi_panel_disable_dma2d(panel)) == ESP_ERR_INVALID_STATE &&
           xTaskGetTickCount() - start < pdMS_TO_TICKS(250)) {
        vTaskDelay(1);
    }
    return err;
#else
    /* 6.0 tears DMA2D down even under a running copy, and has no way to tell
     * whether one is running. It runs one copy at a time, so a fixed 30 ms, about
     * 2.5 times a copy under PSRAM contention, covers it. The extra tick makes it
     * at least 30 ms whatever the tick rate. */
    vTaskDelay(pdMS_TO_TICKS(30) + 1);
    return esp_lcd_dpi_panel_disable_dma2d(panel);
#endif
}
#endif

/* Teardown runs in the reverse order of esp_lcd_rpi_dsi_start(), so that nothing
 * goes while something else still uses it: the touch IO and the panel's ATTINY are
 * on the I2C bus, the panel and the DBI IO on the DSI bus, and the bus needs the
 * PHY LDO. The first step that fails ends the call, with the handle holding what
 * is left. Each released resource is cleared from the handle, so another call
 * picks up at the failed step. */
esp_err_t esp_lcd_rpi_dsi_stop(esp_lcd_rpi_dsi_handle_t handle)
{
    ESP_RETURN_ON_FALSE(handle, ESP_ERR_INVALID_ARG, TAG, "invalid handle");

    if (handle->touch) {
        ESP_RETURN_ON_ERROR(esp_lcd_touch_del(handle->touch), TAG, "deleting the touch controller failed");
        handle->touch = NULL;
    }
    if (handle->touch_io) {
        ESP_RETURN_ON_ERROR(esp_lcd_panel_io_del(handle->touch_io), TAG, "deleting the touch panel IO failed");
        handle->touch_io = NULL;
    }
    if (handle->panel) {
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
        // ESP-IDF 6.x refuses to delete a DPI panel whose DMA2D is still enabled. A
        // failure to disable it is left to that delete to report: it refuses while
        // DMA2D is on, and goes ahead if the caller has turned DMA2D off already.
        if (handle->dma2d_enabled && rpi_dsi_disable_dma2d(handle->panel) == ESP_OK) {
            handle->dma2d_enabled = false;
        }
#else
        // ESP-IDF 5.x releases DMA2D as part of the delete, after the panel's power-off
        // sequence, which lasts longer than a copy
#endif
        ESP_RETURN_ON_ERROR(esp_lcd_panel_del(handle->panel), TAG, "deleting the panel failed");
        handle->panel = NULL;
        handle->dma2d_enabled = false;
    }
    if (handle->dbi_io) {
        ESP_RETURN_ON_ERROR(esp_lcd_panel_io_del(handle->dbi_io), TAG, "deleting the DBI IO failed");
        handle->dbi_io = NULL;
    }
    if (handle->dsi_bus) {
        ESP_RETURN_ON_ERROR(esp_lcd_del_dsi_bus(handle->dsi_bus), TAG, "deleting the DSI bus failed");
        handle->dsi_bus = NULL;
    }
    if (handle->owns_i2c_bus && handle->i2c_bus) {
        ESP_RETURN_ON_ERROR(i2c_del_master_bus(handle->i2c_bus), TAG, "deleting the I2C bus failed");
        handle->i2c_bus = NULL;
    }
    if (handle->ldo) {
        ESP_RETURN_ON_ERROR(esp_ldo_release_channel(handle->ldo), TAG, "releasing the MIPI DSI PHY LDO failed");
        handle->ldo = NULL;
    }
    free(handle);
    return ESP_OK;
}

esp_lcd_panel_handle_t esp_lcd_rpi_dsi_get_panel(esp_lcd_rpi_dsi_handle_t handle)
{
    return handle ? handle->panel : NULL;
}

i2c_master_bus_handle_t esp_lcd_rpi_dsi_get_i2c_bus(esp_lcd_rpi_dsi_handle_t handle)
{
    return handle ? handle->i2c_bus : NULL;
}

esp_err_t esp_lcd_rpi_dsi_set_brightness(esp_lcd_rpi_dsi_handle_t handle, uint8_t brightness)
{
    ESP_RETURN_ON_FALSE(handle, ESP_ERR_INVALID_ARG, TAG, "invalid handle");
    return esp_lcd_panel_rpi_dsi_set_brightness(handle->panel, brightness);
}

esp_lcd_touch_handle_t esp_lcd_rpi_dsi_get_touch(esp_lcd_rpi_dsi_handle_t handle)
{
    return handle ? handle->touch : NULL;
}

#endif // SOC_MIPI_DSI_SUPPORTED
