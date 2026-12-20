// Boutons KEY1 / KEY2 : appuis courts, appuis longs et appui long simultane.
#pragma once
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

typedef enum {
    BTN_EVT_KEY1_SHORT,
    BTN_EVT_KEY1_LONG,
    BTN_EVT_KEY2_SHORT,
    BTN_EVT_KEY2_LONG,
    BTN_EVT_BOTH_LONG,
} btn_event_t;

#define BTN_LONG_MS       1500
#define BTN_BOTH_LONG_MS  3000

// Lance la tache de scrutation et renvoie la file des evenements (btn_event_t).
QueueHandle_t buttons_init(void);
