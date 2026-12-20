// Synchronisation des fichiers entre les deux Sticks.
//
// Chaque Stick garde une base (syncdb) : chemin -> version, taille, date, CRC,
// avec des marqueurs de suppression. Le protocole est symetrique :
//   - a chaque connexion, chacun annonce toutes ses entrees (ENTRY) : c'est la
//     comparaison de manifestes. Ensuite seules les modifications sont annoncees.
//   - celui qui recoit une entree plus recente que la sienne applique la
//     suppression ou la creation de dossier, ou demande le fichier (GET).
//   - un fichier recu est ecrit dans un temporaire, verifie (taille + CRC), puis
//     renomme : il n'est jamais visible a moitie.
// Version egale mais contenu different (ne devrait pas arriver) : le Stick A gagne.
//
// Une seule tache possede la liaison. Elle ne bloque jamais sur le reseau.
#include "sync.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>
#include "app.h"
#include "esp_littlefs.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "link.h"
#include "mtp_ops.h"
#include "storage.h"
#include "syncdb.h"
#include "usb_dev.h"

static const char *TAG = "sync";

#define PROTO_VERSION    1
#define FRAME_MAGIC      0x5953
#define CHUNK            4096
#define BUF_SIZE         (sizeof(frame_t) + CHUNK + 64)
#define TMP_PATH         STORAGE_ROOT "/" OBJ_TMP_PREFIX "sync.tmp"
#define FULL_MAX         (OBJ_REL_MAX + 16)
#define FREE_RESERVE     (16 * 1024)
#define PING_US          (2 * 1000000LL)
#define SILENCE_US       (10 * 1000000LL)
#define DB_SAVE_US       (3 * 1000000LL)

#define MTP_EVT_OBJECT_ADDED          0x4002
#define MTP_EVT_OBJECT_REMOVED        0x4003
#define MTP_EVT_OBJECT_INFO_CHANGED   0x4007
#define MTP_EVT_STORAGE_INFO_CHANGED  0x400C
#define MTP_STORAGE_ID                0x00010001u

enum {
    M_HELLO = 1,    // version du protocole, role, horloge
    M_ENTRY,        // sync_meta_t + chemin
    M_GET,          // chemin
    M_FILE_BEGIN,   // sync_meta_t + chemin
    M_FILE_DATA,
    M_FILE_END,
    M_FILE_ABORT,
    M_RESYNC,       // "annonce-moi tout a nouveau"
    M_PING,
};

typedef struct __attribute__((packed)) {
    uint16_t magic;
    uint8_t type;
    uint8_t rsvd;
    uint32_t len;
} frame_t;

typedef struct __attribute__((packed)) {
    uint8_t proto;
    uint8_t role;
    uint32_t clock;
} hello_t;

static struct {
    char role;
    bool connected;
    bool busy;              // des echanges restent a faire
    uint32_t session;
    uint8_t tx[BUF_SIZE];
    size_t tx_len, tx_off;
    uint8_t rx[BUF_SIZE];
    size_t rx_len;
    int64_t last_rx_us, last_tx_us, last_save_us;
    bool hello_pending, resync_pending, abort_pending;
    volatile bool resync_request;
    // Envoi d'un fichier (acces a snd_fd sous objstore_lock)
    int snd_fd;
    bool snd_begin_pending;
    uint32_t snd_left;
    sync_meta_t snd_meta;
    char snd_path[OBJ_REL_MAX + 1];
    // Reception d'un fichier
    bool get_sent;
    uint32_t get_version;
    int rcv_fd;
    bool rcv_bad, rcv_checked, rcv_ok;
    uint32_t rcv_got, rcv_crc;
    sync_meta_t rcv_meta;
    char rcv_path[OBJ_REL_MAX + 1];
} s = { .snd_fd = -1, .rcv_fd = -1 };

//--------------------------------------------------------------------+
// Aides
//--------------------------------------------------------------------+

static void full_path(const char *rel, char *buf, size_t len)
{
    snprintf(buf, len, STORAGE_ROOT "/%s", rel);
}

static const char *base_name(const char *rel)
{
    const char *slash = strrchr(rel, '/');
    return slash ? slash + 1 : rel;
}

// Chemin acceptable : "nom" ou "dossier/nom", chaque partie valide.
static bool rel_ok(const char *rel)
{
    char dir[OBJ_NAME_MAX];
    const char *slash = strchr(rel, '/');
    if (!slash) {
        return objstore_name_ok(rel);
    }
    const size_t n = (size_t)(slash - rel);
    if (n == 0 || n >= sizeof(dir)) {
        return false;
    }
    memcpy(dir, rel, n);
    dir[n] = 0;
    return objstore_name_ok(dir) && objstore_name_ok(slash + 1);
}

static void mtp_event(uint16_t code, uint32_t param)
{
    if (usb_dev_mounted()) {
        usb_dev_mtp_event(code, param);
    }
}

static void activity(const char *verb, const char *rel)
{
    char text[24];
    snprintf(text, sizeof(text), "%s %s", verb, base_name(rel));
    app_set_activity(text);
}

static uint64_t free_bytes(void)
{
    size_t total = 0, used = 0;
    esp_littlefs_info("storage", &total, &used);
    const size_t avail = total > used ? total - used : 0;
    return avail > FREE_RESERVE ? avail - FREE_RESERVE : 0;
}

static bool crc_file(const char *full, uint8_t *buf, size_t buflen, uint32_t *crc)
{
    const int fd = open(full, O_RDONLY);
    if (fd < 0) {
        return false;
    }
    uint32_t c = 0;
    int n;
    while ((n = read(fd, buf, buflen)) > 0) {
        c = esp_rom_crc32_le(c, buf, n);
    }
    close(fd);
    *crc = c;
    return n == 0;
}

static bool same_content(const sync_meta_t *a, const sync_meta_t *b)
{
    if (a->flags != b->flags) {
        return false;
    }
    return (a->flags & (SYNC_F_DIR | SYNC_F_DELETED)) || (a->size == b->size && a->crc == b->crc);
}

// La version distante remplace-t-elle la version locale ?
static bool remote_wins(const sync_meta_t *local, const sync_meta_t *remote)
{
    if (remote->version != local->version) {
        return remote->version > local->version;
    }
    return s.role == 'B' && !same_content(local, remote);
}

static void announce_all(void)
{
    for (int i = 0; i < SYNCDB_MAX; i++) {
        sync_entry_t *e = syncdb_at(i);
        if (e && e->meta.version) {
            e->announce = true;
        }
    }
}

//--------------------------------------------------------------------+
// Modifications locales (appelees sous objstore_lock)
//--------------------------------------------------------------------+

void sync_local_put(const char *rel, bool is_dir, uint32_t size, time_t mtime, uint32_t crc)
{
    syncdb_local_change(rel, is_dir ? SYNC_F_DIR : 0, size, mtime, crc);
}

void sync_local_delete(const char *rel, bool is_dir)
{
    syncdb_local_change(rel, SYNC_F_DELETED | (is_dir ? SYNC_F_DIR : 0), 0, time(NULL), 0);
}

void sync_local_rename(const char *old_rel, const char *new_rel, const obj_t *obj)
{
    const sync_entry_t *e = syncdb_get(old_rel);
    uint32_t crc = 0;
    if (!obj->is_dir) {
        if (e && e->meta.flags == 0 && e->meta.size == obj->size) {
            crc = e->meta.crc;
        } else {
            char full[FULL_MAX];
            uint8_t buf[256];
            full_path(new_rel, full, sizeof(full));
            crc_file(full, buf, sizeof(buf), &crc);
        }
    }
    sync_local_put(new_rel, obj->is_dir, obj->size, obj->mtime, crc);
    if (syncdb_get(old_rel)) {
        sync_local_delete(old_rel, obj->is_dir);
    }
}

void sync_local_touch(void)
{
    if (s.snd_fd >= 0) {
        close(s.snd_fd);
        s.snd_fd = -1;
        s.snd_begin_pending = false;
        s.abort_pending = true;
        // Le pair redemandera le fichier (ou recevra sa suppression).
        sync_entry_t *e = syncdb_get(s.snd_path);
        if (e) {
            e->announce = true;
        }
    }
}

void sync_request_resync(void)
{
    s.resync_request = true;
}

void sync_status(char *buf, size_t len)
{
    if (!s.connected) {
        link_status(buf, len);
    } else if (s.rcv_fd >= 0) {
        snprintf(buf, len, "recoit %s", base_name(s.rcv_path));
    } else if (s.snd_fd >= 0) {
        snprintf(buf, len, "envoie %s", base_name(s.snd_path));
    } else {
        strlcpy(buf, s.busy ? "synchro en cours" : "synchronise", len);
    }
}

//--------------------------------------------------------------------+
// Rapprochement de la base et du stockage au demarrage
//--------------------------------------------------------------------+

// Rattrape ce qui a change sans que la base le sache (coupure d'alimentation
// avant l'enregistrement, premier demarrage avec ce firmware).
static void reconcile(void)
{
    char rel[OBJ_REL_MAX + 1], full[FULL_MAX];
    int changed = 0;
    for (int it = 0;;) {
        objstore_lock();
        obj_t *o = objstore_next(&it);
        if (o && objstore_rel_path(o, rel, sizeof(rel))) {
            const sync_entry_t *e = syncdb_get(rel);
            const bool live = e && e->meta.version && !(e->meta.flags & SYNC_F_DELETED);
            if (o->is_dir) {
                if (!live || !(e->meta.flags & SYNC_F_DIR)) {
                    sync_local_put(rel, true, 0, o->mtime, 0);
                    changed++;
                }
            } else if (!live || (e->meta.flags & SYNC_F_DIR) || e->meta.size != o->size ||
                       e->meta.mtime != (int64_t)o->mtime) {
                uint32_t crc = 0;
                full_path(rel, full, sizeof(full));
                if (crc_file(full, s.tx, sizeof(s.tx), &crc)) {
                    sync_local_put(rel, false, o->size, o->mtime, crc);
                    changed++;
                }
            }
        }
        objstore_unlock();
        if (!o) {
            break;
        }
    }
    objstore_lock();
    for (int i = 0; i < SYNCDB_MAX; i++) {
        const sync_entry_t *e = syncdb_at(i);
        if (e && e->meta.version && !(e->meta.flags & SYNC_F_DELETED) && !objstore_find_rel(e->path)) {
            sync_local_delete(e->path, e->meta.flags & SYNC_F_DIR);
            changed++;
        }
    }
    objstore_unlock();
    ESP_LOGI(TAG, "rapprochement : %d changement(s), horloge %u", changed, (unsigned)syncdb_clock());
}

//--------------------------------------------------------------------+
// Application des changements distants (sous objstore_lock)
//--------------------------------------------------------------------+

// Relache le fichier en cours d'envoi s'il est (ou est dans) rel : LittleFS
// refuse de supprimer ou de remplacer un fichier ouvert.
static void release_if_sending(const char *rel)
{
    const size_t n = strlen(rel);
    if (s.snd_fd >= 0 && strncmp(s.snd_path, rel, n) == 0 && (s.snd_path[n] == 0 || s.snd_path[n] == '/')) {
        sync_local_touch();
    }
}

static void set_meta(const char *rel, const sync_meta_t *meta)
{
    sync_entry_t *e = syncdb_obtain(rel);
    if (e) {
        e->meta = *meta;
        if (e->wanted && e->want.version <= meta->version) {
            e->wanted = false;
        }
        syncdb_mark_dirty();
    }
}

static void apply_delete(const char *rel, const sync_meta_t *r)
{
    char full[FULL_MAX], child[OBJ_REL_MAX + 1];
    obj_t *o = objstore_find_rel(rel);
    bool gone = true;
    release_if_sending(rel);
    if (o && o->is_dir) {
        // Le contenu part avec le dossier, sauf ce qui a ete modifie ici depuis.
        int it = 0;
        obj_t *c;
        while ((c = objstore_next(&it)) != NULL) {
            if (c->parent != o->handle || !objstore_rel_path(c, child, sizeof(child))) {
                continue;
            }
            sync_entry_t *ce = syncdb_get(child);
            full_path(child, full, sizeof(full));
            if ((ce && ce->meta.version > r->version) || (unlink(full) != 0 && errno != ENOENT)) {
                gone = false;
                continue;
            }
            if (ce) {
                ce->meta.flags = SYNC_F_DELETED;
                ce->wanted = false;
            }
            mtp_event(MTP_EVT_OBJECT_REMOVED, c->handle);
            objstore_remove(c);
        }
        full_path(rel, full, sizeof(full));
        gone = gone && (rmdir(full) == 0 || errno == ENOENT);
    } else if (o) {
        full_path(rel, full, sizeof(full));
        gone = unlink(full) == 0 || errno == ENOENT;
    }
    if (!gone) {
        // Le dossier reste (contenu plus recent) : il redevient une modification locale.
        ESP_LOGW(TAG, "%s conserve malgre la suppression distante", rel);
        if (o->is_dir) {
            sync_local_put(rel, true, 0, o->mtime, 0);
        }
        return;
    }
    if (o) {
        ESP_LOGI(TAG, "supprime par le pair : %s", rel);
        activity("sync-", rel);
        mtp_event(MTP_EVT_OBJECT_REMOVED, o->handle);
        mtp_event(MTP_EVT_STORAGE_INFO_CHANGED, MTP_STORAGE_ID);
        objstore_remove(o);
    }
    set_meta(rel, r);
}

// Cree le dossier s'il manque. Renvoie son handle, 0 en cas d'echec.
static uint32_t make_dir(const char *name, int64_t mtime)
{
    char full[FULL_MAX];
    obj_t *o = objstore_find(0, name);
    if (o) {
        return o->is_dir ? o->handle : 0;
    }
    full_path(name, full, sizeof(full));
    if ((mkdir(full, 0775) != 0 && errno != EEXIST) || (o = objstore_add(0, 0, name, true)) == NULL) {
        ESP_LOGE(TAG, "creation du dossier %s echouee", name);
        return 0;
    }
    const struct utimbuf times = { .actime = mtime, .modtime = mtime };
    utime(full, &times);
    objstore_refresh(o);
    ESP_LOGI(TAG, "dossier cree par le pair : %s", name);
    mtp_event(MTP_EVT_OBJECT_ADDED, o->handle);
    return o->handle;
}

static void apply_mkdir(const char *rel, const sync_meta_t *r)
{
    if (strchr(rel, '/')) {
        return;     // un seul niveau de dossiers
    }
    if (make_dir(rel, r->mtime)) {
        set_meta(rel, r);
    } else {
        ESP_LOGW(TAG, "dossier %s ignore", rel);
    }
}

// Met en place le fichier recu dans le temporaire. Le temporaire disparait dans tous les cas.
static void apply_file(const char *rel, const sync_meta_t *r)
{
    char full[FULL_MAX], dir[OBJ_NAME_MAX];
    const sync_entry_t *l = syncdb_get(rel);
    const char *name = base_name(rel);
    uint32_t parent = 0;

    if (l && l->meta.version && !remote_wins(&l->meta, r)) {
        ESP_LOGW(TAG, "%s : modifie ici entre-temps, version recue abandonnee", rel);
        unlink(TMP_PATH);
        return;
    }
    if (name != rel) {
        const size_t n = (size_t)(name - rel - 1);
        memcpy(dir, rel, n);
        dir[n] = 0;
        const bool existed = objstore_find(0, dir) != NULL;
        parent = make_dir(dir, r->mtime);
        if (parent && !existed) {
            sync_local_put(dir, true, 0, r->mtime, 0);
        }
    }
    obj_t *o = (name == rel || parent) ? objstore_find(parent, name) : NULL;
    const bool existed = o != NULL;
    if ((name != rel && !parent) || (o && o->is_dir) || (!o && (o = objstore_add(0, parent, name, false)) == NULL)) {
        ESP_LOGE(TAG, "%s : impossible a mettre en place", rel);
        unlink(TMP_PATH);
        return;
    }
    const struct utimbuf times = { .actime = r->mtime, .modtime = r->mtime };
    utime(TMP_PATH, &times);
    release_if_sending(rel);
    full_path(rel, full, sizeof(full));
    if (rename(TMP_PATH, full) != 0) {
        ESP_LOGE(TAG, "%s : renommage final echoue (errno %d)", rel, errno);
        unlink(TMP_PATH);
        if (!existed) {
            objstore_remove(o);
        }
        return;
    }
    objstore_refresh(o);
    set_meta(rel, r);
    ESP_LOGI(TAG, "recu du pair : %s (%u octets)", rel, (unsigned)r->size);
    activity("sync", rel);
    mtp_event(existed ? MTP_EVT_OBJECT_INFO_CHANGED : MTP_EVT_OBJECT_ADDED, o->handle);
    mtp_event(MTP_EVT_STORAGE_INFO_CHANGED, MTP_STORAGE_ID);
}

//--------------------------------------------------------------------+
// Trames recues. Renvoyer false = "pas maintenant" : la trame est representee plus tard.
//--------------------------------------------------------------------+

static bool parse_meta_path(const uint8_t *p, size_t len, sync_meta_t *meta, char *path)
{
    if (len <= sizeof(*meta) || len - sizeof(*meta) > OBJ_REL_MAX) {
        return false;
    }
    memcpy(meta, p, sizeof(*meta));
    memcpy(path, p + sizeof(*meta), len - sizeof(*meta));
    path[len - sizeof(*meta)] = 0;
    return rel_ok(path);
}

static bool on_entry(const uint8_t *p, size_t len)
{
    sync_meta_t r;
    char rel[OBJ_REL_MAX + 1], full[FULL_MAX];
    if (!parse_meta_path(p, len, &r, rel) || r.version == 0) {
        ESP_LOGW(TAG, "entree invalide ignoree");
        return true;
    }
    objstore_lock();
    if (mtp_ops_reading()) {
        objstore_unlock();      // le PC lit un fichier : on ne touche a rien pendant ce temps
        return false;
    }
    syncdb_observe(r.version);
    sync_entry_t *l = syncdb_get(rel);
    static const sync_meta_t none = { .flags = SYNC_F_DELETED };
    const sync_meta_t *lm = l ? &l->meta : &none;
    if (remote_wins(lm, &r)) {
        if (r.flags & SYNC_F_DELETED) {
            apply_delete(rel, &r);
        } else if (r.flags & SYNC_F_DIR) {
            apply_mkdir(rel, &r);
        } else if (lm->flags == 0 && lm->size == r.size && lm->crc == r.crc) {
            // Meme contenu des deux cotes : on aligne seulement la version et la date.
            const struct utimbuf times = { .actime = r.mtime, .modtime = r.mtime };
            full_path(rel, full, sizeof(full));
            utime(full, &times);
            obj_t *o = objstore_find_rel(rel);
            if (o) {
                objstore_refresh(o);
            }
            set_meta(rel, &r);
        } else if ((l = syncdb_obtain(rel)) != NULL) {
            l->want = r;
            l->wanted = true;
        }
    }
    objstore_unlock();
    return true;
}

static void on_get(const uint8_t *p, size_t len)
{
    char rel[OBJ_REL_MAX + 1], full[FULL_MAX];
    struct stat st;
    if (len == 0 || len > OBJ_REL_MAX) {
        return;
    }
    memcpy(rel, p, len);
    rel[len] = 0;
    objstore_lock();
    if (s.snd_fd >= 0) {
        close(s.snd_fd);
        s.snd_fd = -1;
    }
    const sync_entry_t *e = rel_ok(rel) ? syncdb_get(rel) : NULL;
    if (e && e->meta.version && e->meta.flags == 0) {
        full_path(rel, full, sizeof(full));
        s.snd_fd = open(full, O_RDONLY);
        if (s.snd_fd >= 0 && (fstat(s.snd_fd, &st) != 0 || (uint32_t)st.st_size != e->meta.size)) {
            close(s.snd_fd);
            s.snd_fd = -1;
        }
    }
    if (s.snd_fd >= 0) {
        s.snd_meta = e->meta;
        s.snd_left = e->meta.size;
        strlcpy(s.snd_path, rel, sizeof(s.snd_path));
        s.snd_begin_pending = true;
        ESP_LOGI(TAG, "envoi au pair : %s (%u octets)", rel, (unsigned)e->meta.size);
    } else {
        ESP_LOGW(TAG, "%s demande par le pair mais indisponible", rel);
        s.snd_begin_pending = false;
        s.abort_pending = true;
    }
    objstore_unlock();
}

static void receive_reset(void)
{
    if (s.rcv_fd >= 0) {
        close(s.rcv_fd);
        s.rcv_fd = -1;
        unlink(TMP_PATH);
    }
    s.get_sent = false;
    s.rcv_checked = false;
}

// Le fichier demande n'arrivera pas : on y renonce, sauf si une version plus
// recente a ete annoncee depuis (elle sera redemandee).
static void give_up_wanted(void)
{
    objstore_lock();
    sync_entry_t *e = syncdb_get(s.rcv_path);
    if (e && e->wanted && e->want.version == s.get_version) {
        e->wanted = false;
    }
    objstore_unlock();
}

static void on_file_begin(const uint8_t *p, size_t len)
{
    char rel[OBJ_REL_MAX + 1];
    s.rcv_bad = !s.get_sent || !parse_meta_path(p, len, &s.rcv_meta, rel) || strcmp(rel, s.rcv_path) != 0;
    s.rcv_got = 0;
    s.rcv_crc = 0;
    s.rcv_checked = false;
    if (s.rcv_fd >= 0) {
        close(s.rcv_fd);
        s.rcv_fd = -1;
    }
    if (s.rcv_bad) {
        ESP_LOGW(TAG, "fichier inattendu, ignore");
        return;
    }
    s.rcv_fd = open(TMP_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0664);
    if (s.rcv_fd < 0) {
        ESP_LOGE(TAG, "creation du temporaire echouee (errno %d)", errno);
        s.rcv_bad = true;
    }
}

static void on_file_data(const uint8_t *p, size_t len)
{
    if (s.rcv_fd < 0 || s.rcv_bad) {
        return;
    }
    if (s.rcv_got + len > s.rcv_meta.size || write(s.rcv_fd, p, len) != (int)len) {
        ESP_LOGE(TAG, "ecriture de %s echouee (errno %d)", s.rcv_path, errno);
        s.rcv_bad = true;
        return;
    }
    s.rcv_crc = esp_rom_crc32_le(s.rcv_crc, p, len);
    s.rcv_got += len;
}

static bool on_file_end(void)
{
    if (!s.get_sent) {
        return true;
    }
    if (!s.rcv_checked) {
        s.rcv_ok = s.rcv_fd >= 0 && !s.rcv_bad;
        if (s.rcv_fd >= 0) {
            s.rcv_ok = close(s.rcv_fd) == 0 && s.rcv_ok;
            s.rcv_fd = -1;
        }
        if (s.rcv_ok && (s.rcv_got != s.rcv_meta.size || s.rcv_crc != s.rcv_meta.crc)) {
            ESP_LOGW(TAG, "%s : recu %u/%u octets, CRC %08X/%08X, abandonne", s.rcv_path, (unsigned)s.rcv_got,
                     (unsigned)s.rcv_meta.size, (unsigned)s.rcv_crc, (unsigned)s.rcv_meta.crc);
            s.rcv_ok = false;
        }
        s.rcv_checked = true;
    }
    if (s.rcv_ok) {
        objstore_lock();
        if (mtp_ops_reading()) {
            objstore_unlock();
            return false;       // on attend que le PC ait fini de lire
        }
        apply_file(s.rcv_path, &s.rcv_meta);
        objstore_unlock();
    } else {
        unlink(TMP_PATH);
        give_up_wanted();
    }
    s.get_sent = false;
    s.rcv_checked = false;
    return true;
}

static bool on_frame(uint8_t type, const uint8_t *p, size_t len)
{
    switch (type) {
    case M_HELLO: {
        hello_t h;
        if (len < sizeof(h)) {
            break;
        }
        memcpy(&h, p, sizeof(h));
        ESP_LOGI(TAG, "pair : Stick %c, protocole %u, horloge %u", h.role, h.proto, (unsigned)h.clock);
        if (h.proto != PROTO_VERSION || h.role == s.role) {
            ESP_LOGE(TAG, "pair incompatible (meme role ou autre version)");
            app_set_activity("pair incompatible");
            link_drop();
            break;
        }
        objstore_lock();
        syncdb_observe(h.clock);
        objstore_unlock();
        break;
    }
    case M_ENTRY:
        return on_entry(p, len);
    case M_GET:
        on_get(p, len);
        break;
    case M_FILE_BEGIN:
        on_file_begin(p, len);
        break;
    case M_FILE_DATA:
        on_file_data(p, len);
        break;
    case M_FILE_END:
        return on_file_end();
    case M_FILE_ABORT:
        if (s.get_sent) {
            ESP_LOGW(TAG, "%s : envoi abandonne par le pair", s.rcv_path);
            give_up_wanted();
        }
        receive_reset();
        break;
    case M_RESYNC:
        ESP_LOGI(TAG, "resynchronisation demandee par le pair");
        objstore_lock();
        announce_all();
        objstore_unlock();
        break;
    default:
        break;      // M_PING et types inconnus
    }
    return true;
}

// Traite les trames completes du tampon. false = erreur de protocole.
static bool process_rx(void)
{
    size_t off = 0;
    bool ok = true;
    while (s.rx_len - off >= sizeof(frame_t)) {
        frame_t f;
        memcpy(&f, s.rx + off, sizeof(f));
        if (f.magic != FRAME_MAGIC || f.len > BUF_SIZE - sizeof(f)) {
            ESP_LOGE(TAG, "trame invalide");
            ok = false;
            break;
        }
        if (s.rx_len - off < sizeof(f) + f.len) {
            break;
        }
        if (!on_frame(f.type, s.rx + off + sizeof(f), f.len)) {
            s.last_rx_us = esp_timer_get_time();    // trame en attente : le pair n'est pas muet
            break;
        }
        off += sizeof(f) + f.len;
    }
    if (off > 0) {
        memmove(s.rx, s.rx + off, s.rx_len - off);
        s.rx_len -= off;
    }
    return ok;
}

//--------------------------------------------------------------------+
// Trames a envoyer
//--------------------------------------------------------------------+

static uint8_t *tx_payload(void)
{
    return s.tx + sizeof(frame_t);
}

static void tx_frame(uint8_t type, size_t len)
{
    const frame_t f = { .magic = FRAME_MAGIC, .type = type, .len = len };
    memcpy(s.tx, &f, sizeof(f));
    s.tx_len = sizeof(f) + len;
    s.tx_off = 0;
}

static void tx_meta_path(uint8_t type, const sync_meta_t *meta, const char *path)
{
    const size_t n = strlen(path);
    memcpy(tx_payload(), meta, sizeof(*meta));
    memcpy(tx_payload() + sizeof(*meta), path, n);
    tx_frame(type, sizeof(*meta) + n);
}

// Prochain morceau du fichier en cours d'envoi. Sous objstore_lock.
static void tx_file_chunk(void)
{
    if (s.snd_begin_pending) {
        s.snd_begin_pending = false;
        tx_meta_path(M_FILE_BEGIN, &s.snd_meta, s.snd_path);
    } else if (s.snd_left == 0) {
        close(s.snd_fd);
        s.snd_fd = -1;
        tx_frame(M_FILE_END, 0);
    } else {
        const uint32_t n = s.snd_left < CHUNK ? s.snd_left : CHUNK;
        if (read(s.snd_fd, tx_payload(), n) != (int)n) {
            ESP_LOGE(TAG, "lecture de %s echouee", s.snd_path);
            close(s.snd_fd);
            s.snd_fd = -1;
            tx_frame(M_FILE_ABORT, 0);
        } else {
            s.snd_left -= n;
            tx_frame(M_FILE_DATA, n);
        }
    }
}

// Demande le prochain fichier attendu. Sous objstore_lock.
static bool tx_next_get(void)
{
    for (int i = 0; i < SYNCDB_MAX; i++) {
        sync_entry_t *e = syncdb_at(i);
        if (!e || !e->wanted) {
            continue;
        }
        const uint64_t avail = free_bytes() + (e->meta.flags == 0 ? e->meta.size : 0);
        if (e->want.size > avail) {
            ESP_LOGW(TAG, "%s refuse : %u octets pour %u libres", e->path, (unsigned)e->want.size, (unsigned)avail);
            app_set_activity("refus: plein");
            e->wanted = false;
            continue;
        }
        const size_t n = strlen(e->path);
        strlcpy(s.rcv_path, e->path, sizeof(s.rcv_path));
        s.get_version = e->want.version;
        s.get_sent = true;
        memcpy(tx_payload(), e->path, n);
        tx_frame(M_GET, n);
        return true;
    }
    return false;
}

// Annonce une entree : d'abord les suppressions (elles liberent de la place
// chez le pair), puis les dossiers, puis les fichiers. Sous objstore_lock.
static bool tx_next_announce(void)
{
    static const uint8_t order[] = { SYNC_F_DELETED, SYNC_F_DIR, 0 };
    for (size_t pass = 0; pass < sizeof(order); pass++) {
        for (int i = 0; i < SYNCDB_MAX; i++) {
            sync_entry_t *e = syncdb_at(i);
            if (!e || !e->announce) {
                continue;
            }
            const uint8_t kind = (e->meta.flags & SYNC_F_DELETED) ? SYNC_F_DELETED : (e->meta.flags & SYNC_F_DIR);
            if (kind == order[pass]) {
                e->announce = false;
                tx_meta_path(M_ENTRY, &e->meta, e->path);
                return true;
            }
        }
    }
    return false;
}

static void fill_tx(int64_t now)
{
    if (s.hello_pending) {
        s.hello_pending = false;
        objstore_lock();
        const hello_t h = { .proto = PROTO_VERSION, .role = (uint8_t)s.role, .clock = syncdb_clock() };
        objstore_unlock();
        memcpy(tx_payload(), &h, sizeof(h));
        tx_frame(M_HELLO, sizeof(h));
        return;
    }
    objstore_lock();
    bool idle = false;
    if (s.abort_pending) {
        s.abort_pending = false;
        tx_frame(M_FILE_ABORT, 0);
    } else if (s.snd_fd >= 0) {
        tx_file_chunk();
    } else if (s.resync_pending) {
        s.resync_pending = false;
        tx_frame(M_RESYNC, 0);
    } else if (!s.get_sent && tx_next_get()) {
        // GET parti
    } else if (!tx_next_announce()) {
        idle = true;
        if (now - s.last_tx_us >= PING_US) {
            tx_frame(M_PING, 0);
        }
    }
    s.busy = !idle || s.get_sent;
    objstore_unlock();
}

//--------------------------------------------------------------------+
// Tache
//--------------------------------------------------------------------+

static void session_reset(void)
{
    objstore_lock();
    if (s.snd_fd >= 0) {
        close(s.snd_fd);
        s.snd_fd = -1;
    }
    s.snd_begin_pending = false;
    s.abort_pending = false;
    for (int i = 0; i < SYNCDB_MAX; i++) {
        sync_entry_t *e = syncdb_at(i);
        if (e) {
            e->wanted = false;
        }
    }
    objstore_unlock();
    receive_reset();
    s.rx_len = 0;
    s.tx_len = 0;
    s.resync_pending = false;
}

static void save_db(int64_t now)
{
    if (now - s.last_save_us < DB_SAVE_US || s.rcv_fd >= 0 || s.snd_fd >= 0) {
        return;
    }
    s.last_save_us = now;
    size_t len = 0;
    objstore_lock();
    uint8_t *image = syncdb_snapshot(&len);
    objstore_unlock();
    if (image) {
        syncdb_write_snapshot(image, len);
        free(image);
    }
}

static void lost(const char *why)
{
    ESP_LOGW(TAG, "liaison perdue : %s", why);
    link_drop();
    session_reset();
    s.connected = false;
}

static void sync_task(void *arg)
{
    objstore_lock();
    syncdb_init();
    objstore_unlock();
    reconcile();
    link_start(s.role);

    for (;;) {
        int64_t now = esp_timer_get_time();
        save_db(now);

        uint32_t session = 0;
        if (!link_connected(&session)) {
            if (s.connected) {
                session_reset();
                s.connected = false;
            }
            s.resync_request = false;
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        if (!s.connected || session != s.session) {
            ESP_LOGI(TAG, "nouvelle session %u : echange des manifestes", (unsigned)session);
            session_reset();
            s.session = session;
            s.connected = true;
            s.busy = true;
            s.hello_pending = true;
            s.last_rx_us = s.last_tx_us = now;
            objstore_lock();
            announce_all();
            objstore_unlock();
        }
        if (s.resync_request) {
            s.resync_request = false;
            ESP_LOGI(TAG, "resynchronisation demandee");
            s.resync_pending = true;
            objstore_lock();
            announce_all();
            objstore_unlock();
        }

        // Une trame retenue (le PC lisait un fichier) est representee ici.
        if (s.rx_len >= sizeof(frame_t) && !process_rx()) {
            lost("trame invalide");
            continue;
        }
        if (s.tx_len == 0) {
            fill_tx(now);
        }
        const bool room = s.rx_len < sizeof(s.rx);
        const int ev = link_poll(s.tx_len > 0, s.tx_len > 0 ? 100 : 50);
        if (ev < 0) {
            lost("connexion fermee");
            continue;
        }
        now = esp_timer_get_time();
        if ((ev & LINK_READABLE) && room) {
            const int n = link_read(s.rx + s.rx_len, sizeof(s.rx) - s.rx_len);
            if (n < 0) {
                lost("fermee par le pair");
                continue;
            }
            if (n > 0) {
                s.rx_len += n;
                s.last_rx_us = now;
            }
        } else if (ev & LINK_READABLE) {
            vTaskDelay(pdMS_TO_TICKS(20));      // tampon plein de trames retenues : on patiente
        }
        if ((ev & LINK_WRITABLE) && s.tx_len > 0) {
            const int n = link_write(s.tx + s.tx_off, s.tx_len - s.tx_off);
            if (n < 0) {
                lost("ecriture impossible");
                continue;
            }
            s.tx_off += n;
            if (s.tx_off >= s.tx_len) {
                s.tx_len = 0;
                s.last_tx_us = now;
            }
        }
        if (now - s.last_rx_us > SILENCE_US) {
            lost("pair muet");
        }
    }
}

void sync_start(char role)
{
    s.role = role;
    xTaskCreate(sync_task, "sync", 8192, NULL, 4, NULL);
}
