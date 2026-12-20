// Etape b : MTP sur un seul Stick (ecran, boutons, stockage, logs UART sur le Hat2-Bus).
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "app.h"
#include "buttons.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_rom_crc.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "lcd.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "objstore.h"
#include "pmic.h"
#include "storage.h"
#include "sync.h"
#include "link.h"
#include "usb_dev.h"

static const char *TAG = "main";

#define NVS_NAMESPACE "cfg"
#define NVS_KEY_ROLE  "role"

// Codes d'evenements MTP (PIMA 15740)
#define MTP_EVT_OBJECT_ADDED          0x4002
#define MTP_EVT_STORAGE_INFO_CHANGED  0x400C
#define MTP_STORAGE_ID                0x00010001u

typedef enum { SCREEN_STATUS, SCREEN_ROLE_SELECT } screen_t;

static struct {
    char role;              // 'A', 'B' ou 0 si pas encore choisi
    screen_t screen;
    char activity[24];
    char serial[13];        // adresse MAC en hexadecimal
    bool pmic_ok, lcd_ok, fs_ok;
    volatile bool download_requested;
} s_app;

char app_role(void)
{
    return s_app.role ? s_app.role : '?';
}

const char *app_serial(void)
{
    return s_app.serial;
}

void app_set_activity(const char *text)
{
    strlcpy(s_app.activity, text, sizeof(s_app.activity));
}

void app_request_download(void)
{
    s_app.download_requested = true;
}

static char role_load(void)
{
    nvs_handle_t h;
    uint8_t role = 0;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, NVS_KEY_ROLE, &role);
        nvs_close(h);
    }
    return (role == 'A' || role == 'B') ? (char)role : 0;
}

static void role_save(char role)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, NVS_KEY_ROLE, (uint8_t)role);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGI(TAG, "role enregistre : %c", role);
}

static void set_activity(const char *text)
{
    app_set_activity(text);
    ESP_LOGI(TAG, "activite : %s", text);
}

#define TEXT_X  4
#define LINE(n) (3 + (n) * FONT_H)

static void draw_role_select(void)
{
    lcd_clear(COL_BLACK);
    lcd_rect(0, 0, LCD_W, LCD_H, COL_YELLOW);
    lcd_text(TEXT_X, LINE(0), "Choix du role de ce Stick", COL_YELLOW, COL_BLACK);
    lcd_text(TEXT_X, LINE(2), "KEY1 : role A (point d'acces)", COL_WHITE, COL_BLACK);
    lcd_text(TEXT_X, LINE(3), "KEY2 : role B (station)", COL_WHITE, COL_BLACK);
    char line[32];
    snprintf(line, sizeof(line), "Role actuel : %c", s_app.role ? s_app.role : '-');
    lcd_text(TEXT_X, LINE(5), line, COL_GREY, COL_BLACK);
    lcd_text(TEXT_X, LINE(6), "(reinitialise l'appairage)", COL_GREY, COL_BLACK);
    lcd_text(TEXT_X, LINE(7), s_app.serial, COL_GREY, COL_BLACK);
    lcd_flush();
}

static void draw_status(void)
{
    char line[32];
    size_t total = 0, used = 0;
    int files = 0;
    storage_stats(&total, &used, &files);
    const int mv = pmic_battery_mv();

    lcd_clear(COL_BLACK);
    lcd_fill_rect(0, 0, LCD_W, LINE(1), COL_NAVY);
    snprintf(line, sizeof(line), "MTP Sync          Role %c", s_app.role);
    lcd_text(TEXT_X, LINE(0), line, COL_WHITE, COL_NAVY);

    if (usb_dev_mounted()) {
        lcd_text(TEXT_X, LINE(1), "USB  : MTP connecte", COL_GREEN, COL_BLACK);
    } else {
        lcd_text(TEXT_X, LINE(1), "USB  : MTP en attente du PC", COL_YELLOW, COL_BLACK);
    }
    char link[24];
    sync_status(link, sizeof(link));
    snprintf(line, sizeof(line), "Lien : %s", link);
    lcd_text(TEXT_X, LINE(2), line, strncmp(link, "synchro", 7) == 0 ? COL_GREEN : COL_YELLOW, COL_BLACK);
    snprintf(line, sizeof(line), "Fich.: %d", files);
    lcd_text(TEXT_X, LINE(3), line, COL_WHITE, COL_BLACK);
    snprintf(line, sizeof(line), "Libre: %u / %u ko", (unsigned)((total - used) / 1024), (unsigned)(total / 1024));
    lcd_text(TEXT_X, LINE(4), line, COL_WHITE, COL_BLACK);
    if (mv >= 0) {
        snprintf(line, sizeof(line), "Batt.: %d.%02d V", mv / 1000, (mv % 1000) / 10);
    } else {
        snprintf(line, sizeof(line), "Batt.: erreur PMIC");
    }
    lcd_text(TEXT_X, LINE(5), line, COL_WHITE, COL_BLACK);
    snprintf(line, sizeof(line), "Act. : %s", s_app.activity);
    lcd_text(TEXT_X, LINE(6), line, COL_CYAN, COL_BLACK);
    lcd_text(TEXT_X, LINE(7), s_app.serial, COL_GREY, COL_BLACK);
    lcd_flush();
}

static void draw(void)
{
    if (s_app.screen == SCREEN_ROLE_SELECT) {
        draw_role_select();
    } else {
        draw_status();
    }
}

static void enter_download_mode(void)
{
    lcd_clear(COL_BLACK);
    lcd_rect(0, 0, LCD_W, LCD_H, COL_RED);
    lcd_text(TEXT_X, LINE(2), "Mode flashage (download)", COL_RED, COL_BLACK);
    lcd_text(TEXT_X, LINE(4), "Le Stick redemarre...", COL_WHITE, COL_BLACK);
    lcd_flush();
    vTaskDelay(pdMS_TO_TICKS(300));   // laisse partir la reponse USB en cours
    if (pmic_enter_download_mode() != ESP_OK) {
        set_activity("echec mode flash");
    }
}

// Essai d'evenement MTP (prepare l'etape d) : cree un fichier cote Stick et
// previent le PC, pour voir si l'Explorateur se rafraichit sans F5.
static void create_local_test_file(void)
{
    static int counter;
    char name[OBJ_NAME_MAX], path[2 * OBJ_NAME_MAX + 8];
    uint32_t handle = 0;

    objstore_lock();
    do {
        snprintf(name, sizeof(name), "essai_%d.txt", ++counter);
    } while (objstore_find(0, name));
    if (objstore_child_path(0, name, path, sizeof(path))) {
        const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0664);
        if (fd >= 0) {
            char text[64];
            const int n = snprintf(text, sizeof(text), "Fichier cree par le Stick %c\r\n", s_app.role);
            const bool ok = write(fd, text, n) == n;
            close(fd);
            obj_t *o = ok ? objstore_add(0, 0, name, false) : NULL;
            if (o) {
                objstore_refresh(o);
                sync_local_put(name, false, o->size, o->mtime, esp_rom_crc32_le(0, (const uint8_t *)text, n));
                handle = o->handle;
            } else {
                unlink(path);
            }
        }
    }
    objstore_unlock();

    if (handle) {
        usb_dev_mtp_event(MTP_EVT_OBJECT_ADDED, handle);
        usb_dev_mtp_event(MTP_EVT_STORAGE_INFO_CHANGED, MTP_STORAGE_ID);
        set_activity(name);
    } else {
        set_activity("echec essai");
    }
}

// Commandes de maintenance recues sur l'UART de logs (fil RX, facultatif) :
// 'D' = mode flashage, 'R' = redemarrage, 'T' = fichier d'essai + evenement MTP.
static void create_local_test_file(void);

static void uart_cmd_task(void *arg)
{
    uart_driver_install(UART_NUM_0, 256, 0, 0, NULL, 0);
    for (;;) {
        uint8_t c;
        if (uart_read_bytes(UART_NUM_0, &c, 1, portMAX_DELAY) != 1) {
            continue;
        }
        switch (c) {
        case 'D':
            ESP_LOGW(TAG, "UART : mode flashage");
            app_request_download();
            break;
        case 'R':
            ESP_LOGW(TAG, "UART : redemarrage");
            pmic_reboot();
            break;
        case 'T':
            create_local_test_file();
            break;
        case 'S':
            sync_request_resync();
            break;
        default:
            break;
        }
    }
}

static void handle_button(btn_event_t ev)
{
    if (ev == BTN_EVT_BOTH_LONG) {
        enter_download_mode();
        return;
    }
    if (s_app.screen == SCREEN_ROLE_SELECT) {
        if (ev == BTN_EVT_KEY1_SHORT || ev == BTN_EVT_KEY2_SHORT) {
            const char role = (ev == BTN_EVT_KEY1_SHORT) ? 'A' : 'B';
            s_app.role = role;
            role_save(role);
            link_forget_peer();
            if (usb_dev_started() || !s_app.fs_ok) {
                // Le nom USB et la liaison dependent du role : on repart de zero.
                ESP_LOGI(TAG, "role choisi, redemarrage");
                esp_restart();
            }
            s_app.screen = SCREEN_STATUS;
            set_activity("role choisi");
            usb_dev_start();
            sync_start(s_app.role);
        }
        return;
    }
    switch (ev) {
    case BTN_EVT_KEY1_SHORT:
        sync_request_resync();
        set_activity("resync demandee");
        break;
    case BTN_EVT_KEY2_SHORT:
        create_local_test_file();
        break;
    case BTN_EVT_KEY2_LONG:
        s_app.screen = SCREEN_ROLE_SELECT;
        ESP_LOGI(TAG, "ecran de choix du role");
        break;
    default:
        break;
    }
}

void app_main(void)
{
    ESP_LOGI(TAG, "MTP Sync - etape d");

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    uint8_t mac[6] = { 0 };
    esp_efuse_mac_get_default(mac);
    snprintf(s_app.serial, sizeof(s_app.serial), "%02X%02X%02X%02X%02X%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    ESP_LOGI(TAG, "numero de serie : %s", s_app.serial);

    const esp_err_t pmic_err = pmic_init();
    if (pmic_err != ESP_OK) {
        ESP_LOGE(TAG, "PMIC : %s (l'ecran restera peut-etre noir)", esp_err_to_name(pmic_err));
    }
    s_app.pmic_ok = pmic_err == ESP_OK;
    ESP_ERROR_CHECK(lcd_init());
    s_app.lcd_ok = true;
    s_app.fs_ok = storage_init() == ESP_OK;
    if (!s_app.fs_ok) {
        ESP_LOGE(TAG, "stockage indisponible");
    }
    objstore_init();
    QueueHandle_t buttons = buttons_init();
    xTaskCreate(uart_cmd_task, "uart_cmd", 3072, NULL, 4, NULL);

    s_app.role = role_load();
    s_app.screen = s_app.role ? SCREEN_STATUS : SCREEN_ROLE_SELECT;
    strlcpy(s_app.activity, "pret", sizeof(s_app.activity));
    ESP_LOGI(TAG, "role : %c", s_app.role ? s_app.role : '-');
    draw();

    // L'USB (MTP) ne demarre qu'une fois le role connu : il donne son nom a l'appareil.
    if (s_app.role && s_app.fs_ok) {
        usb_dev_start();
        sync_start(s_app.role);
    }

    int64_t last_beat = 0;
    for (;;) {
        btn_event_t ev;
        if (xQueueReceive(buttons, &ev, pdMS_TO_TICKS(250)) == pdTRUE) {
            ESP_LOGI(TAG, "bouton : evenement %d", (int)ev);
            handle_button(ev);
        }
        if (s_app.download_requested) {
            s_app.download_requested = false;
            ESP_LOGW(TAG, "mode flashage demande par le PC");
            enter_download_mode();
        }
        draw();
        const int64_t now = esp_timer_get_time();
        if (now - last_beat >= 10 * 1000000LL) {
            last_beat = now;
            size_t total = 0, used = 0;
            int files = 0;
            storage_stats(&total, &used, &files);
            ESP_LOGI(TAG, "en vie : %s role %c, usb=%d, pmic=%d fs=%d, %d fichier(s), %u ko libres, batterie %d mV, tas %u",
                     s_app.serial, s_app.role ? s_app.role : '-', usb_dev_mounted(), s_app.pmic_ok, s_app.fs_ok,
                     files, (unsigned)((total - used) / 1024), pmic_battery_mv(), (unsigned)esp_get_free_heap_size());
        }
    }
}
