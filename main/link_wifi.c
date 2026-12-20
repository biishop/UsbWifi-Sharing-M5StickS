// Liaison Wi-Fi : le Stick A ouvre un point d'acces et ecoute en TCP, le Stick B
// s'y connecte. Appairage : au premier demarrage, B cherche un reseau
// "MTPSync-xxxxxx", retient le plus fort en NVS et ne se connecte plus qu'a lui.
#include "link.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include "app.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "nvs.h"

static const char *TAG = "link";

#define SSID_PREFIX   "MTPSync-"
// Cle commune a tous les Sticks flashes avec ce firmware : elle evite les
// connexions accidentelles, ce n'est pas un secret propre a chaque paire.
#define WIFI_PSK      "stick-mtp-sync-2026"
#define WIFI_CHANNEL  6
#define TCP_PORT      4242
#define AP_ADDR       "192.168.4.1"

#define NVS_NAMESPACE "cfg"
#define NVS_KEY_PEER  "peer"

#define BIT_GOT_IP    BIT0
#define BIT_STA_FAIL  BIT1

static char s_role;
static SemaphoreHandle_t s_mux;
static EventGroupHandle_t s_bits;
static int s_fd = -1;           // connexion utilisee par la synchronisation
static int s_next_fd = -1;      // nouvelle connexion en attente d'adoption
static uint32_t s_session;
static volatile bool s_lost;    // le Wi-Fi a signale la perte du pair : la connexion TCP est morte
static char s_status[24] = "arret";
static char s_peer_ssid[33];

static void set_status(const char *text)
{
    strlcpy(s_status, text, sizeof(s_status));
}

static void socket_setup(int fd)
{
    const int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
}

// Propose une nouvelle connexion ; elle remplace l'ancienne a la prochaine adoption.
static void offer_connection(int fd)
{
    socket_setup(fd);
    xSemaphoreTake(s_mux, portMAX_DELAY);
    if (s_next_fd >= 0) {
        close(s_next_fd);
    }
    s_next_fd = fd;
    xSemaphoreGive(s_mux);
}

static bool have_connection(void)
{
    xSemaphoreTake(s_mux, portMAX_DELAY);
    const bool yes = s_fd >= 0 || s_next_fd >= 0;
    xSemaphoreGive(s_mux);
    return yes;
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(s_bits, BIT_GOT_IP);
        xEventGroupSetBits(s_bits, BIT_STA_FAIL);
        s_lost = true;
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(s_bits, BIT_GOT_IP);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        ESP_LOGI(TAG, "une station a rejoint le point d'acces");
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STADISCONNECTED) {
        ESP_LOGI(TAG, "la station a quitte le point d'acces");
        s_lost = true;
    }
}

//--------------------------------------------------------------------+
// Role A : point d'acces + serveur TCP
//--------------------------------------------------------------------+

static void ap_task(void *arg)
{
    char ssid[33];
    snprintf(ssid, sizeof(ssid), SSID_PREFIX "%s", app_serial() + 6);

    esp_netif_create_default_wifi_ap();
    wifi_config_t cfg = { 0 };
    strlcpy((char *)cfg.ap.ssid, ssid, sizeof(cfg.ap.ssid));
    strlcpy((char *)cfg.ap.password, WIFI_PSK, sizeof(cfg.ap.password));
    cfg.ap.ssid_len = strlen(ssid);
    cfg.ap.channel = WIFI_CHANNEL;
    cfg.ap.authmode = WIFI_AUTH_WPA2_PSK;
    cfg.ap.max_connection = 2;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &cfg));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_LOGI(TAG, "point d'acces %s, canal %d", ssid, WIFI_CHANNEL);

    const int srv = socket(AF_INET, SOCK_STREAM, 0);
    const int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_port = htons(TCP_PORT), .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (srv < 0 || bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(srv, 1) != 0) {
        ESP_LOGE(TAG, "serveur TCP : errno %d", errno);
        set_status("erreur serveur");
        vTaskDelete(NULL);
    }
    for (;;) {
        if (!have_connection()) {
            set_status("attente du B");
        }
        const int fd = accept(srv, NULL, NULL);
        if (fd < 0) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        ESP_LOGI(TAG, "connexion TCP du Stick B");
        offer_connection(fd);
    }
}

//--------------------------------------------------------------------+
// Role B : station + client TCP
//--------------------------------------------------------------------+

static void peer_load(void)
{
    nvs_handle_t h;
    size_t len = sizeof(s_peer_ssid);
    s_peer_ssid[0] = 0;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_str(h, NVS_KEY_PEER, s_peer_ssid, &len) != ESP_OK) {
            s_peer_ssid[0] = 0;
        }
        nvs_close(h);
    }
}

static void peer_save(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, NVS_KEY_PEER, s_peer_ssid);
        nvs_commit(h);
        nvs_close(h);
    }
}

// Cherche le point d'acces "MTPSync-*" le plus fort.
static bool scan_for_peer(void)
{
    static wifi_ap_record_t recs[16];
    uint16_t count = sizeof(recs) / sizeof(recs[0]);
    if (esp_wifi_scan_start(NULL, true) != ESP_OK || esp_wifi_scan_get_ap_records(&count, recs) != ESP_OK) {
        return false;
    }
    int best = -1;
    for (int i = 0; i < count; i++) {
        if (strncmp((const char *)recs[i].ssid, SSID_PREFIX, strlen(SSID_PREFIX)) == 0 &&
            (best < 0 || recs[i].rssi > recs[best].rssi)) {
            best = i;
        }
    }
    if (best < 0) {
        return false;
    }
    strlcpy(s_peer_ssid, (const char *)recs[best].ssid, sizeof(s_peer_ssid));
    peer_save();
    ESP_LOGI(TAG, "appaire avec %s (%d dBm)", s_peer_ssid, recs[best].rssi);
    return true;
}

static int tcp_connect(void)
{
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_port = htons(TCP_PORT) };
    inet_pton(AF_INET, AP_ADDR, &addr.sin_addr);
    const struct timeval tv = { .tv_sec = 4 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void sta_task(void *arg)
{
    esp_netif_create_default_wifi_sta();
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_NONE);      // alimente par USB : pas d'economie d'energie, moins de latence
    peer_load();

    for (;;) {
        if (!(xEventGroupGetBits(s_bits) & BIT_GOT_IP)) {
            if (s_peer_ssid[0] == 0) {
                set_status("recherche du A");
                if (!scan_for_peer()) {
                    vTaskDelay(pdMS_TO_TICKS(2000));
                    continue;
                }
            }
            set_status("connexion Wi-Fi");
            wifi_config_t cfg = { 0 };
            strlcpy((char *)cfg.sta.ssid, s_peer_ssid, sizeof(cfg.sta.ssid));
            strlcpy((char *)cfg.sta.password, WIFI_PSK, sizeof(cfg.sta.password));
            cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
            cfg.sta.channel = WIFI_CHANNEL;
            esp_wifi_set_config(WIFI_IF_STA, &cfg);
            xEventGroupClearBits(s_bits, BIT_STA_FAIL);
            esp_wifi_connect();
            const EventBits_t bits = xEventGroupWaitBits(s_bits, BIT_GOT_IP | BIT_STA_FAIL, pdFALSE, pdFALSE,
                                                         pdMS_TO_TICKS(10000));
            if (!(bits & BIT_GOT_IP)) {
                esp_wifi_disconnect();
                vTaskDelay(pdMS_TO_TICKS(1000));
                continue;
            }
            ESP_LOGI(TAG, "Wi-Fi connecte a %s", s_peer_ssid);
        }
        if (!have_connection()) {
            set_status("connexion TCP");
            const int fd = tcp_connect();
            if (fd >= 0) {
                ESP_LOGI(TAG, "connexion TCP au Stick A");
                offer_connection(fd);
            } else {
                vTaskDelay(pdMS_TO_TICKS(1000));
            }
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
}

//--------------------------------------------------------------------+
// Interface
//--------------------------------------------------------------------+

esp_err_t link_start(char role)
{
    s_role = role;
    s_mux = xSemaphoreCreateMutex();
    s_bits = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    const wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL));
    xTaskCreate(role == 'A' ? ap_task : sta_task, "link", 4096, NULL, 5, NULL);
    return ESP_OK;
}

bool link_connected(uint32_t *session)
{
    xSemaphoreTake(s_mux, portMAX_DELAY);
    if (s_next_fd >= 0) {
        if (s_fd >= 0) {
            close(s_fd);
        }
        s_fd = s_next_fd;
        s_next_fd = -1;
        s_lost = false;
        s_session++;
        set_status("connecte");
    }
    const bool yes = s_fd >= 0;
    if (session) {
        *session = s_session;
    }
    xSemaphoreGive(s_mux);
    return yes;
}

void link_drop(void)
{
    xSemaphoreTake(s_mux, portMAX_DELAY);
    if (s_fd >= 0) {
        close(s_fd);
        s_fd = -1;
        set_status(s_role == 'A' ? "attente du B" : "deconnecte");
        ESP_LOGW(TAG, "connexion fermee");
    }
    xSemaphoreGive(s_mux);
}

int link_poll(bool want_write, int timeout_ms)
{
    const int fd = s_fd;
    if (fd < 0 || s_lost) {
        return -1;
    }
    fd_set rd, wr;
    FD_ZERO(&rd);
    FD_ZERO(&wr);
    FD_SET(fd, &rd);
    if (want_write) {
        FD_SET(fd, &wr);
    }
    struct timeval tv = { .tv_sec = timeout_ms / 1000, .tv_usec = (timeout_ms % 1000) * 1000 };
    const int n = select(fd + 1, &rd, want_write ? &wr : NULL, NULL, &tv);
    if (n < 0) {
        return -1;
    }
    return (FD_ISSET(fd, &rd) ? LINK_READABLE : 0) | (want_write && FD_ISSET(fd, &wr) ? LINK_WRITABLE : 0);
}

int link_read(void *buf, size_t max)
{
    const int n = recv(s_fd, buf, max, 0);
    if (n > 0) {
        return n;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        return 0;
    }
    return -1;      // 0 = fermeture par le pair
}

int link_write(const void *buf, size_t len)
{
    const int n = send(s_fd, buf, len, 0);
    if (n >= 0) {
        return n;
    }
    return (errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -1;
}

void link_status(char *buf, size_t len)
{
    strlcpy(buf, s_status, len);
}

void link_forget_peer(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_key(h, NVS_KEY_PEER);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGI(TAG, "appairage oublie");
}
