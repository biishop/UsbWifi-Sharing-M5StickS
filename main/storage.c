#include "storage.h"
#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include "esp_littlefs.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "fs_preerase.h"

static const char *TAG = "storage";
#define PARTITION_LABEL "storage"

esp_err_t storage_init(void)
{
    const esp_vfs_littlefs_conf_t conf = {
        .base_path = STORAGE_ROOT,
        .partition_label = PARTITION_LABEL,
        .format_if_mount_failed = true,   // premier demarrage : partition vierge
    };
    esp_err_t err = esp_vfs_littlefs_register(&conf);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "montage LittleFS echoue : %s", esp_err_to_name(err));
        return err;
    }
    size_t total = 0, used = 0;
    int files = 0;
    storage_stats(&total, &used, &files);
    fs_preerase_start();
    ESP_LOGI(TAG, "LittleFS monte : %u ko, %u ko occupes, %d fichier(s)",
             (unsigned)(total / 1024), (unsigned)(used / 1024), files);
    return ESP_OK;
}

static int count_files(const char *path, int depth)
{
    DIR *dir = opendir(path);
    if (!dir) {
        return 0;
    }
    int n = 0;
    struct dirent *e;
    while ((e = readdir(dir)) != NULL) {
        if (e->d_type == DT_DIR) {
            if (depth < 1) {
                char sub[300];
                snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name);
                n += count_files(sub, depth + 1);
            }
        } else if (strncmp(e->d_name, ".~", 2) != 0 && strcmp(e->d_name, ".syncdb") != 0) {    // ni temporaires ni base de synchro
            n++;
        }
    }
    closedir(dir);
    return n;
}

// Le calcul parcourt tout le systeme de fichiers : il est mis en cache et refait
// seulement apres une ecriture (signalee par fs_preerase.c), au plus une fois par seconde.
// Sans cela, l'affichage empecherait le stockage d'etre jamais au repos.
static volatile bool s_dirty = true;
static int64_t s_computed_us;
static size_t s_total, s_used;
static int s_files;

void storage_mark_dirty(void)
{
    s_dirty = true;
}

esp_err_t storage_stats(size_t *total, size_t *used, int *files)
{
    const int64_t now = esp_timer_get_time();
    if (s_dirty && (s_computed_us == 0 || now - s_computed_us >= 1000000)) {
        s_dirty = false;
        s_computed_us = now;
        esp_littlefs_info(PARTITION_LABEL, &s_total, &s_used);
        s_files = count_files(STORAGE_ROOT, 0);
    }
    if (total) {
        *total = s_total;
    }
    if (used) {
        *used = s_used;
    }
    if (files) {
        *files = s_files;
    }
    return ESP_OK;
}
