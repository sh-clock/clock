/*
 * display_s3.inc — MSP3520 3.5" SPI TFT bring-up (ILI9488, 320x480
 * portrait-native scan, RGB565) for the ESP32-S3 tester. Included from
 * display.c only on the S3 real-hw build (S3 + !CONFIG_CLOCK_SENSOR_SIM).
 *
 * There is NO managed ILI9488 component in the ESP registry (404), so
 * the panel is driven directly through the generic esp_lcd panel-io
 * SPI command API. The ILI9488 is a plain command-oriented controller
 * and maps 1:1 onto esp_lcd_panel_io_tx_param / tx_color.
 *
 * D/C polarity: IDF v6.1.1 esp_lcd_panel_io_spi_config_t has NO
 * dc_as_data_phase field; with all flags clear the panel-io drives
 * D/C LOW during the command phase and HIGH during the data phase —
 * exactly the ILI9488 convention (command byte first, then params).
 *
 * LVGL runs on the repo's manual pump (same architecture as the sim
 * path in display.c; NOT esp_lvgl_port). The panel is created at its
 * native 320x480 resolution and rotated with LV_DISPLAY_ROTATION_90,
 * giving a 480x320 logical landscape canvas — mirroring the P4
 * landscape decision in display_p4.inc. LVGL's partial-mode renderer
 * does NOT rotate buffers itself (verified against LVGL 9.2/9.3
 * lv_refr.c: flush_cb is handed the logical strip and the unrotated
 * buffer), so this driver software-rotates each strip into a native
 * staging buffer — the same thing esp_lvgl_port's SPI flush does.
 *
 * On-hw calibration knobs: the panel bring-up values - MADCTL (the
 * BGR and MV bits included), INVON and the CASET/RASET offsets - are
 * Kconfig options (CLOCK_ILI_*) applied at init. Defaults reproduce
 * the original hand-written MADCTL 0x48 + INVON sequence exactly, so
 * nothing changes unless they are tuned. The LVGL rotation direction
 * (90 vs 270) remains the one code-level orientation knob (s3_flush /
 * lv_display_set_rotation below). The 40 MHz SPI clock is user-pinned
 * (CLOCK_S3_LCD_SPI_HZ).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <driver/spi_master.h>   /* pulls in driver/spi_common.h: spi_bus_initialize + spi_bus_config_t */
#include <esp_lcd_panel_io.h>   /* tx_param/tx_color + all esp_lcd_io_*.h (incl. SPI io config) */
#include <esp_lcd_types.h>
#include <driver/ledc.h>
#include <driver/gpio.h>

#define S3_LCD_NATIVE_W   320   /* MSP3520 native portrait scan width */
#define S3_LCD_NATIVE_H   480   /* native portrait scan height */
#define S3_LCD_STRIP_H    20    /* LVGL draw-buffer strip height (native px) */
#define S3_LCD_STRIP_PX   (S3_LCD_NATIVE_W * S3_LCD_STRIP_H)
#define S3_LCD_SPI_HOST   SPI2_HOST  /* SPI0/1 are the flash ports; only free host */

/* ILI9488 commands (datasheet). */
#define ILI9488_SLPOUT   0x11
#define ILI9488_COLMOD   0x3A
#define ILI9488_MADCTL   0x36
#define ILI9488_INVON    0x21
#define ILI9488_DISPOFF  0x28
#define ILI9488_DISPON   0x29
#define ILI9488_CASET    0x2A
#define ILI9488_RASET    0x2B
#define ILI9488_RAMWR    0x2C

/* ---- On-hw calibration knobs (Kconfig CLOCK_ILI_*, all defaults =
 * the original hand-written sequence) ----
 * Effective MADCTL = CLOCK_ILI_MADCTL with the BGR (0x08) and MV
 * (0x20) bits REPLACED by CLOCK_ILI_BGR / CLOCK_ILI_SWAP_XY: the two
 * bools own their bits outright, so no base value can fight them
 * (precedence is unambiguous). Default 0x48 + BGR on + swap off
 * evaluates to the original 0x48. */
#if CONFIG_CLOCK_ILI_BGR
#define S3_LCD_BGR_BIT   0x08
#else
#define S3_LCD_BGR_BIT   0x00
#endif
#if CONFIG_CLOCK_ILI_SWAP_XY
#define S3_LCD_MV_BIT    0x20
#else
#define S3_LCD_MV_BIT    0x00
#endif
#if CONFIG_CLOCK_ILI_INVON
#define S3_LCD_INVON_ON  1
#else
#define S3_LCD_INVON_ON  0
#endif
#if CONFIG_CLOCK_ILI_BOOT_TESTPATTERN
#define S3_LCD_TPAT_ON   1
#else
#define S3_LCD_TPAT_ON   0
#endif
#define S3_LCD_MADCTL_EFF                                                  \
    ((uint8_t)(((CONFIG_CLOCK_ILI_MADCTL) & 0xFF & ~0x08 & ~0x20) |       \
               S3_LCD_BGR_BIT | S3_LCD_MV_BIT))

static esp_lcd_panel_io_handle_t s_s3_io;
static lv_display_t *s_s3_disp;
static bool s_s3_inited;

/* Two 320x20-px RGB565 draw buffers (LVGL renders logical strips into
 * them alternately) plus one native-orientation staging buffer the
 * flush path rotates into. All internal DRAM. */
/* Both buffers must be 4-byte aligned: LVGL asserts LV_DRAW_BUF_ALIGN
 * (4) on the draw buffers handed to lv_display_set_buffers. The second
 * [2] half inherits it (its offset is S3_LCD_STRIP_PX*2 bytes, itself
 * 4-aligned). Stage buffer had the attribute already. */
static uint8_t s_s3_draw[2][S3_LCD_STRIP_PX * 2] __attribute__((aligned(4)));
static uint16_t s_s3_stage[S3_LCD_STRIP_PX] __attribute__((aligned(4)));

static esp_err_t s3_lcd_cmd(uint8_t cmd, const uint8_t *param, size_t len)
{
    return esp_lcd_panel_io_tx_param(s_s3_io, cmd, param, len);
}

/* Clamp v into [lo, hi] - keeps the offset-shifted window inside the
 * controller RAM (see s3_lcd_draw_bitmap). */
static int s3_lcd_clamp(int v, int lo, int hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

/* ILI9488 address window. The "panel handle" of this driver is the
 * panel-io handle (no esp_lcd panel device layer exists for it).
 * CASET/RASET take x1/x2 and y1/y2 big-endian; RAMWR (no params) arms
 * the write. The five window values go out as polling transactions via
 * esp_lcd_panel_io_tx_param; the caller then streams the pixel payload
 * with esp_lcd_panel_io_tx_color. Coordinates must already lie inside
 * the native 0..319 / 0..479 RAM range: s3_lcd_draw_bitmap applies the
 * CLOCK_ILI_XOFF/YOFF offsets and clips the window there, so what
 * goes out here can never wrap the big-endian CASET/RASET bytes. */
static esp_err_t s3_lcd_window(int x1, int y1, int x2, int y2)
{
    uint8_t caset[4] = {
        (uint8_t)(x1 >> 8), (uint8_t)(x1 & 0xFF),
        (uint8_t)(x2 >> 8), (uint8_t)(x2 & 0xFF),
    };
    uint8_t raset[4] = {
        (uint8_t)(y1 >> 8), (uint8_t)(y1 & 0xFF),
        (uint8_t)(y2 >> 8), (uint8_t)(y2 & 0xFF),
    };
    esp_err_t err = esp_lcd_panel_io_tx_param(s_s3_io, ILI9488_CASET, caset, 4);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_lcd_panel_io_tx_param(s_s3_io, ILI9488_RASET, raset, 4);
    if (err != ESP_OK) {
        return err;
    }
    return esp_lcd_panel_io_tx_param(s_s3_io, ILI9488_RAMWR, NULL, 0);
}

/* Draw one RGB565 window: window commands, then the payload as one
 * queued DMA chain (lcd_cmd -1: RAMWR was already sent above; the
 * panel-io splits payloads larger than the bus max_transfer_sz).
 *
 * Bring-up offsets (CLOCK_ILI_XOFF/YOFF): shift the whole address
 * window in controller RAM for assemblies that clip 0-319/0-479
 * differently. Defaults (0) are the identity; applied to every draw -
 * LVGL flushes and the boot test pattern alike. The shifted window is
 * CLIPPED here (not just clamped - s3_lcd_window must never see an
 * out-of-range value): a window pushed past the edge simply clips,
 * like the panel itself would. The clip also has to keep the pixel
 * payload consistent with the window the controller actually arms, so
 * the length is computed from the CLIPPED width/height, and the
 * clipped-off leading pixels/rows are skipped in the source: pixel
 * (i, j) of the clipped payload comes from source pixel
 * (lead_x + i, lead_y + j) of the caller's w_src x h_src row-major
 * buffer. Source rows are w_src pixels wide while the payload rows
 * are cw wide, so a column-clipped window cannot be expressed by
 * merely advancing the base pointer - the surviving rows are
 * compacted to the front of the staging buffer in place instead
 * (every destination is at or below its source, so the forward
 * row-by-row memmove is safe, and the DMA start stays 4-byte
 * aligned at the buffer base). Returns ESP_ERR_NOT_FOUND when the
 * shifted window clips away entirely: nothing is queued in that
 * case, so on_color_trans_done will NOT fire for this call. */
static esp_err_t s3_lcd_draw_bitmap(int x1, int y1, int x2, int y2,
                                    uint16_t *rgb565)
{
    const int w_src = x2 - x1 + 1;
    const int h_src = y2 - y1 + 1;
    const int sx1 = x1 + CONFIG_CLOCK_ILI_XOFF;
    const int sx2 = x2 + CONFIG_CLOCK_ILI_XOFF;
    const int sy1 = y1 + CONFIG_CLOCK_ILI_YOFF;
    const int sy2 = y2 + CONFIG_CLOCK_ILI_YOFF;
    /* Off-panel test must be on the SHIFTED range (not the clamped
     * values): a window shifted entirely past an edge would clamp to
     * a degenerate window whose lead runs past the source bounds. */
    if (sx2 < 0 || sx1 > S3_LCD_NATIVE_W - 1 ||
        sy2 < 0 || sy1 > S3_LCD_NATIVE_H - 1) {
        return ESP_ERR_NOT_FOUND;   /* window entirely off-panel */
    }
    const int cx1 = s3_lcd_clamp(sx1, 0, S3_LCD_NATIVE_W - 1);
    const int cx2 = s3_lcd_clamp(sx2, 0, S3_LCD_NATIVE_W - 1);
    const int cy1 = s3_lcd_clamp(sy1, 0, S3_LCD_NATIVE_H - 1);
    const int cy2 = s3_lcd_clamp(sy2, 0, S3_LCD_NATIVE_H - 1);
    const int cw = cx2 - cx1 + 1;      /* clipped window width  */
    const int ch = cy2 - cy1 + 1;      /* clipped window height */
    const int lead_x = cx1 - sx1;      /* columns clipped off the left  */
    const int lead_y = cy1 - sy1;      /* rows clipped off the top     */
    if (cw != w_src || ch != h_src) {
        /* Some edge clipped: compact the surviving ch rows of cw
         * pixels to the front (drops lead_x leading columns, the
         * w_src - cw - lead_x trailing columns and lead_y leading
         * rows in one pass). No-op when only trailing rows were
         * clipped (cw == w_src, lead_x == lead_y == 0). */
        for (int j = 0; j < ch; j++) {
            memmove(rgb565 + (size_t)j * cw,
                    rgb565 + (size_t)(lead_y + j) * w_src + lead_x,
                    (size_t)cw * sizeof(uint16_t));
        }
    }
    esp_err_t err = s3_lcd_window(cx1, cy1, cx2, cy2);
    if (err != ESP_OK) {
        return err;
    }
    return esp_lcd_panel_io_tx_color(s_s3_io, -1, rgb565,
                                     (size_t)cw * ch * 2);
}

/* esp_lcd panel-io callback: runs in SPI ISR context when the LAST
 * chunk of a tx_color chain lands. lv_display_flush_ready only clears
 * the display's flushing flag — the same call esp_lvgl_port makes
 * from this same callback. Must NOT take the LVGL mutex here. */
static bool s3_on_color_trans_done(esp_lcd_panel_io_handle_t io,
                                   esp_lcd_panel_io_event_data_t *edata,
                                   void *ctx)
{
    (void)io;
    (void)edata;
    (void)ctx;
    if (s_s3_disp) {
        lv_display_flush_ready(s_s3_disp);
    }
    return false;
}

/* LVGL flush: hands over a strip of the LOGICAL 480x320 canvas
 * (partial mode; w up to 480, h as many rows as fit the draw buffer),
 * rows in logical order. Rotate 90 deg into the native 320x480 scan
 * while swapping the RGB565 bytes: LVGL stores each pixel
 * little-endian (byte 0 = low half G/B, byte 1 = high half R/G) but
 * the ILI9488 SPI stream is MSB-first, so the HIGH byte must go out
 * first — both bytes of every 16-bit pixel get swapped (the reason
 * LVGL still carries the legacy LV_COLOR_16_SWAP option).
 * 90 deg mapping (lv_display_rotate_area, ROTATION_90):
 * logical (x, y) -> native (y, 479 - x), so the logical strip
 * (x1..x2, y1..y2) becomes native window x [y1..y2],
 * y [479-x2 .. 479-x1]. */
static void s3_flush(lv_display_t *disp, const lv_area_t *area, uint8_t *px)
{
    const int w = area->x2 - area->x1 + 1;
    const int h = area->y2 - area->y1 + 1;
    if (w <= 0 || h <= 0) {
        lv_display_flush_ready(disp);
        return;
    }
    if ((size_t)w * h > S3_LCD_STRIP_PX) {
        /* Impossible with the strip-sized draw buffers above; hard
         * guard so a future buffer shrink fails visibly. */
        ESP_LOGE(TAG, "flush %dx%d exceeds stage buffer", w, h);
        lv_display_flush_ready(disp);
        return;
    }
    const uint16_t *src = (const uint16_t *)px;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            uint16_t c = src[y * w + x];
            c = (uint16_t)((c >> 8) | (c << 8));  /* RGB565 byte swap */
            s_s3_stage[(w - 1 - x) * h + y] = c;
        }
    }
    esp_err_t err = s3_lcd_draw_bitmap(area->y1, S3_LCD_NATIVE_H - 1 - area->x2,
                                       area->y2, S3_LCD_NATIVE_H - 1 - area->x1,
                                       s_s3_stage);
    if (err == ESP_ERR_NOT_FOUND) {
        /* The XOFF/YOFF-shifted window clipped away entirely: no
         * transfer was queued, so s3_on_color_trans_done will not
         * fire - release LVGL here. */
        lv_display_flush_ready(disp);
        return;
    }
    if (err != ESP_OK) {
        /* Unstick LVGL on error: the ISR callback only fires for a
         * successfully queued transfer. tx_color can also fail AFTER
         * queueing some of its DMA chunks - those chunks are still
         * reading s_s3_stage, so drain the panel-io queue (the same
         * zero-length tx_param barrier as the boot test pattern uses)
         * BEFORE flush_ready lets LVGL rotate the next strip into
         * this same buffer. A failing barrier means chunks may STILL
         * be in flight when that happens - log it, nothing more can
         * be done from here. */
        ESP_LOGE(TAG, "ili9488 tx_color: %s", esp_err_to_name(err));
        err = esp_lcd_panel_io_tx_param(s_s3_io, 0x00, NULL, 0);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "ili9488 dma drain barrier: %s", esp_err_to_name(err));
        }
        lv_display_flush_ready(disp);
    }
    /* Success: flush_ready comes from s3_on_color_trans_done when the
     * DMA chain completes. */
}

static void s3_lv_pump_task(void *arg)
{
    (void)arg;
    /* Same inline-tick pump as the sim path: a lv_tick_set_cb that
     * returns a constant freezes lv_tick_elaps at 0 => no LVGL timer
     * ever fires. */
    while (1) {
        display_lock();
        lv_tick_inc(10);
        uint32_t next = lv_timer_handler();
        display_unlock();
        vTaskDelay(pdMS_TO_TICKS(next > 10 ? 10 : (next ? next : 5)));
    }
}

#if CONFIG_CLOCK_ILI_BOOT_TESTPATTERN
/* Bring-up test pattern (CLOCK_ILI_BOOT_TESTPATTERN): clear the
 * native panel to black, then draw a 1px white border and 16x16
 * corner markers (red top-left, green top-right, blue bottom-left,
 * white bottom-right) - all in the NATIVE 320x480 frame, before LVGL
 * ever flushes, so wiring faults are readable at a glance:
 *   red corner not at physical top-left   -> mirror (MADCTL MX/MY)
 *   red and blue corners swapped           -> colour order (BGR)
 *   background renders white, border black -> inversion (INVON)
 *   border clipped / black stripe on an edge -> XOFF/YOFF offset
 * Reuses s_s3_stage (LVGL flushes have not started, no contention)
 * and byte-swaps every pixel exactly like s3_flush does - the ILI9488
 * SPI stream is MSB-first. */
#define S3_TEST_MARK 16   /* corner marker edge, native px */

static void s3_lcd_test_pattern(void)
{
    const int xm = S3_LCD_NATIVE_W - 1 - S3_TEST_MARK;  /* 303 */
    const int ym = S3_LCD_NATIVE_H - 1 - S3_TEST_MARK;  /* 463 */
    for (int y0 = 0; y0 < S3_LCD_NATIVE_H; y0 += S3_LCD_STRIP_H) {
        /* DMA barrier - refill only after the previous strip has
         * landed: esp_lcd_panel_io_tx_color is ASYNC (it queues the
         * chunks and returns), so without this the CPU refill of
         * s_s3_stage for strip N+1 lands inside strip N's DMA window
         * (~2.56 ms for 12800 bytes at 40 MHz) and the pattern
         * smears exactly during bring-up. A zero-length
         * esp_lcd_panel_io_tx_param acquires the SPI bus and drains
         * every queued transaction before its own command goes out
         * (IDF v6.1.1 esp_lcd_panel_io_spi.c:219-225); the 0x00
         * command byte is the ILI9488 NOP, harmless to the armed
         * RAMWR window. */
        esp_err_t err = esp_lcd_panel_io_tx_param(s_s3_io, 0x00, NULL, 0);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "test pattern barrier: %s", esp_err_to_name(err));
            return;
        }
        for (int y = 0; y < S3_LCD_STRIP_H; y++) {
            const int py = y0 + y;   /* native row */
            for (int x = 0; x < S3_LCD_NATIVE_W; x++) {
                uint16_t c = 0x0000;   /* clear to black */
                if (x >= 1 && x <= S3_TEST_MARK &&
                    py >= 1 && py <= S3_TEST_MARK) {
                    c = 0xF800;   /* red: top-left */
                } else if (x >= xm && x <= S3_LCD_NATIVE_W - 2 &&
                           py >= 1 && py <= S3_TEST_MARK) {
                    c = 0x07E0;   /* green: top-right */
                } else if (x >= 1 && x <= S3_TEST_MARK &&
                           py >= ym && py <= S3_LCD_NATIVE_H - 2) {
                    c = 0x001F;   /* blue: bottom-left */
                } else if (x >= xm && x <= S3_LCD_NATIVE_W - 2 &&
                           py >= ym && py <= S3_LCD_NATIVE_H - 2) {
                    c = 0xFFFF;   /* white: bottom-right */
                } else if (x == 0 || x == S3_LCD_NATIVE_W - 1 ||
                           py == 0 || py == S3_LCD_NATIVE_H - 1) {
                    c = 0xFFFF;   /* 1px white border */
                }
                s_s3_stage[y * S3_LCD_NATIVE_W + x] =
                    (uint16_t)((c >> 8) | (c << 8));   /* byte swap */
            }
        }
        err = s3_lcd_draw_bitmap(0, y0, S3_LCD_NATIVE_W - 1,
                                  y0 + S3_LCD_STRIP_H - 1,
                                  s_s3_stage);
        if (err == ESP_ERR_NOT_FOUND) {
            /* Strip fully off-panel after the XOFF/YOFF shift: the
             * draw clipped away entirely, keep the remaining strips. */
            continue;
        }
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "test pattern tx: %s", esp_err_to_name(err));
            return;
        }
    }
}
#endif /* CLOCK_ILI_BOOT_TESTPATTERN */

esp_err_t display_s3_init(void)
{
    /* SPI bus: max_transfer_sz covers one full staging-buffer flush
     * (320*20 RGB565 bytes); the panel-io chunks anything larger. */
    const spi_bus_config_t buscfg = {
        .mosi_io_num = CONFIG_CLOCK_S3_LCD_MOSI,
        .miso_io_num = -1,   /* write-only panel */
        .sclk_io_num = CONFIG_CLOCK_S3_LCD_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = S3_LCD_STRIP_PX * 2,
    };
    esp_err_t err = spi_bus_initialize(S3_LCD_SPI_HOST, &buscfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) {
        return err;
    }

    /* Panel IO on the SPI bus. All flags stay zero: with none of
     * dc_high_on_cmd / dc_low_on_data / dc_low_on_param set, the
     * driver drives D/C LOW for the command phase and HIGH for the
     * data phase — exactly what the ILI9488 wants (verified against
     * IDF v6.1.1 esp_lcd_io_spi.h; dc_as_data_phase does not exist). */
    const esp_lcd_panel_io_spi_config_t iocfg = {
        .cs_gpio_num = (gpio_num_t)CONFIG_CLOCK_S3_LCD_CS,
        .dc_gpio_num = (gpio_num_t)CONFIG_CLOCK_S3_LCD_DC,
        .spi_mode = 0,
        .pclk_hz = CONFIG_CLOCK_S3_LCD_SPI_HZ,  /* 40 MHz, user-pinned */
        .trans_queue_depth = 10,
        .on_color_trans_done = s3_on_color_trans_done,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    err = esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)S3_LCD_SPI_HOST,
                                  &iocfg, &s_s3_io);
    if (err != ESP_OK) {
        /* Bus stays initialized on panel-io failure — free it so a
         * retry / later boot stage can reuse SPI2_HOST. */
        spi_bus_free(S3_LCD_SPI_HOST);
        return err;
    }

    /* Manual reset (there is no esp_lcd panel device layer to do it):
     * RST low >= 10 us (10 ms here is generous), then wait out the
     * rail before waking the controller. */
    const gpio_config_t rstcfg = {
        .pin_bit_mask = 1ULL << CONFIG_CLOCK_S3_LCD_RST,
        .mode = GPIO_MODE_OUTPUT,
    };
    err = gpio_config(&rstcfg);
    if (err != ESP_OK) {
        /* Non-fatal: on a warm boot the controller is already out of
         * reset — log and keep booting. */
        ESP_LOGE(TAG, "rst gpio_config: %s", esp_err_to_name(err));
    }
    gpio_set_level((gpio_num_t)CONFIG_CLOCK_S3_LCD_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level((gpio_num_t)CONFIG_CLOCK_S3_LCD_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(120));

    /* ILI9488 init over panel-io commands:
     *   SLPOUT 0x11  wake; 120 ms for the oscillator to stabilise
     *   COLMOD 0x3A  0x55 = 16 bpp RGB565 (matches the LVGL buffers)
     *   MADCTL 0x36  CLOCK_ILI_* effective value (default 0x48 =
     *                MX mirror + BGR order)
     *   INVON  0x21  invert (typical for IPS cells; CLOCK_ILI_INVON)
     *   DISPON 0x29  display on
     * The orientation/polarity values are ON-HW CALIBRATION KNOBS
     * (Kconfig CLOCK_ILI_*): the defaults assume the module's row/col
     * drive and colour order. If the image lands mirrored/rotated or
     * the colours are wrong/inverted on the real panel, tune
     * CLOCK_ILI_MADCTL / CLOCK_ILI_BGR / CLOCK_ILI_SWAP_XY /
     * CLOCK_ILI_INVON (and the CLOCK_ILI_XOFF/YOFF address offsets)
     * - no driver code edits needed. The LVGL rotation direction
     * (ROTATION_90 vs 270 below) remains the one code-level knob. */
    ESP_LOGI(TAG,
             "ili9488 cal: madctl 0x%02X (bgr %d mv %d) invon %d xoff %d yoff %d testpattern %d",
             S3_LCD_MADCTL_EFF, S3_LCD_BGR_BIT != 0, S3_LCD_MV_BIT != 0,
             S3_LCD_INVON_ON, CONFIG_CLOCK_ILI_XOFF, CONFIG_CLOCK_ILI_YOFF,
             S3_LCD_TPAT_ON);
    err = s3_lcd_cmd(ILI9488_SLPOUT, NULL, 0);
    if (err != ESP_OK) {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(120));
    const uint8_t colmod = 0x55;
    err = s3_lcd_cmd(ILI9488_COLMOD, &colmod, 1);
    if (err != ESP_OK) {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(10));   /* interface format settle time */
    const uint8_t madctl = S3_LCD_MADCTL_EFF;
    err = s3_lcd_cmd(ILI9488_MADCTL, &madctl, 1);
    if (err != ESP_OK) {
        return err;
    }
#if CONFIG_CLOCK_ILI_INVON
    err = s3_lcd_cmd(ILI9488_INVON, NULL, 0);
    if (err != ESP_OK) {
        return err;
    }
#endif
    err = s3_lcd_cmd(ILI9488_DISPON, NULL, 0);
    if (err != ESP_OK) {
        return err;
    }

    /* Backlight PWM (display_p4.inc pattern: LEDC 5 kHz, 12-bit). */
    const ledc_timer_config_t tim = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_12_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = 5000,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    err = ledc_timer_config(&tim);
    if (err != ESP_OK) {
        /* Non-fatal: backlight stays in its power-on state — log. */
        ESP_LOGE(TAG, "ledc_timer_config: %s", esp_err_to_name(err));
    }
    const ledc_channel_config_t bl = {
        .gpio_num = CONFIG_CLOCK_S3_LCD_BL,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .timer_sel = LEDC_TIMER_0,
        .duty = 4095,
        .hpoint = 0,
        .flags = { .output_invert = 0 },
    };
    err = ledc_channel_config(&bl);
    if (err != ESP_OK) {
        /* Non-fatal: no PWM dimming until then, clock still boots. */
        ESP_LOGE(TAG, "ledc_channel_config: %s", esp_err_to_name(err));
    }

#if CONFIG_CLOCK_ILI_BOOT_TESTPATTERN
    /* Visual bring-up check while nothing else owns the panel (see
     * s3_lcd_test_pattern): shows rotation / colour-order / inversion /
     * offset faults in the panel's own frame before LVGL's first flush
     * overwrites it. Hold it briefly so it can actually be seen. */
    s3_lcd_test_pattern();
    vTaskDelay(pdMS_TO_TICKS(2000));
#endif

    /* LVGL on the manual pump: same architecture as the sim path
     * (mutex + pump task + partial buffers), NOT esp_lvgl_port. */
    s_lv_mutex = xSemaphoreCreateMutex();
    if (!s_lv_mutex) {
        return ESP_ERR_NO_MEM;
    }
    lv_init();
    s_s3_disp = lv_display_create(S3_LCD_NATIVE_W, S3_LCD_NATIVE_H);
    if (!s_s3_disp) {
        return ESP_FAIL;
    }
    lv_display_set_color_format(s_s3_disp, LV_COLOR_FORMAT_RGB565);
    lv_display_set_flush_cb(s_s3_disp, s3_flush);
    lv_display_set_buffers(s_s3_disp, s_s3_draw[0], s_s3_draw[1],
                            sizeof(s_s3_draw[0]),
                            LV_DISPLAY_RENDER_MODE_PARTIAL);
    /* Landscape: ROTATION_90 makes the logical canvas 480x320
     * (lv_display_get_horizontal_resolution swaps h/v at 90/270),
     * mirroring the P4 landscape decision. Keep in sync with the
     * rotation comment in s3_flush(). */
    display_lock();
    lv_display_set_rotation(s_s3_disp, LV_DISPLAY_ROTATION_90);
    display_unlock();
    if (xTaskCreate(s3_lv_pump_task, "lvgl", 8192, NULL, 6, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    s_s3_inited = true;
    ESP_LOGI(TAG, "s3 MSP3520/ILI9488 up: %d MHz, mosi %d sclk %d cs %d dc %d rst %d bl %d",
             (int)(CONFIG_CLOCK_S3_LCD_SPI_HZ / 1000000),
             CONFIG_CLOCK_S3_LCD_MOSI, CONFIG_CLOCK_S3_LCD_SCLK,
             CONFIG_CLOCK_S3_LCD_CS, CONFIG_CLOCK_S3_LCD_DC,
             CONFIG_CLOCK_S3_LCD_RST, CONFIG_CLOCK_S3_LCD_BL);
    return ESP_OK;
}

void display_s3_backlight(uint8_t pct)
{
    if (pct > 100) {
        pct = 100;
    }
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, (uint32_t)pct * 4095 / 100);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

void display_s3_power(bool on)
{
    /* Backlight gating stays the PRIMARY power mechanism (NIGHT_SLEEP
     * just needs the pixels dark). On top of it, stop/start the
     * controller scan-out: DISPOFF (0x28) going down, DISPON (0x29)
     * coming up — both single-byte commands, trivially safe, queued on
     * the panel-io queue behind any in-flight flush. Ordering: kill
     * the backlight BEFORE DISPOFF (some panels flash a non-black
     * frame when scan-out stops), DISPON BEFORE relighting.
     * Deliberately NOT done here: the lowest-draw SLPIN (0x10) /
     * re-SLPOUT (0x11) upgrade — it needs the 120 ms oscillator
     * re-stabilisation delay before the first flush; revisit only if
     * the sleep-mode budget requires it. */
    if (!s_s3_inited) {
        return;
    }
    if (!on) {
        display_s3_backlight(0);
        esp_err_t err = s3_lcd_cmd(ILI9488_DISPOFF, NULL, 0);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "ili9488 DISPOFF: %s", esp_err_to_name(err));
        }
    } else {
        esp_err_t err = s3_lcd_cmd(ILI9488_DISPON, NULL, 0);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "ili9488 DISPON: %s", esp_err_to_name(err));
        }
        display_s3_backlight(100);
    }
}
