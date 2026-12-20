// Base de synchronisation : pour chaque chemin ("nom" ou "dossier/nom"), l'etat
// connu du fichier et son numero de version. Les fichiers supprimes y restent
// sous forme de marqueurs de suppression.
//
// "Le dernier ecrit gagne" sans horloge fiable : chaque modification locale
// recoit un numero de version superieur a tous ceux deja vus sur les deux
// Sticks (horloge de Lamport). La version la plus haute l'emporte.
//
// Toutes les fonctions supposent que l'appelant tient objstore_lock().
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SYNCDB_MAX      448
#define SYNC_F_DIR      0x01
#define SYNC_F_DELETED  0x02

// Aussi le format echange sur la liaison et enregistre dans le fichier.
typedef struct __attribute__((packed)) {
    uint32_t version;       // 0 = jamais vu localement
    uint32_t size;
    uint32_t crc;           // CRC32 du contenu (0 pour un dossier)
    int64_t mtime;
    uint8_t flags;
} sync_meta_t;

typedef struct {
    char *path;             // NULL = entree libre
    sync_meta_t meta;       // etat local
    sync_meta_t want;       // etat annonce par le pair, a telecharger
    bool wanted;
    bool announce;          // a annoncer au pair
} sync_entry_t;

// Charge la base depuis le stockage (base vide si absente ou illisible).
void syncdb_init(void);
sync_entry_t *syncdb_get(const char *path);
// Cree l'entree si besoin. NULL si la base est pleine.
sync_entry_t *syncdb_obtain(const char *path);
// Entree d'indice i (0..SYNCDB_MAX-1), ou NULL si libre.
sync_entry_t *syncdb_at(int i);
// Modification locale : nouvelle version, a annoncer au pair.
void syncdb_local_change(const char *path, uint8_t flags, uint32_t size, int64_t mtime, uint32_t crc);
// Tient l'horloge a jour avec une version vue chez le pair.
void syncdb_observe(uint32_t version);
uint32_t syncdb_clock(void);
void syncdb_mark_dirty(void);
// Prepare l'enregistrement : renvoie une image a ecrire (a liberer par free), NULL si rien a faire.
uint8_t *syncdb_snapshot(size_t *len);
// Ecrit l'image de facon atomique. Sans le verrou : l'ecriture en flash est lente.
bool syncdb_write_snapshot(const uint8_t *image, size_t len);
