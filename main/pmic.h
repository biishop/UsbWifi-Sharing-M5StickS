// PMIC M5PM1 du StickS3 : alimentation de l'ecran, tension batterie, mode flashage.
#pragma once
#include <stdint.h>
#include "esp_err.h"

// Initialise le bus I2C interne et allume le rail 3V3_L3B (LCD + retroeclairage).
esp_err_t pmic_init(void);

// Tension batterie en mV, ou -1 en cas d'erreur I2C.
int pmic_battery_mv(void);

// Demande au PMIC de redemarrer l'ESP32 en mode download (ROM) pour reflasher.
// Ne revient pas si la commande est acceptee.
esp_err_t pmic_enter_download_mode(void);

// Redemarrage complet de l'ESP32 par le PMIC.
esp_err_t pmic_reboot(void);
