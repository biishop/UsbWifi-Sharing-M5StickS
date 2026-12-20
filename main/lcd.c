#include "lcd.h"
#include "board.h"
#include "font8x16.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "lcd";

// Orientation paysage. La zone visible du ST7789 (135x240) est decalee de
// (52, 40) dans sa memoire 240x320 ; en paysage les axes sont echanges.
// A ajuster ici si l'image est a l'envers ou decalee d'un pixel.
#define LCD_SWAP_XY   true
#define LCD_MIRROR_X  true
#define LCD_MIRROR_Y  false
#define LCD_GAP_X     40
#define LCD_GAP_Y     (LCD_MIRROR_X ? 53 : 52)
#define LCD_ORDER     LCD_RGB_ELEMENT_ORDER_BGR
#define LCD_INVERT    true

static esp_lcd_panel_handle_t s_panel;
static uint16_t *s_fb;                 // pixels deja en ordre d'octets SPI (gros-boutiste)
static SemaphoreHandle_t s_flush_done;

static inline uint16_t to_bus(uint16_t c)
{
    return (uint16_t)((c << 8) | (c >> 8));
}

static bool on_flush_done(esp_lcd_panel_io_handle_t io, esp_lcd_panel_io_event_data_t *edata, void *ctx)
{
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_flush_done, &woken);
    return woken == pdTRUE;
}

esp_err_t lcd_init(void)
{
    s_flush_done = xSemaphoreCreateBinary();
    s_fb = heap_caps_calloc(LCD_W * LCD_H, sizeof(uint16_t), MALLOC_CAP_DMA);
    if (!s_flush_done || !s_fb) {
        return ESP_ERR_NO_MEM;
    }

    const spi_bus_config_t bus_cfg = {
        .sclk_io_num = PIN_LCD_SCLK,
        .mosi_io_num = PIN_LCD_MOSI,
        .miso_io_num = -1,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = LCD_W * 40 * sizeof(uint16_t),
    };
    esp_err_t err = spi_bus_initialize(SPI3_HOST, &bus_cfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) {
        return err;
    }

    esp_lcd_panel_io_handle_t io = NULL;
    const esp_lcd_panel_io_spi_config_t io_cfg = {
        .dc_gpio_num = PIN_LCD_DC,
        .cs_gpio_num = PIN_LCD_CS,
        .pclk_hz = LCD_SPI_HZ,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        .spi_mode = 0,
        .trans_queue_depth = 10,
        .on_color_trans_done = on_flush_done,
    };
    err = esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)SPI3_HOST, &io_cfg, &io);
    if (err != ESP_OK) {
        return err;
    }

    const esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = PIN_LCD_RST,
        .rgb_ele_order = LCD_ORDER,
        .bits_per_pixel = 16,
    };
    err = esp_lcd_new_panel_st7789(io, &panel_cfg, &s_panel);
    if (err != ESP_OK) {
        return err;
    }
    esp_lcd_panel_reset(s_panel);
    esp_lcd_panel_init(s_panel);
    esp_lcd_panel_invert_color(s_panel, LCD_INVERT);
    esp_lcd_panel_swap_xy(s_panel, LCD_SWAP_XY);
    esp_lcd_panel_mirror(s_panel, LCD_MIRROR_X, LCD_MIRROR_Y);
    esp_lcd_panel_set_gap(s_panel, LCD_GAP_X, LCD_GAP_Y);

    lcd_clear(COL_BLACK);
    lcd_flush();
    esp_lcd_panel_disp_on_off(s_panel, true);

    const gpio_config_t bl_cfg = {
        .pin_bit_mask = 1ULL << PIN_LCD_BL,
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&bl_cfg);
    gpio_set_level(PIN_LCD_BL, 1);
    ESP_LOGI(TAG, "ecran initialise (%dx%d)", LCD_W, LCD_H);
    return ESP_OK;
}

void lcd_fill_rect(int x, int y, int w, int h, uint16_t color)
{
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > LCD_W) { w = LCD_W - x; }
    if (y + h > LCD_H) { h = LCD_H - y; }
    if (w <= 0 || h <= 0) {
        return;
    }
    const uint16_t c = to_bus(color);
    for (int j = y; j < y + h; j++) {
        uint16_t *p = &s_fb[j * LCD_W + x];
        for (int i = 0; i < w; i++) {
            p[i] = c;
        }
    }
}

void lcd_clear(uint16_t color)
{
    lcd_fill_rect(0, 0, LCD_W, LCD_H, color);
}

void lcd_rect(int x, int y, int w, int h, uint16_t color)
{
    lcd_fill_rect(x, y, w, 1, color);
    lcd_fill_rect(x, y + h - 1, w, 1, color);
    lcd_fill_rect(x, y, 1, h, color);
    lcd_fill_rect(x + w - 1, y, 1, h, color);
}

void lcd_text(int x, int y, const char *s, uint16_t fg, uint16_t bg)
{
    const uint16_t f = to_bus(fg), b = to_bus(bg);
    for (; *s; s++, x += FONT_W) {
        unsigned ch = (unsigned char)*s;
        if (ch < 32 || ch > 126) {
            ch = '?';
        }
        if (x < 0 || y < 0 || x + FONT_W > LCD_W || y + FONT_H > LCD_H) {
            continue;
        }
        const uint8_t *glyph = font8x16[ch - 32];
        for (int j = 0; j < FONT_H; j++) {
            uint16_t *p = &s_fb[(y + j) * LCD_W + x];
            const uint8_t bits = glyph[j];
            for (int i = 0; i < FONT_W; i++) {
                p[i] = (bits & (0x80 >> i)) ? f : b;
            }
        }
    }
}

void lcd_flush(void)
{
    xSemaphoreTake(s_flush_done, 0);   // purge un eventuel signal en retard
    if (esp_lcd_panel_draw_bitmap(s_panel, 0, 0, LCD_W, LCD_H, s_fb) == ESP_OK) {
        // Attend la fin de l'envoi : le tampon ne doit pas changer pendant le transfert.
        xSemaphoreTake(s_flush_done, pdMS_TO_TICKS(500));
    }
}
