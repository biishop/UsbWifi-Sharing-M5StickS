// Acceleration des ecritures LittleFS par pre-effacement.
//
// La flash doit effacer un bloc de 4 ko (environ 40 ms) avant de l'ecrire :
// c'est ce qui limite l'ecriture a une centaine de ko/s. Ici :
//  - une tache de fond efface, pendant les temps morts, les blocs que LittleFS
//    n'utilise pas ;
//  - quand LittleFS demande ensuite l'effacement d'un bloc deja vierge, on le saute.
//
// Les fonctions d'acces a la flash du composant esp_littlefs sont interceptees
// a l'edition de liens (--wrap, voir CMakeLists.txt) : le composant n'est pas modifie.
//
// Surete : on n'efface que des blocs absents du parcours complet du systeme de
// fichiers (lfs_fs_traverse, qui inclut les fichiers ouverts en ecriture), sous
// le verrou d'esp_littlefs. Un bloc libre ne porte aucune donnee validee, donc
// une coupure d'alimentation pendant le pre-effacement ne peut rien corrompre.
// Aucun effacement supplementaire n'est fait : chaque bloc aurait ete efface de
// toute facon avant sa reutilisation.
#include "fs_preerase.h"
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "storage.h"
#include "littlefs_api.h"       // en-tete prive d'esp_littlefs : esp_littlefs_t (version epinglee)

static const char *TAG = "preerase";

#define MAX_BLOCKS    2048
#define BLOCK_SIZE    4096
#define IDLE_US       (1500 * 1000)     // silence exige avant de travailler en fond

int __real_littlefs_esp_part_read(const struct lfs_config *c, lfs_block_t block, lfs_off_t off, void *buffer, lfs_size_t size);
int __real_littlefs_esp_part_write(const struct lfs_config *c, lfs_block_t block, lfs_off_t off, const void *buffer, lfs_size_t size);
int __real_littlefs_esp_part_erase(const struct lfs_config *c, lfs_block_t block);

// Les deux tableaux de bits ne sont touches que sous le verrou d'esp_littlefs.
static uint8_t s_blank[MAX_BLOCKS / 8];     // blocs connus comme vierges (tout a 0xFF)
static uint8_t s_used[MAX_BLOCKS / 8];      // blocs references par le systeme de fichiers
static const struct lfs_config *volatile s_cfg;
static volatile uint32_t s_generation;      // change a chaque ecriture : la carte s_used est a refaire
static volatile int64_t s_last_io_us;
static volatile bool s_idle;
static uint32_t s_skipped, s_preerased;
static uint8_t s_buf[BLOCK_SIZE];

static inline bool bit_get(const uint8_t *map, lfs_block_t b)
{
    return (map[b >> 3] >> (b & 7)) & 1;
}

static inline void bit_set(uint8_t *map, lfs_block_t b, bool v)
{
    if (v) {
        map[b >> 3] |= (uint8_t)(1u << (b & 7));
    } else {
        map[b >> 3] &= (uint8_t)~(1u << (b & 7));
    }
}

int __wrap_littlefs_esp_part_read(const struct lfs_config *c, lfs_block_t block, lfs_off_t off, void *buffer, lfs_size_t size)
{
    s_cfg = c;
    s_last_io_us = esp_timer_get_time();    // une lecture en cours repousse aussi le travail de fond
    return __real_littlefs_esp_part_read(c, block, off, buffer, size);
}

int __wrap_littlefs_esp_part_write(const struct lfs_config *c, lfs_block_t block, lfs_off_t off, const void *buffer, lfs_size_t size)
{
    s_cfg = c;
    if (block < MAX_BLOCKS) {
        bit_set(s_blank, block, false);
    }
    s_generation++;
    s_last_io_us = esp_timer_get_time();
    storage_mark_dirty();
    return __real_littlefs_esp_part_write(c, block, off, buffer, size);
}

int __wrap_littlefs_esp_part_erase(const struct lfs_config *c, lfs_block_t block)
{
    s_cfg = c;
    s_last_io_us = esp_timer_get_time();
    if (block < MAX_BLOCKS && bit_get(s_blank, block)) {
        s_skipped++;
        return 0;       // deja vierge : rien a faire
    }
    const int rc = __real_littlefs_esp_part_erase(c, block);
    if (rc == 0 && block < MAX_BLOCKS) {
        bit_set(s_blank, block, true);
    }
    return rc;
}

static int mark_used(void *data, lfs_block_t block)
{
    (void)data;
    if (block < MAX_BLOCKS) {
        bit_set(s_used, block, true);
    }
    return 0;
}

static bool buffer_is_blank(void)
{
    const uint32_t *w = (const uint32_t *)s_buf;
    for (size_t i = 0; i < BLOCK_SIZE / 4; i++) {
        if (w[i] != 0xFFFFFFFFu) {
            return false;
        }
    }
    return true;
}

static void preerase_task(void *arg)
{
    uint32_t map_generation = UINT32_MAX;
    lfs_block_t cursor = 0;
    uint32_t round_erased = 0;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(s_idle ? 200 : 2));
        const struct lfs_config *c = s_cfg;
        if (!c || c->block_size != BLOCK_SIZE) {
            s_idle = true;
            continue;
        }
        if (esp_timer_get_time() - s_last_io_us < IDLE_US) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        esp_littlefs_t *efs = c->context;
        if (!efs || !efs->fs || !efs->lock) {
            continue;
        }
        xSemaphoreTake(efs->lock, portMAX_DELAY);
        // Le nombre de blocs vient du systeme de fichiers monte (la configuration peut le laisser a 0).
        const lfs_block_t block_count = efs->fs->block_count;
        if (block_count == 0 || block_count > MAX_BLOCKS) {
            xSemaphoreGive(efs->lock);
            s_idle = true;
            continue;
        }
        if (map_generation != s_generation) {
            const uint32_t gen = s_generation;
            memset(s_used, 0, sizeof(s_used));
            if (lfs_fs_traverse(efs->fs, mark_used, NULL) != 0) {
                xSemaphoreGive(efs->lock);
                ESP_LOGW(TAG, "parcours du systeme de fichiers echoue");
                vTaskDelay(pdMS_TO_TICKS(1000));
                continue;
            }
            map_generation = gen;
            cursor = 0;
            s_idle = false;
        }
        while (cursor < block_count && (bit_get(s_used, cursor) || bit_get(s_blank, cursor))) {
            cursor++;
        }
        if (cursor < block_count) {
            const lfs_block_t b = cursor++;
            // Lire avant d'effacer : un bloc deja vierge (flash neuve, redemarrage) n'est pas use pour rien.
            if (__real_littlefs_esp_part_read(c, b, 0, s_buf, BLOCK_SIZE) == 0) {
                if (buffer_is_blank()) {
                    bit_set(s_blank, b, true);
                } else if (__real_littlefs_esp_part_erase(c, b) == 0) {
                    bit_set(s_blank, b, true);
                    s_preerased++;
                    round_erased++;
                }
            }
        } else if (!s_idle) {
            s_idle = true;
            ESP_LOGI(TAG, "blocs libres vierges (%u effaces en fond cette fois, %u au total, %u effacements evites)",
                     (unsigned)round_erased, (unsigned)s_preerased, (unsigned)s_skipped);
            round_erased = 0;
        }
        xSemaphoreGive(efs->lock);
    }
}

void fs_preerase_start(void)
{
    s_last_io_us = esp_timer_get_time();
    xTaskCreate(preerase_task, "preerase", 4096, NULL, 1, NULL);
}

bool fs_preerase_idle(void)
{
    return s_idle;
}
