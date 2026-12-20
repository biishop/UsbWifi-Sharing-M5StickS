#include "usb_dev.h"
#include "device/usbd_pvt.h"
#include "esp_log.h"
#include "esp_private/usb_phy.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "tusb.h"

static const char *TAG = "usb";

#define EVENT_MIN_INTERVAL_US  (20 * 1000)

typedef struct {
    uint16_t code;
    uint32_t param;
} mtp_evt_t;

// Conteneur d'evenement MTP sur l'endpoint interrupt (PIMA 15740, annexe USB).
// On l'envoie nous-memes : la structure mtp_event_t de TinyUSB 0.21 n'a pas ce format.
typedef struct TU_ATTR_PACKED {
    uint32_t len;
    uint16_t type;
    uint16_t code;
    uint32_t transaction_id;
    uint32_t param;
} event_container_t;

static usb_phy_handle_t s_phy;
static QueueHandle_t s_events;
static volatile bool s_started, s_mounted;
static TU_ATTR_ALIGNED(4) event_container_t s_evt_buf;
static int64_t s_last_event_us;

void tud_mount_cb(void)
{
    s_mounted = true;
    ESP_LOGI(TAG, "configure par le PC");
}

void tud_umount_cb(void)
{
    s_mounted = false;
    ESP_LOGI(TAG, "deconnecte");
}

void tud_suspend_cb(bool remote_wakeup_en)
{
    (void)remote_wakeup_en;
    ESP_LOGI(TAG, "bus suspendu");
}

void tud_resume_cb(void)
{
    ESP_LOGI(TAG, "bus repris");
}

static void pump_events(void)
{
    mtp_evt_t evt;
    if (!s_mounted || !tud_mtp_mounted()) {
        // Personne pour les recevoir : le PC relira tout a la prochaine connexion.
        while (xQueueReceive(s_events, &evt, 0) == pdTRUE) {
        }
        return;
    }
    if (esp_timer_get_time() - s_last_event_us < EVENT_MIN_INTERVAL_US ||
        usbd_edpt_busy(0, USB_EP_MTP_EVENT)) {
        return;
    }
    if (xQueueReceive(s_events, &evt, 0) != pdTRUE) {
        return;
    }
    s_evt_buf = (event_container_t) {
        .len = sizeof(event_container_t),
        .type = MTP_CONTAINER_TYPE_EVENT_BLOCK,
        .code = evt.code,
        .transaction_id = 0xFFFFFFFF,
        .param = evt.param,
    };
    if (usbd_edpt_claim(0, USB_EP_MTP_EVENT) &&
        usbd_edpt_xfer(0, USB_EP_MTP_EVENT, (uint8_t *)&s_evt_buf, sizeof(s_evt_buf), false)) {
        ESP_LOGI(TAG, "evenement MTP 0x%04X param 0x%08X envoye", evt.code, (unsigned)evt.param);
    } else {
        ESP_LOGW(TAG, "evenement MTP 0x%04X perdu", evt.code);
    }
    s_last_event_us = esp_timer_get_time();
}

static void usb_task(void *arg)
{
    for (;;) {
        tud_task_ext(10, false);
        pump_events();
    }
}

esp_err_t usb_dev_start(void)
{
    if (s_started) {
        return ESP_OK;
    }
    s_events = xQueueCreate(32, sizeof(mtp_evt_t));

    const usb_phy_config_t phy_cfg = {
        .controller = USB_PHY_CTRL_OTG,
        .target = USB_PHY_TARGET_INT,
        .otg_mode = USB_OTG_MODE_DEVICE,
        .otg_speed = USB_PHY_SPEED_FULL,
    };
    esp_err_t err = usb_new_phy(&phy_cfg, &s_phy);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "PHY USB : %s", esp_err_to_name(err));
        return err;
    }
    const tusb_rhport_init_t init = {
        .role = TUSB_ROLE_DEVICE,
        .speed = TUSB_SPEED_FULL,
    };
    if (!tusb_init(0, &init)) {
        ESP_LOGE(TAG, "tusb_init a echoue");
        return ESP_FAIL;
    }
    xTaskCreate(usb_task, "usb", 8192, NULL, 6, NULL);
    s_started = true;
    ESP_LOGI(TAG, "pile USB demarree (MTP)");
    return ESP_OK;
}

bool usb_dev_started(void)
{
    return s_started;
}

bool usb_dev_mounted(void)
{
    return s_mounted;
}

void usb_dev_mtp_event(uint16_t code, uint32_t param)
{
    if (!s_events) {
        return;
    }
    const mtp_evt_t evt = { .code = code, .param = param };
    if (xQueueSend(s_events, &evt, 0) != pdTRUE) {
        ESP_LOGW(TAG, "file d'evenements pleine");
    }
}
