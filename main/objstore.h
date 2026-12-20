// Table des objets du stockage partage : correspondance entre les handles MTP
// et les fichiers LittleFS (racine + un niveau de sous-dossiers).
//
// Toutes les fonctions sauf objstore_init / lock / unlock supposent que
// l'appelant tient le verrou (objstore_lock).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#define OBJ_MAX        256
#define OBJ_NAME_MAX   96            // octets UTF-8, zero final compris
#define OBJ_TMP_PREFIX ".~"          // fichiers temporaires, jamais listes
#define OBJ_DB_NAME    ".syncdb"     // base de synchronisation, jamais listee
#define OBJ_REL_MAX    (2 * OBJ_NAME_MAX)   // chemin relatif "nom" ou "dossier/nom"

typedef struct {
    uint32_t handle;                 // 0 = entree libre
    uint32_t parent;                 // 0 = racine
    bool is_dir;
    uint32_t size;
    time_t mtime;
    char name[OBJ_NAME_MAX];
} obj_t;

// Supprime les temporaires restes d'un transfert interrompu, puis indexe le stockage.
void objstore_init(void);
void objstore_lock(void);
void objstore_unlock(void);

obj_t *objstore_get(uint32_t handle);
obj_t *objstore_find(uint32_t parent, const char *name);
// Parcourt la table : renvoie l'objet suivant apres *iter (a initialiser a 0), ou NULL.
obj_t *objstore_next(int *iter);
// Nouveau handle jamais utilise depuis le demarrage.
uint32_t objstore_new_handle(void);
// Ajoute une entree (handle = 0 : en attribue un). NULL si la table est pleine.
obj_t *objstore_add(uint32_t handle, uint32_t parent, const char *name, bool is_dir);
void objstore_remove(obj_t *obj);
// Chemin complet dans le VFS. false si le tampon est trop petit.
bool objstore_path(const obj_t *obj, char *buf, size_t len);
bool objstore_child_path(uint32_t parent, const char *name, char *buf, size_t len);
// Chemin relatif a la racine du stockage ("nom" ou "dossier/nom"), cle de la synchronisation.
bool objstore_rel_path(const obj_t *obj, char *buf, size_t len);
// Objet designe par un chemin relatif, ou NULL.
obj_t *objstore_find_rel(const char *rel);
// Relit taille et date depuis le systeme de fichiers.
void objstore_refresh(obj_t *obj);
// Nom acceptable : non vide, pas de separateur, pas de prefixe temporaire, pas trop long.
bool objstore_name_ok(const char *name);
