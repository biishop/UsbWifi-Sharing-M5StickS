// Stockage partage : partition LittleFS "storage" montee sur /fs.
#pragma once
#include <stddef.h>
#include "esp_err.h"

#define STORAGE_ROOT "/fs"

esp_err_t storage_init(void);

// Taille totale et occupee en octets, nombre de fichiers (racine + un niveau de dossiers).
// Valeurs mises en cache ; chaque pointeur peut etre NULL.
esp_err_t storage_stats(size_t *total, size_t *used, int *files);

// Signale que le contenu a change : les statistiques seront recalculees.
void storage_mark_dirty(void);
