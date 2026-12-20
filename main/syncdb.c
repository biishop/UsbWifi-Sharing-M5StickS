#include "syncdb.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "objstore.h"
#include "storage.h"

static const char *TAG = "syncdb";

#define DB_PATH   STORAGE_ROOT "/" OBJ_DB_NAME
#define DB_TMP    STORAGE_ROOT "/" OBJ_TMP_PREFIX "syncdb.tmp"
#define DB_MAGIC  0x31424453u      // "SDB1"

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t count;
    uint32_t clock;
    uint32_t crc;           // CRC32 de tout ce qui suit l'en-tete
} db_header_t;

static sync_entry_t s_e[SYNCDB_MAX];
static uint32_t s_clock;
static bool s_dirty;

sync_entry_t *syncdb_at(int i)
{
    return (i >= 0 && i < SYNCDB_MAX && s_e[i].path) ? &s_e[i] : NULL;
}

sync_entry_t *syncdb_get(const char *path)
{
    for (int i = 0; i < SYNCDB_MAX; i++) {
        if (s_e[i].path && strcmp(s_e[i].path, path) == 0) {
            return &s_e[i];
        }
    }
    return NULL;
}

// Libere le plus ancien marqueur de suppression pour faire de la place.
static sync_entry_t *evict_tombstone(void)
{
    sync_entry_t *old = NULL;
    for (int i = 0; i < SYNCDB_MAX; i++) {
        sync_entry_t *e = &s_e[i];
        if (e->path && (e->meta.flags & SYNC_F_DELETED) && !e->wanted && !e->announce &&
            (!old || e->meta.version < old->meta.version)) {
            old = e;
        }
    }
    if (old) {
        free(old->path);
        memset(old, 0, sizeof(*old));
    }
    return old;
}

sync_entry_t *syncdb_obtain(const char *path)
{
    sync_entry_t *e = syncdb_get(path);
    if (e) {
        return e;
    }
    for (int i = 0; i < SYNCDB_MAX && !e; i++) {
        if (!s_e[i].path) {
            e = &s_e[i];
        }
    }
    if (!e) {
        e = evict_tombstone();
    }
    if (!e || (e->path = strdup(path)) == NULL) {
        ESP_LOGE(TAG, "base pleine, %s ignore", path);
        return NULL;
    }
    memset(&e->meta, 0, sizeof(e->meta));
    e->meta.flags = SYNC_F_DELETED;     // version 0 : n'existe pas encore
    e->wanted = false;
    e->announce = false;
    return e;
}

void syncdb_local_change(const char *path, uint8_t flags, uint32_t size, int64_t mtime, uint32_t crc)
{
    sync_entry_t *e = syncdb_obtain(path);
    if (!e) {
        return;
    }
    e->meta = (sync_meta_t) { .version = ++s_clock, .size = size, .crc = crc, .mtime = mtime, .flags = flags };
    e->announce = true;
    s_dirty = true;
}

void syncdb_observe(uint32_t version)
{
    if (version > s_clock) {
        s_clock = version;
        s_dirty = true;
    }
}

uint32_t syncdb_clock(void)
{
    return s_clock;
}

void syncdb_mark_dirty(void)
{
    s_dirty = true;
}

uint8_t *syncdb_snapshot(size_t *len)
{
    if (!s_dirty) {
        return NULL;
    }
    size_t total = sizeof(db_header_t);
    uint32_t count = 0;
    for (int i = 0; i < SYNCDB_MAX; i++) {
        if (s_e[i].path && s_e[i].meta.version) {
            total += sizeof(sync_meta_t) + 1 + strlen(s_e[i].path);
            count++;
        }
    }
    uint8_t *image = malloc(total);
    if (!image) {
        ESP_LOGE(TAG, "memoire insuffisante pour enregistrer la base");
        return NULL;
    }
    uint8_t *p = image + sizeof(db_header_t);
    for (int i = 0; i < SYNCDB_MAX; i++) {
        if (s_e[i].path && s_e[i].meta.version) {
            const size_t n = strlen(s_e[i].path);
            memcpy(p, &s_e[i].meta, sizeof(sync_meta_t));
            p += sizeof(sync_meta_t);
            *p++ = (uint8_t)n;
            memcpy(p, s_e[i].path, n);
            p += n;
        }
    }
    const db_header_t hdr = {
        .magic = DB_MAGIC, .count = count, .clock = s_clock,
        .crc = esp_rom_crc32_le(0, image + sizeof(hdr), total - sizeof(hdr)),
    };
    memcpy(image, &hdr, sizeof(hdr));
    s_dirty = false;
    *len = total;
    return image;
}

bool syncdb_write_snapshot(const uint8_t *image, size_t len)
{
    const int fd = open(DB_TMP, O_WRONLY | O_CREAT | O_TRUNC, 0664);
    bool ok = fd >= 0 && write(fd, image, len) == (int)len;
    if (fd >= 0) {
        ok = close(fd) == 0 && ok;
    }
    ok = ok && rename(DB_TMP, DB_PATH) == 0;
    if (!ok) {
        ESP_LOGE(TAG, "enregistrement de la base echoue");
        unlink(DB_TMP);
        s_dirty = true;
    }
    return ok;
}

void syncdb_init(void)
{
    struct stat st;
    db_header_t hdr;
    uint8_t *image = NULL;
    const int fd = open(DB_PATH, O_RDONLY);
    bool ok = fd >= 0 && fstat(fd, &st) == 0 && st.st_size >= (off_t)sizeof(hdr) && st.st_size < 256 * 1024 &&
              (image = malloc(st.st_size)) != NULL && read(fd, image, st.st_size) == st.st_size;
    if (fd >= 0) {
        close(fd);
    }
    if (ok) {
        memcpy(&hdr, image, sizeof(hdr));
        ok = hdr.magic == DB_MAGIC &&
             hdr.crc == esp_rom_crc32_le(0, image + sizeof(hdr), st.st_size - sizeof(hdr));
    }
    if (ok) {
        const uint8_t *p = image + sizeof(hdr), *end = image + st.st_size;
        s_clock = hdr.clock;
        for (uint32_t i = 0; i < hdr.count && p + sizeof(sync_meta_t) + 1 <= end; i++) {
            sync_meta_t meta;
            char path[OBJ_REL_MAX + 1];
            memcpy(&meta, p, sizeof(meta));
            p += sizeof(meta);
            const size_t n = *p++;
            if (p + n > end || n >= sizeof(path)) {
                break;
            }
            memcpy(path, p, n);
            path[n] = 0;
            p += n;
            sync_entry_t *e = syncdb_obtain(path);
            if (e) {
                e->meta = meta;
                syncdb_observe(meta.version);
            }
        }
        ESP_LOGI(TAG, "base chargee : %u entree(s), horloge %u", (unsigned)hdr.count, (unsigned)s_clock);
        s_dirty = false;
    } else {
        ESP_LOGW(TAG, "pas de base valide : tout le stockage sera considere comme nouveau");
        s_dirty = true;
    }
    free(image);
}
