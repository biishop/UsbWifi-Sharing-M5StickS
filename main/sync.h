// Synchronisation des fichiers entre les deux Sticks, au-dessus de link.h.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include "objstore.h"

// Lance la tache : rapprochement base / stockage, puis liaison et echanges.
void sync_start(char role);

// Notifications des modifications locales (MTP, boutons). L'appelant tient
// objstore_lock(). Les chemins sont relatifs ("nom" ou "dossier/nom").
void sync_local_put(const char *rel, bool is_dir, uint32_t size, time_t mtime, uint32_t crc);
void sync_local_delete(const char *rel, bool is_dir);
// obj : l'objet deja renomme (taille et date a jour).
void sync_local_rename(const char *old_rel, const char *new_rel, const obj_t *obj);
// A appeler avant de supprimer, remplacer ou renommer un fichier : la
// synchronisation relache le fichier qu'elle est peut-etre en train d'envoyer.
void sync_local_touch(void);

// Bouton : redemande une comparaison complete des deux Sticks.
void sync_request_resync(void);
// Texte court pour la ligne "Lien" de l'ecran.
void sync_status(char *buf, size_t len);
