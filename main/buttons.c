#include "buttons.h"
#include "board.h"
#include <stdbool.h>
#include "driver/gpio.h"
#include "freertos/task.h"

#define POLL_MS      10
#define DEBOUNCE_N   3      // echantillons identiques consecutifs
#define SHORT_MIN_MS 30

typedef struct {
    int pin;
    bool stable;            // etat anti-rebond, true = appuye
    int same;               // echantillons bruts consecutifs differents de stable
    int held_ms;
    bool consumed;          // un evenement a deja ete emis pour cet appui
} key_t;

static QueueHandle_t s_queue;

static void emit(btn_event_t ev)
{
    xQueueSend(s_queue, &ev, 0);
}

static void debounce(key_t *k)
{
    const bool raw = gpio_get_level(k->pin) == 0;
    if (raw == k->stable) {
        k->same = 0;
    } else if (++k->same >= DEBOUNCE_N) {
        k->stable = raw;
        k->same = 0;
    }
}

static void buttons_task(void *arg)
{
    key_t k1 = { .pin = PIN_KEY1 }, k2 = { .pin = PIN_KEY2 };
    bool prev1 = false, prev2 = false;
    int both_ms = 0;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
        debounce(&k1);
        debounce(&k2);

        if (k1.stable && k2.stable) {
            // Combinaison : annule les evenements individuels des deux touches.
            k1.consumed = k2.consumed = true;
            if (both_ms < BTN_BOTH_LONG_MS) {
                both_ms += POLL_MS;
                if (both_ms >= BTN_BOTH_LONG_MS) {
                    emit(BTN_EVT_BOTH_LONG);
                }
            }
        } else {
            both_ms = 0;
        }

        key_t *keys[2] = { &k1, &k2 };
        bool *prevs[2] = { &prev1, &prev2 };
        const btn_event_t shorts[2] = { BTN_EVT_KEY1_SHORT, BTN_EVT_KEY2_SHORT };
        const btn_event_t longs[2] = { BTN_EVT_KEY1_LONG, BTN_EVT_KEY2_LONG };
        for (int i = 0; i < 2; i++) {
            key_t *k = keys[i];
            if (k->stable) {
                if (!*prevs[i]) {
                    k->held_ms = 0;
                    k->consumed = keys[1 - i]->stable;
                }
                k->held_ms += POLL_MS;
                if (!k->consumed && k->held_ms >= BTN_LONG_MS) {
                    k->consumed = true;
                    emit(longs[i]);
                }
            } else if (*prevs[i]) {
                if (!k->consumed && k->held_ms >= SHORT_MIN_MS) {
                    emit(shorts[i]);
                }
                k->consumed = false;
            }
            *prevs[i] = k->stable;
        }
    }
}

QueueHandle_t buttons_init(void)
{
    const gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << PIN_KEY1) | (1ULL << PIN_KEY2),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,   // en plus des pull-up externes
    };
    gpio_config(&cfg);
    s_queue = xQueueCreate(8, sizeof(btn_event_t));
    xTaskCreate(buttons_task, "buttons", 2560, NULL, 5, NULL);
    return s_queue;
}
