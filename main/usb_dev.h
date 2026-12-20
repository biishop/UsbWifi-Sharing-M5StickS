// Pile USB device (TinyUSB) : demarrage, etat, file d'evenements MTP.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#define USB_EP_MTP_EVENT  0x81
#define USB_EP_MTP_OUT    0x02
#define USB_EP_MTP_IN     0x82

// Prend le PHY USB (l'USB-Serial-JTAG disparait) et lance la tache TinyUSB.
esp_err_t usb_dev_start(void);

bool usb_dev_started(void);
// true quand le PC a configure l'appareil.
bool usb_dev_mounted(void);

// Met en file un evenement MTP a un parametre (ObjectAdded, ObjectRemoved...).
// Appelable depuis n'importe quelle tache.
void usb_dev_mtp_event(uint16_t code, uint32_t param);
