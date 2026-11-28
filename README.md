# esp_lcd_rpi_dsi

Raspberry Pi DSI touch display (and clones such as the 5" OSOYOO) on the ESP32-P4.

800x480 RGB888 over a single MIPI DSI data lane, through a TC358762-compatible
DSI-to-DPI bridge, with an ATTINY-compatible controller on I2C 0x45 doing power
sequencing, resets and backlight PWM, and an FT5x06 touch controller on I2C 0x38.

What is physically on the board varies. The Raspberry Pi display carries a Toshiba
TC358762 and an ATTINY88; clones such as the OSOYOO emulate both in an FPGA. This
driver talks to the interface, not to the parts, so either works.

## Use

Drop the directory into your project's `components/`, then:

```c
#include "esp_lcd_rpi_dsi.h"

esp_lcd_rpi_dsi_config_t config = ESP_LCD_RPI_DSI_DEFAULT_CONFIG();
esp_lcd_rpi_dsi_handle_t display;

ESP_ERROR_CHECK(esp_lcd_rpi_dsi_start(&config, &display));

esp_lcd_panel_handle_t panel = esp_lcd_rpi_dsi_get_panel(display);
```

That one call powers the DSI PHY, creates the I2C bus, brings the panel and the
bridge up, turns the backlight on, and attaches the touch controller. What you get
back is an ordinary `esp_lcd_panel_handle_t`, so `esp_lcd_panel_draw_bitmap()` and
`esp_lcd_dpi_panel_get_frame_buffer()` work as they do with any other panel driver.

If you write into the frame buffer directly rather than through
`esp_lcd_panel_draw_bitmap()`, follow it with
`esp_cache_msync(fb, size, ESP_CACHE_MSYNC_FLAG_DIR_C2M)`: the buffer is cached and the
DSI DMA reads PSRAM, so anything still dirty in L2 never reaches the panel. See
`examples/panel_demo`.

Touch is handled by `espressif/esp_lcd_touch_ft5x06`, not reimplemented here;
`esp_lcd_rpi_dsi_get_touch()` returns its `esp_lcd_touch_handle_t`, which is also what
`lvgl_port_add_touch()` expects. Also available: `esp_lcd_rpi_dsi_get_i2c_bus()` to
share the bus, and `esp_lcd_rpi_dsi_set_brightness()` for the backlight.

Defaults come from `Component config -> Raspberry Pi DSI display`; the config struct
overrides any of them per call.

The DPI panel allocates one frame buffer by default. Set `num_fbs` in the config to
have it allocate up to three, then get them with `esp_lcd_dpi_panel_get_frame_buffer()`.
The panel only switches buffers when the bitmap passed to `esp_lcd_panel_draw_bitmap()`
lies inside one of them: the caller draws a whole frame into the buffer that is not
being scanned out, then passes it to `esp_lcd_panel_draw_bitmap()` to show it. A bitmap
from anywhere else, such as a partial draw buffer, is copied into the buffer on screen,
so extra buffers then only cost memory (about 1.1 MiB each at 800x480 RGB888).

## Two things worth knowing

Both were needed to get a picture, and neither is obvious from the Linux drivers:

- **The bridge and LCD resets have to be released explicitly.** In Linux this is
  not part of the panel power-on; it happens when the bridge driver probes, via a
  regulator hanging off the controller's gpio_chip, whose GPIO 0 drives
  `PC_RST_BRIDGE_N | PC_RST_LCD_N`. Leaving it out gives a white screen with a
  working backlight.
- **The DSI clock lane must stay in high speed continuously.** The bridge derives
  its DPI pixel clock from that lane, so the IDF default of parking it in low-power
  between packets stops the panel cold. Hence `clock_lane_force_hs`.

Non-burst video mode and disabling low-power blanking transitions are both exposed
as Kconfig knobs, and both measured unnecessary once the clock lane is continuous.

## Bring-up notes

The panel is initialised the way the legacy
`drivers/gpu/drm/panel/panel-raspberrypi-touchscreen.c` does it, deliberately not
the newer `tc358762.c` path, which also programs the bridge's `LCD_*` timing
registers and produces wrong colours on clone panels.

The controller's `PORTA`/`PORTB`/`PORTC` are write-only; reading them back returns
values unrelated to what was written. `REG_ID` is readable and is the only reliable
way to tell the firmware revisions apart: `0xde` is revision 1, `0xc3` revision 2.
Both are driven with the same port sequence here.

## License

GPL-2.0-only.

## Requirements

ESP-IDF v5.5.4 or newer, ESP32-P4. Pulls in `espressif/esp_lcd_touch_ft5x06` for the
touch controller.

From ESP-IDF v5.5.5 the DSI clock lane is pinned to high speed by the bus flag
`esp_lcd_dsi_bus_config_t::flags.clock_lane_force_hs`. v5.5.4 has no such flag, so there the panel pins the lane
right after the DPI stream starts. DMA2D is enabled with `esp_lcd_dpi_panel_enable_dma2d()` on 6.x, and disabled again
by `esp_lcd_rpi_dsi_stop()` before the panel is deleted; on 5.5 it goes through the DPI panel config and the delete
releases it. Both choices are made at compile time.

A DMA2D copy started by `esp_lcd_panel_draw_bitmap()` runs on after the call returns, and `esp_lcd_rpi_dsi_stop()`
waits for it before disabling DMA2D. v6.1 refuses the disable while copies are pending, so `stop()` retries for up to
250 ms; each refusal makes the IDF log two errors ("pending transactions exist", "uninstall DMA2D failed") even
though `stop()` then returns `ESP_OK`. v6.0 cannot report a copy in flight, so there `stop()` waits a fixed 30 ms
before disabling DMA2D, about 2.5 times the copy time measured under PSRAM contention, on every stop with DMA2D
enabled.

Verified on an ESP32-P4-Function-EV-Board v1.5.2 (chip revision v1.3) under ESP-IDF
v6.1, v5.5.5 and v5.5.4, driving a 5" OSOYOO panel v1.1 with firmware revision 2
(`REG_ID` `0xc3`). On v6.0.2 the same board and panel have been run through start, drawing with and without
DMA2D, and stop; touch input has not been tried there. The revision 1 firmware path is ported from the kernel
driver and has not been run at all.

Also verified on a Waveshare ESP32-P4-WIFI6-DEV-KIT (chip revision v3.1) under ESP-IDF v5.5.4. It drove a
Hosyond 7" Raspberry Pi-compatible panel (800x480) with firmware revision 2 (`REG_ID` `0xc3`), using the legacy
timing and an FT5x06 touch controller. That panel's touch layer is mounted 180° from the display, so it needs
`ESP_LCD_RPI_DSI_TOUCH_INVERT_X` and `_Y`.
