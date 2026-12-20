// Ecran ST7789 135x240 utilise en paysage (240x135), avec un tampon d'image complet.
#pragma once
#include <stdint.h>
#include "esp_err.h"

#define LCD_W  240
#define LCD_H  135

#define FONT_W 8
#define FONT_H 16

#define RGB565(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))

#define COL_BLACK   RGB565(0, 0, 0)
#define COL_WHITE   RGB565(255, 255, 255)
#define COL_GREY    RGB565(96, 96, 96)
#define COL_RED     RGB565(255, 0, 0)
#define COL_GREEN   RGB565(0, 255, 0)
#define COL_BLUE    RGB565(0, 0, 255)
#define COL_YELLOW  RGB565(255, 255, 0)
#define COL_CYAN    RGB565(0, 255, 255)
#define COL_NAVY    RGB565(0, 0, 96)

// Le rail de l'ecran doit deja etre allume (pmic_init).
esp_err_t lcd_init(void);

// Les fonctions de dessin ecrivent dans le tampon ; lcd_flush l'envoie a l'ecran.
void lcd_clear(uint16_t color);
void lcd_fill_rect(int x, int y, int w, int h, uint16_t color);
void lcd_rect(int x, int y, int w, int h, uint16_t color);
void lcd_text(int x, int y, const char *s, uint16_t fg, uint16_t bg);
void lcd_flush(void);
