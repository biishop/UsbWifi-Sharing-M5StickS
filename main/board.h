// Brochage du M5Stack StickS3, releve sur le schema V0.6 et sur M5GFX/M5Unified.
#pragma once

// LCD ST7789 135x240 (bus SPI 3 fils, pas de MISO)
#define PIN_LCD_MOSI   39
#define PIN_LCD_SCLK   40
#define PIN_LCD_CS     41
#define PIN_LCD_DC     45
#define PIN_LCD_RST    21
#define PIN_LCD_BL     38      // retroeclairage, actif a l'etat haut
#define LCD_SPI_HZ     (40 * 1000 * 1000)

// Boutons, actifs a l'etat bas, pull-up externes
#define PIN_KEY1       11
#define PIN_KEY2       12

// Bus I2C interne : PMIC M5PM1 (0x6E), IMU BMI270 (0x68), codec ES8311 (0x18)
#define PIN_I2C_SDA    47
#define PIN_I2C_SCL    48
#define PMIC_I2C_ADDR  0x6E
#define PIN_PMIC_IRQ   13

// Logs UART0 sur le connecteur Hat2-Bus (2x8 femelle) : broche 1 = GND,
// broche 10 = GPIO43 (TX), broche 12 = GPIO44 (RX). Voir sdkconfig.defaults.
#define PIN_LOG_TX     43
#define PIN_LOG_RX     44

// Port Grove, libre : jaune = GPIO9, blanc = GPIO10
#define PIN_GROVE_YELLOW  9
#define PIN_GROVE_WHITE   10

// USB-OTG Full Speed
#define PIN_USB_DM     19
#define PIN_USB_DP     20
