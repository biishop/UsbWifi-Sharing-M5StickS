// Operations MTP au-dessus de LittleFS. Les callbacks tud_mtp_* sont appeles
// par la tache USB ; ils prennent le verrou de la table des objets.
//
// Regle : une operation dont le PC envoie des donnees (SendObjectInfo,
// SendObject, SetObjectPropValue) recoit toujours ces donnees, meme en cas
// d'erreur, et ne repond qu'ensuite. Repondre avant laisserait le pilote
// prendre les donnees pour une commande.
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#include <utime.h>
#include "app.h"
#include "esp_littlefs.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "mtp_ops.h"
#include "objstore.h"
#include "storage.h"
#include "sync.h"
#include "tusb.h"

static const char *TAG = "mtp";

// Trace de chaque commande MTP sur l'UART (mettre a 0 pour les mesures de debit).
#define MTP_TRACE_ENABLED 1
#if MTP_TRACE_ENABLED
#define MTP_TRACE(fmt, ...) ESP_LOGI(TAG, fmt, ##__VA_ARGS__)
#else
#define MTP_TRACE(fmt, ...) do { } while (0)
#endif

#define STORAGE_ID        0x00010001u
#define HDR_LEN           ((uint32_t)sizeof(mtp_container_header_t))
#define TMP_PATH          STORAGE_ROOT "/" OBJ_TMP_PREFIX "mtp.tmp"
#define FREE_RESERVE      (16 * 1024)      // marge laissee a LittleFS
#define PATH_MAX_LEN      (2 * OBJ_NAME_MAX + 8)
// Creer un dossier de ce nom a la racine fait passer le Stick en mode flashage.
#define MAGIC_FLASH_DIR   "_FLASH_"
// Debut du chemin relatif (cle de synchronisation) dans un chemin complet.
#define REL_OFFSET        (sizeof(STORAGE_ROOT))

static struct {
    // Lecture en cours (GetObject / GetPartialObject)
    int rd_fd;
    uint32_t rd_remaining;
    uint32_t partial_len;
    // Objet annonce par SendObjectInfo, en attente de SendObject
    bool pend_valid;
    uint32_t pend_parent;
    uint32_t pend_handle;
    uint32_t pend_size;
    time_t pend_mtime;
    char pend_name[OBJ_NAME_MAX];
    // Ecriture en cours (SendObject)
    int wr_fd;
    uint32_t wr_received;
    uint32_t wr_crc;
    uint16_t wr_err;
    // Reponse preparee pendant la phase de donnees
    uint16_t data_resp;
    uint32_t resp_params[3];
    int resp_nparams;
    // SetObjectPropValue
    uint32_t sp_handle;
    uint16_t sp_prop;
} s = { .rd_fd = -1, .wr_fd = -1 };

static uint32_t s_handles[OBJ_MAX];

//--------------------------------------------------------------------+
// Chaines et dates
//--------------------------------------------------------------------+

static void utf8_to_utf16(const char *in, uint16_t *out, size_t max)
{
    size_t n = 0;
    const unsigned char *p = (const unsigned char *)in;
    while (*p && n + 2 < max) {
        uint32_t cp;
        if (p[0] < 0x80) {
            cp = *p++;
        } else if ((p[0] & 0xE0) == 0xC0 && (p[1] & 0xC0) == 0x80) {
            cp = ((p[0] & 0x1Fu) << 6) | (p[1] & 0x3Fu);
            p += 2;
        } else if ((p[0] & 0xF0) == 0xE0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) {
            cp = ((p[0] & 0x0Fu) << 12) | ((p[1] & 0x3Fu) << 6) | (p[2] & 0x3Fu);
            p += 3;
        } else if ((p[0] & 0xF8) == 0xF0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80 && (p[3] & 0xC0) == 0x80) {
            cp = ((p[0] & 0x07u) << 18) | ((p[1] & 0x3Fu) << 12) | ((p[2] & 0x3Fu) << 6) | (p[3] & 0x3Fu);
            p += 4;
        } else {
            cp = '?';
            p++;
        }
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out[n++] = (uint16_t)(0xD800 | (cp >> 10));
            out[n++] = (uint16_t)(0xDC00 | (cp & 0x3FF));
        } else {
            out[n++] = (uint16_t)cp;
        }
    }
    out[n] = 0;
}

// Lit une chaine MTP (longueur sur un octet, puis UTF-16LE) et la convertit en UTF-8.
// Renvoie le pointeur apres la chaine, ou NULL si elle deborde du tampon ou de la sortie.
static const uint8_t *read_mtp_string(const uint8_t *p, const uint8_t *end, char *out, size_t outlen)
{
    if (p >= end) {
        return NULL;
    }
    const size_t nchars = *p++;
    if (p + 2 * nchars > end) {
        return NULL;
    }
    size_t o = 0;
    for (size_t i = 0; i < nchars; i++) {
        uint32_t cp = (uint32_t)p[2 * i] | ((uint32_t)p[2 * i + 1] << 8);
        if (cp == 0) {
            break;
        }
        if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < nchars) {
            const uint32_t lo = (uint32_t)p[2 * i + 2] | ((uint32_t)p[2 * i + 3] << 8);
            if (lo >= 0xDC00 && lo < 0xE000) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                i++;
            }
        }
        char tmp[4];
        size_t len;
        if (cp < 0x80) {
            tmp[0] = (char)cp;
            len = 1;
        } else if (cp < 0x800) {
            tmp[0] = (char)(0xC0 | (cp >> 6));
            tmp[1] = (char)(0x80 | (cp & 0x3F));
            len = 2;
        } else if (cp < 0x10000) {
            tmp[0] = (char)(0xE0 | (cp >> 12));
            tmp[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
            tmp[2] = (char)(0x80 | (cp & 0x3F));
            len = 3;
        } else {
            tmp[0] = (char)(0xF0 | (cp >> 18));
            tmp[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
            tmp[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
            tmp[3] = (char)(0x80 | (cp & 0x3F));
            len = 4;
        }
        if (o + len >= outlen) {
            return NULL;
        }
        memcpy(out + o, tmp, len);
        o += len;
    }
    out[o] = 0;
    return p + 2 * nchars;
}

static void add_utf8_string(mtp_container_info_t *io, const char *str)
{
    uint16_t w[OBJ_NAME_MAX + 1];
    utf8_to_utf16(str, w, TU_ARRAY_SIZE(w));
    (void)mtp_container_add_string(io, w);
}

// Date MTP "YYYYMMDDTHHMMSS". L'horloge du Stick n'a pas de fuseau : les dates
// du PC sont stockees et rendues telles quelles.
static void format_date(time_t t, char out[20])
{
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(out, 20, "%Y%m%dT%H%M%S", &tm);
}

static time_t parse_date(const char *str)
{
    struct tm tm = { 0 };
    if (sscanf(str, "%4d%2d%2dT%2d%2d%2d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday,
               &tm.tm_hour, &tm.tm_min, &tm.tm_sec) != 6) {
        return 0;
    }
    tm.tm_year -= 1900;
    tm.tm_mon -= 1;
    const time_t t = mktime(&tm);   // TZ non definie : UTC, inverse de gmtime_r
    return t > 0 ? t : 0;
}

// Le Stick n'a pas d'horloge sauvegardee : on la cale sur la date des fichiers recus.
static void sync_clock(time_t t)
{
    if (t > time(NULL)) {
        const struct timeval tv = { .tv_sec = t };
        settimeofday(&tv, NULL);
    }
}

//--------------------------------------------------------------------+
// Aides
//--------------------------------------------------------------------+

static uint64_t free_bytes(void)
{
    size_t total = 0, used = 0;
    esp_littlefs_info("storage", &total, &used);   // valeur exacte, pas le cache de l'affichage
    const size_t avail = total > used ? total - used : 0;
    return avail > FREE_RESERVE ? avail - FREE_RESERVE : 0;
}

static uint16_t obj_format(const obj_t *o)
{
    return o->is_dir ? MTP_OBJ_FORMAT_ASSOCIATION : MTP_OBJ_FORMAT_UNDEFINED;
}

static bool obj_matches(const obj_t *o, uint32_t format, uint32_t parent)
{
    if (format != 0 && format != obj_format(o)) {
        return false;
    }
    if (parent == 0xFFFFFFFFu) {
        return o->parent == 0;
    }
    return parent == 0 || o->parent == parent;
}

static uint32_t collect_handles(uint32_t format, uint32_t parent)
{
    uint32_t n = 0;
    int it = 0;
    obj_t *o;
    while ((o = objstore_next(&it)) != NULL) {
        if (obj_matches(o, format, parent)) {
            s_handles[n++] = o->handle;
        }
    }
    return n;
}

bool mtp_ops_reading(void)
{
    return s.rd_fd >= 0;
}

static void abort_transfers(void)
{
    if (s.rd_fd >= 0) {
        close(s.rd_fd);
        s.rd_fd = -1;
    }
    if (s.wr_fd >= 0) {
        close(s.wr_fd);
        s.wr_fd = -1;
        unlink(TMP_PATH);
        ESP_LOGW(TAG, "ecriture abandonnee, temporaire supprime");
    }
}

static void activity(const char *verb, const char *name)
{
    char text[24];
    snprintf(text, sizeof(text), "%s %s", verb, name);
    app_set_activity(text);
}

// Supprime un objet du systeme de fichiers et de la table (dossier : avec son contenu).
static bool delete_object(obj_t *o)
{
    char path[PATH_MAX_LEN];
    bool ok = true;
    sync_local_touch();
    if (o->is_dir) {
        int it = 0;
        obj_t *c;
        while ((c = objstore_next(&it)) != NULL) {
            if (c->parent == o->handle) {
                if (objstore_path(c, path, sizeof(path)) && (unlink(path) == 0 || errno == ENOENT)) {
                    sync_local_delete(path + REL_OFFSET, false);
                    objstore_remove(c);
                } else {
                    ok = false;
                }
            }
        }
        if (ok) {
            ok = objstore_path(o, path, sizeof(path)) && (rmdir(path) == 0 || errno == ENOENT);
        }
    } else {
        ok = objstore_path(o, path, sizeof(path)) && (unlink(path) == 0 || errno == ENOENT);
    }
    if (ok) {
        ESP_LOGI(TAG, "supprime : %s", path);
        activity("suppr", o->name);
        sync_local_delete(path + REL_OFFSET, o->is_dir);
        objstore_remove(o);
    } else {
        ESP_LOGE(TAG, "suppression de %s echouee (errno %d)", o->name, errno);
    }
    return ok;
}

//--------------------------------------------------------------------+
// Operations sans donnees ou avec donnees vers le PC
//--------------------------------------------------------------------+

static int32_t op_get_device_info(tud_mtp_cb_data_t *cb)
{
    mtp_container_info_t *io = &cb->io_container;   // deja rempli jusqu'aux formats
    char model[16];
    snprintf(model, sizeof(model), "Stick %c", app_role());
    (void)mtp_container_add_cstring(io, "MTP Sync");
    (void)mtp_container_add_cstring(io, model);
    (void)mtp_container_add_cstring(io, "1.0");
    (void)mtp_container_add_cstring(io, app_serial());
    tud_mtp_data_send(io);
    return 0;
}

static int32_t op_get_storage_ids(tud_mtp_cb_data_t *cb)
{
    const uint32_t ids[] = { STORAGE_ID };
    (void)mtp_container_add_auint32(&cb->io_container, 1, ids);
    tud_mtp_data_send(&cb->io_container);
    return 0;
}

static int32_t op_get_storage_info(tud_mtp_cb_data_t *cb)
{
    mtp_container_info_t *io = &cb->io_container;
    if (cb->command_container->params[0] != STORAGE_ID) {
        return MTP_RESP_INVALID_STORAGE_ID;
    }
    size_t total = 0, used = 0;
    storage_stats(&total, &used, NULL);
    (void)mtp_container_add_uint16(io, MTP_STORAGE_TYPE_FIXED_RAM);
    (void)mtp_container_add_uint16(io, MTP_FILESYSTEM_TYPE_GENERIC_HIERARCHICAL);
    (void)mtp_container_add_uint16(io, MTP_ACCESS_CAPABILITY_READ_WRITE);
    (void)mtp_container_add_uint64(io, total);
    (void)mtp_container_add_uint64(io, free_bytes());
    (void)mtp_container_add_uint32(io, 0xFFFFFFFFu);    // objets libres : non renseigne
    (void)mtp_container_add_cstring(io, "Partage");
    (void)mtp_container_add_cstring(io, app_serial());
    tud_mtp_data_send(io);
    return 0;
}

static int32_t op_get_handles(tud_mtp_cb_data_t *cb)
{
    const mtp_container_command_t *cmd = cb->command_container;
    mtp_container_info_t *io = &cb->io_container;
    if (cmd->params[0] != 0xFFFFFFFFu && cmd->params[0] != STORAGE_ID) {
        return MTP_RESP_INVALID_STORAGE_ID;
    }
    const uint32_t parent = cmd->params[2];
    if (parent != 0 && parent != 0xFFFFFFFFu && !objstore_get(parent)) {
        return MTP_RESP_INVALID_PARENT_OBJECT;
    }
    const uint32_t n = collect_handles(cmd->params[1], parent);
    if (cmd->header.code == MTP_OP_GET_NUM_OBJECTS) {
        (void)mtp_container_add_uint32(io, n);
        return MTP_RESP_OK;
    }
    (void)mtp_container_add_auint32(io, n, s_handles);
    tud_mtp_data_send(io);
    return 0;
}

static int32_t op_get_object_info(tud_mtp_cb_data_t *cb)
{
    mtp_container_info_t *io = &cb->io_container;
    obj_t *o = objstore_get(cb->command_container->params[0]);
    if (!o) {
        return MTP_RESP_INVALID_OBJECT_HANDLE;
    }
    objstore_refresh(o);
    const mtp_object_info_header_t hdr = {
        .storage_id = STORAGE_ID,
        .object_format = obj_format(o),
        .protection_status = MTP_PROTECTION_STATUS_NO_PROTECTION,
        .object_compressed_size = o->size,
        .thumb_format = MTP_OBJ_FORMAT_UNDEFINED,
        .parent_object = o->parent,
        .association_type = o->is_dir ? MTP_ASSOCIATION_GENERIC_FOLDER : MTP_ASSOCIATION_UNDEFINED,
    };
    char date[20];
    format_date(o->mtime, date);
    (void)mtp_container_add_raw(io, &hdr, sizeof(hdr));
    add_utf8_string(io, o->name);
    (void)mtp_container_add_cstring(io, date);   // creation
    (void)mtp_container_add_cstring(io, date);   // modification
    (void)mtp_container_add_cstring(io, "");     // mots-cles
    tud_mtp_data_send(io);
    return 0;
}

// Envoie les donnees d'un fichier : en-tete + premier bloc ici, la suite dans data_in_more().
static int32_t op_get_object(tud_mtp_cb_data_t *cb)
{
    const mtp_container_command_t *cmd = cb->command_container;
    mtp_container_info_t *io = &cb->io_container;
    const bool partial = cmd->header.code == MTP_OP_GET_PARTIAL_OBJECT;
    obj_t *o = objstore_get(cmd->params[0]);
    if (!o) {
        return MTP_RESP_INVALID_OBJECT_HANDLE;
    }
    if (o->is_dir) {
        return MTP_RESP_INVALID_OBJECT_HANDLE;
    }
    char path[PATH_MAX_LEN];
    objstore_refresh(o);
    if (!objstore_path(o, path, sizeof(path)) || (s.rd_fd = open(path, O_RDONLY)) < 0) {
        ESP_LOGE(TAG, "ouverture de %s echouee", o->name);
        return MTP_RESP_GENERAL_ERROR;
    }
    uint32_t to_send = o->size;
    if (partial) {
        const uint32_t offset = cmd->params[1];
        to_send = offset >= o->size ? 0 : tu_min32(cmd->params[2], o->size - offset);
        lseek(s.rd_fd, offset, SEEK_SET);
    } else {
        ESP_LOGI(TAG, "lecture : %s (%u octets)", o->name, (unsigned)o->size);
        activity("lu", o->name);
    }
    s.partial_len = to_send;
    const uint32_t n = tu_min32(to_send, io->payload_bytes);
    if (n > 0 && read(s.rd_fd, io->payload, n) != (int)n) {
        ESP_LOGE(TAG, "lecture de %s echouee", o->name);
        memset(io->payload, 0, n);
    }
    s.rd_remaining = to_send - n;
    io->header->len = HDR_LEN + to_send;
    tud_mtp_data_send(io);
    return 0;
}

static void data_in_more(tud_mtp_cb_data_t *cb)
{
    mtp_container_info_t *io = &cb->io_container;
    const uint32_t n = tu_min32(s.rd_remaining, io->payload_bytes);
    if (n == 0 || s.rd_fd < 0) {
        return;
    }
    if (read(s.rd_fd, io->payload, n) != (int)n) {
        ESP_LOGE(TAG, "lecture echouee en cours de transfert");
        memset(io->payload, 0, n);
    }
    s.rd_remaining -= n;
    tud_mtp_data_send(io);
}

static int32_t op_delete_object(tud_mtp_cb_data_t *cb)
{
    const uint32_t handle = cb->command_container->params[0];
    if (handle == 0xFFFFFFFFu) {
        bool all = true;
        const uint32_t n = collect_handles(0, 0xFFFFFFFFu);
        for (uint32_t i = 0; i < n; i++) {
            obj_t *o = objstore_get(s_handles[i]);
            if (o && !delete_object(o)) {
                all = false;
            }
        }
        return all ? MTP_RESP_OK : MTP_RESP_PARTIAL_DELETION;
    }
    obj_t *o = objstore_get(handle);
    if (!o) {
        return MTP_RESP_INVALID_OBJECT_HANDLE;
    }
    return delete_object(o) ? MTP_RESP_OK : MTP_RESP_GENERAL_ERROR;
}

static int32_t op_get_device_prop(tud_mtp_cb_data_t *cb)
{
    const mtp_container_command_t *cmd = cb->command_container;
    mtp_container_info_t *io = &cb->io_container;
    if ((uint16_t)cmd->params[0] != MTP_DEV_PROP_DEVICE_FRIENDLY_NAME) {
        return MTP_RESP_DEVICE_PROP_NOT_SUPPORTED;
    }
    char name[16];
    snprintf(name, sizeof(name), "Stick %c", app_role());
    if (cmd->header.code == MTP_OP_GET_DEVICE_PROP_DESC) {
        const mtp_device_prop_desc_header_t hdr = {
            .device_property_code = MTP_DEV_PROP_DEVICE_FRIENDLY_NAME,
            .datatype = MTP_DATA_TYPE_STR,
            .get_set = MTP_MODE_GET,
        };
        (void)mtp_container_add_raw(io, &hdr, sizeof(hdr));
        (void)mtp_container_add_cstring(io, name);   // valeur d'usine
        (void)mtp_container_add_cstring(io, name);   // valeur courante
        (void)mtp_container_add_uint8(io, 0);        // pas de formulaire
    } else {
        (void)mtp_container_add_cstring(io, name);
    }
    tud_mtp_data_send(io);
    return 0;
}

//--------------------------------------------------------------------+
// Proprietes d'objet (necessaires au renommage dans l'Explorateur)
//--------------------------------------------------------------------+

static const uint16_t s_obj_props[] = {
    MTP_OBJ_PROP_STORAGE_ID,
    MTP_OBJ_PROP_OBJECT_FORMAT,
    MTP_OBJ_PROP_PROTECTION_STATUS,
    MTP_OBJ_PROP_OBJECT_SIZE,
    MTP_OBJ_PROP_OBJECT_FILE_NAME,
    MTP_OBJ_PROP_DATE_MODIFIED,
    MTP_OBJ_PROP_PARENT_OBJECT,
    MTP_OBJ_PROP_PERSISTENT_UID,
    MTP_OBJ_PROP_NAME,
};

static uint16_t obj_prop_type(uint16_t prop)
{
    switch (prop) {
    case MTP_OBJ_PROP_STORAGE_ID:
    case MTP_OBJ_PROP_PARENT_OBJECT:
        return MTP_DATA_TYPE_UINT32;
    case MTP_OBJ_PROP_OBJECT_FORMAT:
    case MTP_OBJ_PROP_PROTECTION_STATUS:
        return MTP_DATA_TYPE_UINT16;
    case MTP_OBJ_PROP_OBJECT_SIZE:
        return MTP_DATA_TYPE_UINT64;
    case MTP_OBJ_PROP_PERSISTENT_UID:
        return MTP_DATA_TYPE_UINT128;
    case MTP_OBJ_PROP_OBJECT_FILE_NAME:
    case MTP_OBJ_PROP_DATE_MODIFIED:
    case MTP_OBJ_PROP_NAME:
        return MTP_DATA_TYPE_STR;
    default:
        return MTP_DATA_TYPE_UNDEFINED;
    }
}

static int32_t op_get_object_props_supported(tud_mtp_cb_data_t *cb)
{
    (void)mtp_container_add_auint16(&cb->io_container, TU_ARRAY_SIZE(s_obj_props), s_obj_props);
    tud_mtp_data_send(&cb->io_container);
    return 0;
}

static int32_t op_get_object_prop_desc(tud_mtp_cb_data_t *cb)
{
    mtp_container_info_t *io = &cb->io_container;
    const uint16_t prop = (uint16_t)cb->command_container->params[0];
    const uint16_t type = obj_prop_type(prop);
    static const uint8_t zeros[16] = { 0 };
    if (type == MTP_DATA_TYPE_UNDEFINED) {
        return MTP_RESP_OBJECT_PROP_NOT_SUPPORTED;
    }
    (void)mtp_container_add_uint16(io, prop);
    (void)mtp_container_add_uint16(io, type);
    (void)mtp_container_add_uint8(io, prop == MTP_OBJ_PROP_OBJECT_FILE_NAME ? MTP_MODE_GET_SET : MTP_MODE_GET);
    switch (type) {                                  // valeur par defaut
    case MTP_DATA_TYPE_UINT16:  (void)mtp_container_add_raw(io, zeros, 2);  break;
    case MTP_DATA_TYPE_UINT32:  (void)mtp_container_add_raw(io, zeros, 4);  break;
    case MTP_DATA_TYPE_UINT64:  (void)mtp_container_add_raw(io, zeros, 8);  break;
    case MTP_DATA_TYPE_UINT128: (void)mtp_container_add_raw(io, zeros, 16); break;
    default:                    (void)mtp_container_add_uint8(io, 0);       break;   // chaine vide
    }
    (void)mtp_container_add_uint32(io, 0);           // groupe
    (void)mtp_container_add_uint8(io, prop == MTP_OBJ_PROP_DATE_MODIFIED ? 3 : 0);   // formulaire (3 = date)
    tud_mtp_data_send(io);
    return 0;
}

static uint64_t fnv1a64(const char *str)
{
    uint64_t h = 0xCBF29CE484222325ull;
    for (; *str; str++) {
        h = (h ^ (unsigned char)*str) * 0x100000001B3ull;
    }
    return h;
}

static int32_t op_get_object_prop_value(tud_mtp_cb_data_t *cb)
{
    mtp_container_info_t *io = &cb->io_container;
    const uint16_t prop = (uint16_t)cb->command_container->params[1];
    obj_t *o = objstore_get(cb->command_container->params[0]);
    if (!o) {
        return MTP_RESP_INVALID_OBJECT_HANDLE;
    }
    objstore_refresh(o);
    switch (prop) {
    case MTP_OBJ_PROP_STORAGE_ID:
        (void)mtp_container_add_uint32(io, STORAGE_ID);
        break;
    case MTP_OBJ_PROP_PARENT_OBJECT:
        (void)mtp_container_add_uint32(io, o->parent);
        break;
    case MTP_OBJ_PROP_OBJECT_FORMAT:
        (void)mtp_container_add_uint16(io, obj_format(o));
        break;
    case MTP_OBJ_PROP_PROTECTION_STATUS:
        (void)mtp_container_add_uint16(io, MTP_PROTECTION_STATUS_NO_PROTECTION);
        break;
    case MTP_OBJ_PROP_OBJECT_SIZE:
        (void)mtp_container_add_uint64(io, o->size);
        break;
    case MTP_OBJ_PROP_PERSISTENT_UID: {
        // Identifiant stable entre deux sessions : derive du chemin.
        char path[PATH_MAX_LEN] = "";
        objstore_path(o, path, sizeof(path));
        const uint64_t uid[2] = { fnv1a64(path), 0 };
        (void)mtp_container_add_raw(io, uid, sizeof(uid));
        break;
    }
    case MTP_OBJ_PROP_OBJECT_FILE_NAME:
    case MTP_OBJ_PROP_NAME:
        add_utf8_string(io, o->name);
        break;
    case MTP_OBJ_PROP_DATE_MODIFIED: {
        char date[20];
        format_date(o->mtime, date);
        (void)mtp_container_add_cstring(io, date);
        break;
    }
    default:
        return MTP_RESP_OBJECT_PROP_NOT_SUPPORTED;
    }
    tud_mtp_data_send(io);
    return 0;
}

//--------------------------------------------------------------------+
// Operations avec donnees venant du PC
//--------------------------------------------------------------------+

static void set_data_resp(uint16_t code)
{
    s.data_resp = code;
    s.resp_nparams = 0;
}

// Donnees de SendObjectInfo : decrit le fichier (ou cree le dossier) a venir.
static void data_send_object_info(tud_mtp_cb_data_t *cb)
{
    const mtp_container_info_t *io = &cb->io_container;
    const uint8_t *p = io->payload;
    const uint8_t *end = io->payload + io->payload_bytes;
    mtp_object_info_header_t hdr;
    char name[OBJ_NAME_MAX], created[24], modified[24];

    s.pend_valid = false;
    if (io->payload_bytes < sizeof(hdr)) {
        set_data_resp(MTP_RESP_INVALID_DATASET);
        return;
    }
    memcpy(&hdr, p, sizeof(hdr));
    p += sizeof(hdr);
    if ((p = read_mtp_string(p, end, name, sizeof(name))) == NULL || !objstore_name_ok(name)) {
        ESP_LOGW(TAG, "nom de fichier refuse");
        set_data_resp(MTP_RESP_INVALID_DATASET);
        return;
    }
    time_t mtime = 0;
    if ((p = read_mtp_string(p, end, created, sizeof(created))) != NULL &&
        read_mtp_string(p, end, modified, sizeof(modified)) != NULL) {
        mtime = parse_date(modified);
    }
    if (mtime == 0) {
        mtime = time(NULL);
    } else {
        sync_clock(mtime);
    }

    uint32_t parent = cb->command_container->params[1];
    if (parent == 0xFFFFFFFFu) {
        parent = 0;
    }
    const obj_t *pdir = parent ? objstore_get(parent) : NULL;
    if (parent && (!pdir || !pdir->is_dir)) {
        set_data_resp(MTP_RESP_INVALID_PARENT_OBJECT);
        return;
    }
    obj_t *existing = objstore_find(parent, name);
    char path[PATH_MAX_LEN];
    uint32_t handle;

    if (hdr.object_format == MTP_OBJ_FORMAT_ASSOCIATION) {
        if (parent != 0) {
            ESP_LOGW(TAG, "sous-dossier refuse : un seul niveau");
            set_data_resp(MTP_RESP_INVALID_PARENT_OBJECT);
            return;
        }
        if (strcmp(name, MAGIC_FLASH_DIR) == 0) {
            app_request_download();
            handle = objstore_new_handle();
        } else if (existing) {
            if (!existing->is_dir) {
                set_data_resp(MTP_RESP_ACCESS_DENIED);
                return;
            }
            handle = existing->handle;
        } else {
            obj_t *o;
            if (!objstore_child_path(0, name, path, sizeof(path)) || mkdir(path, 0775) != 0 ||
                (o = objstore_add(0, 0, name, true)) == NULL) {
                ESP_LOGE(TAG, "creation du dossier %s echouee", name);
                set_data_resp(MTP_RESP_GENERAL_ERROR);
                return;
            }
            const struct utimbuf times = { .actime = mtime, .modtime = mtime };
            utime(path, &times);
            objstore_refresh(o);
            handle = o->handle;
            sync_local_put(name, true, 0, o->mtime, 0);
            ESP_LOGI(TAG, "dossier cree : %s", name);
            activity("dossier", name);
        }
    } else {
        if (existing && existing->is_dir) {
            set_data_resp(MTP_RESP_ACCESS_DENIED);
            return;
        }
        // Un remplacement libere l'ancien fichier : sa taille compte comme disponible.
        const uint64_t avail = free_bytes() + (existing ? existing->size : 0);
        if (hdr.object_compressed_size > avail) {
            ESP_LOGW(TAG, "%s refuse : %u octets pour %u libres", name,
                     (unsigned)hdr.object_compressed_size, (unsigned)avail);
            app_set_activity("refus: plein");
            set_data_resp(MTP_RESP_STORE_FULL);
            return;
        }
        if (!existing) {
            int it = 0, count = 0;
            while (objstore_next(&it)) {
                count++;
            }
            if (count >= OBJ_MAX) {
                set_data_resp(MTP_RESP_STORE_FULL);
                return;
            }
        }
        handle = existing ? existing->handle : objstore_new_handle();
        s.pend_valid = true;
        s.pend_parent = parent;
        s.pend_handle = handle;
        s.pend_size = hdr.object_compressed_size;
        s.pend_mtime = mtime;
        strlcpy(s.pend_name, name, sizeof(s.pend_name));
    }
    s.data_resp = MTP_RESP_OK;
    s.resp_params[0] = STORAGE_ID;
    s.resp_params[1] = parent ? parent : 0xFFFFFFFFu;
    s.resp_params[2] = handle;
    s.resp_nparams = 3;
}

static int32_t op_send_object(tud_mtp_cb_data_t *cb)
{
    mtp_container_info_t *io = &cb->io_container;
    s.wr_received = 0;
    s.wr_crc = 0;
    s.wr_err = 0;
    if (!s.pend_valid) {
        s.wr_err = MTP_RESP_NO_VALID_OBJECTINFO;
    } else {
        s.wr_fd = open(TMP_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0664);
        if (s.wr_fd < 0) {
            ESP_LOGE(TAG, "creation du temporaire echouee (errno %d)", errno);
            s.wr_err = MTP_RESP_GENERAL_ERROR;
        }
        io->header->len += s.pend_size;
        activity("recu", s.pend_name);
    }
    tud_mtp_data_receive(io);
    return 0;
}

static void data_send_object(tud_mtp_cb_data_t *cb)
{
    mtp_container_info_t *io = &cb->io_container;
    const uint32_t total = HDR_LEN + s.pend_size;
    const uint8_t *data = io->payload;
    uint32_t n = io->payload_bytes;

    // Contournement TinyUSB 0.21 : quand le dernier bloc remplit exactement le
    // tampon, le pilote attend le paquet vide final sans nous passer ce bloc.
    // Il est encore dans le tampon quand le paquet vide arrive.
    if (n == 0 && s.pend_valid && cb->total_xferred_bytes >= total && s.wr_received < s.pend_size) {
        const uint32_t skip = (s.wr_received == 0) ? HDR_LEN : 0;
        n = s.pend_size - s.wr_received;
        if (n <= CFG_TUD_MTP_EP_BUFSIZE - skip) {
            data = io->payload + skip;
        } else {
            n = 0;
        }
    }
    if (n > 0) {
        if (s.wr_fd >= 0 && !s.wr_err && write(s.wr_fd, data, n) != (int)n) {
            ESP_LOGE(TAG, "ecriture echouee (errno %d)", errno);
            s.wr_err = (errno == ENOSPC) ? MTP_RESP_STORE_FULL : MTP_RESP_GENERAL_ERROR;
        }
        s.wr_crc = esp_rom_crc32_le(s.wr_crc, data, n);
        s.wr_received += n;
    }
    if (s.pend_valid && cb->total_xferred_bytes < total) {
        tud_mtp_data_receive(io);
    }
}

// Fin de SendObject : le fichier temporaire ne devient visible que complet.
static uint16_t finish_send_object(tud_mtp_cb_data_t *cb)
{
    uint16_t code = s.wr_err;
    if (s.wr_fd >= 0) {
        if (close(s.wr_fd) != 0 && !code) {
            code = MTP_RESP_STORE_FULL;
        }
        s.wr_fd = -1;
    }
    if (!code && (cb->xfer_result != XFER_RESULT_SUCCESS || s.wr_received != s.pend_size)) {
        ESP_LOGE(TAG, "transfert incomplet : %u / %u octets", (unsigned)s.wr_received, (unsigned)s.pend_size);
        code = MTP_RESP_INCOMPLETE_TRANSFER;
    }
    char path[PATH_MAX_LEN];
    if (!code) {
        const struct utimbuf times = { .actime = s.pend_mtime, .modtime = s.pend_mtime };
        utime(TMP_PATH, &times);
        sync_local_touch();
        if (!objstore_child_path(s.pend_parent, s.pend_name, path, sizeof(path)) || rename(TMP_PATH, path) != 0) {
            ESP_LOGE(TAG, "renommage final echoue (errno %d)", errno);
            code = MTP_RESP_GENERAL_ERROR;
        }
    }
    if (!code) {
        obj_t *o = objstore_get(s.pend_handle);
        if (!o) {
            o = objstore_add(s.pend_handle, s.pend_parent, s.pend_name, false);
        }
        if (o) {
            objstore_refresh(o);
        }
        sync_local_put(path + REL_OFFSET, false, s.pend_size, s.pend_mtime, s.wr_crc);
        ESP_LOGI(TAG, "recu : %s (%u octets)", s.pend_name, (unsigned)s.pend_size);
        code = MTP_RESP_OK;
    } else {
        unlink(TMP_PATH);
        app_set_activity("echec reception");
    }
    s.pend_valid = false;
    return code;
}

// Donnees de SetObjectPropValue : seul le nom de fichier est modifiable (renommage).
static void data_set_object_prop(tud_mtp_cb_data_t *cb)
{
    const mtp_container_info_t *io = &cb->io_container;
    char name[OBJ_NAME_MAX], from[PATH_MAX_LEN], to[PATH_MAX_LEN];
    obj_t *o = objstore_get(s.sp_handle);
    if (!o) {
        set_data_resp(MTP_RESP_INVALID_OBJECT_HANDLE);
    } else if (s.sp_prop != MTP_OBJ_PROP_OBJECT_FILE_NAME) {
        set_data_resp(MTP_RESP_ACCESS_DENIED);
    } else if (!read_mtp_string(io->payload, io->payload + io->payload_bytes, name, sizeof(name)) ||
               !objstore_name_ok(name)) {
        set_data_resp(MTP_RESP_INVALID_OBJECT_PROP_VALUE);
    } else if (strcmp(name, o->name) == 0) {
        set_data_resp(MTP_RESP_OK);
    } else if (objstore_find(o->parent, name)) {
        set_data_resp(MTP_RESP_ACCESS_DENIED);     // le nom est deja pris
    } else if (sync_local_touch(), !objstore_path(o, from, sizeof(from)) ||
               !objstore_child_path(o->parent, name, to, sizeof(to)) || rename(from, to) != 0) {
        ESP_LOGE(TAG, "renommage de %s echoue (errno %d)", o->name, errno);
        set_data_resp(MTP_RESP_GENERAL_ERROR);
    } else {
        ESP_LOGI(TAG, "renomme : %s -> %s", o->name, name);
        if (o->is_dir) {
            // Le contenu change de chemin avec le dossier.
            char old_rel[OBJ_REL_MAX + 1], new_rel[OBJ_REL_MAX + 1];
            int it = 0;
            obj_t *c;
            while ((c = objstore_next(&it)) != NULL) {
                if (c->parent == o->handle) {
                    snprintf(old_rel, sizeof(old_rel), "%s/%s", o->name, c->name);
                    snprintf(new_rel, sizeof(new_rel), "%s/%s", name, c->name);
                    sync_local_rename(old_rel, new_rel, c);
                }
            }
        }
        strlcpy(o->name, name, sizeof(o->name));
        objstore_refresh(o);
        sync_local_rename(from + REL_OFFSET, to + REL_OFFSET, o);
        activity("renomme", name);
        set_data_resp(MTP_RESP_OK);
    }
}

//--------------------------------------------------------------------+
// Callbacks TinyUSB
//--------------------------------------------------------------------+

int32_t tud_mtp_command_received_cb(tud_mtp_cb_data_t *cb)
{
    const mtp_container_command_t *cmd = cb->command_container;
    mtp_container_info_t *io = &cb->io_container;
    int32_t rc;

    MTP_TRACE("cmd 0x%04X len=%u tid=%u p=%08X %08X %08X", cmd->header.code, (unsigned)cmd->header.len,
              (unsigned)cmd->header.transaction_id, (unsigned)cmd->params[0], (unsigned)cmd->params[1],
              (unsigned)cmd->params[2]);
    objstore_lock();
    abort_transfers();      // une nouvelle commande met fin a tout transfert en cours
    set_data_resp(MTP_RESP_OK);

    switch (cmd->header.code) {
    case MTP_OP_GET_DEVICE_INFO:
        rc = op_get_device_info(cb);
        break;
    case MTP_OP_OPEN_SESSION:
        s.pend_valid = false;
        ESP_LOGI(TAG, "session ouverte");
        rc = MTP_RESP_OK;
        break;
    case MTP_OP_CLOSE_SESSION:
        ESP_LOGI(TAG, "session fermee");
        rc = MTP_RESP_OK;
        break;
    case MTP_OP_GET_STORAGE_IDS:
        rc = op_get_storage_ids(cb);
        break;
    case MTP_OP_GET_STORAGE_INFO:
        rc = op_get_storage_info(cb);
        break;
    case MTP_OP_GET_NUM_OBJECTS:
    case MTP_OP_GET_OBJECT_HANDLES:
        rc = op_get_handles(cb);
        break;
    case MTP_OP_GET_OBJECT_INFO:
        rc = op_get_object_info(cb);
        break;
    case MTP_OP_GET_OBJECT:
    case MTP_OP_GET_PARTIAL_OBJECT:
        rc = op_get_object(cb);
        break;
    case MTP_OP_DELETE_OBJECT:
        rc = op_delete_object(cb);
        break;
    case MTP_OP_SEND_OBJECT_INFO:
        tud_mtp_data_receive(io);
        rc = 0;
        break;
    case MTP_OP_SEND_OBJECT:
        rc = op_send_object(cb);
        break;
    case MTP_OP_GET_DEVICE_PROP_DESC:
    case MTP_OP_GET_DEVICE_PROP_VALUE:
        rc = op_get_device_prop(cb);
        break;
    case MTP_OP_GET_OBJECT_PROPS_SUPPORTED:
        rc = op_get_object_props_supported(cb);
        break;
    case MTP_OP_GET_OBJECT_PROP_DESC:
        rc = op_get_object_prop_desc(cb);
        break;
    case MTP_OP_GET_OBJECT_PROP_VALUE:
        rc = op_get_object_prop_value(cb);
        break;
    case MTP_OP_SET_OBJECT_PROP_VALUE:
        s.sp_handle = cmd->params[0];
        s.sp_prop = (uint16_t)cmd->params[1];
        tud_mtp_data_receive(io);
        rc = 0;
        break;
    default:
        ESP_LOGW(TAG, "operation 0x%04X non geree", cmd->header.code);
        rc = MTP_RESP_OPERATION_NOT_SUPPORTED;
        break;
    }

    if (rc > 0) {
        if (rc != MTP_RESP_OK) {
            ESP_LOGW(TAG, "operation 0x%04X : reponse 0x%04X", cmd->header.code, (unsigned)rc);
            if (s.rd_fd >= 0) {
                close(s.rd_fd);
                s.rd_fd = -1;
            }
        }
        io->header->code = (uint16_t)rc;
        const bool sent = tud_mtp_response_send(io);
        MTP_TRACE("  reponse 0x%04X len=%u envoi=%d", (unsigned)rc, (unsigned)io->header->len, sent);
    } else {
        MTP_TRACE("  phase de donnees, len=%u", (unsigned)io->header->len);
    }
    objstore_unlock();
    return 0;
}

int32_t tud_mtp_data_xfer_cb(tud_mtp_cb_data_t *cb)
{
    objstore_lock();
    switch (cb->command_container->header.code) {
    case MTP_OP_GET_OBJECT:
    case MTP_OP_GET_PARTIAL_OBJECT:
        data_in_more(cb);
        break;
    case MTP_OP_SEND_OBJECT_INFO:
        data_send_object_info(cb);
        break;
    case MTP_OP_SEND_OBJECT:
        data_send_object(cb);
        break;
    case MTP_OP_SET_OBJECT_PROP_VALUE:
        data_set_object_prop(cb);
        break;
    default:
        break;
    }
    objstore_unlock();
    return 0;
}

int32_t tud_mtp_data_complete_cb(tud_mtp_cb_data_t *cb)
{
    mtp_container_info_t *resp = &cb->io_container;
    uint16_t code = (cb->xfer_result == XFER_RESULT_SUCCESS) ? MTP_RESP_OK : MTP_RESP_GENERAL_ERROR;

    objstore_lock();
    switch (cb->command_container->header.code) {
    case MTP_OP_GET_OBJECT:
    case MTP_OP_GET_PARTIAL_OBJECT:
        if (s.rd_fd >= 0) {
            close(s.rd_fd);
            s.rd_fd = -1;
        }
        if (cb->command_container->header.code == MTP_OP_GET_PARTIAL_OBJECT) {
            (void)mtp_container_add_uint32(resp, s.partial_len);
        }
        break;
    case MTP_OP_SEND_OBJECT:
        code = finish_send_object(cb);
        break;
    case MTP_OP_SEND_OBJECT_INFO:
    case MTP_OP_SET_OBJECT_PROP_VALUE:
        code = s.data_resp;
        if (code == MTP_RESP_OK) {
            for (int i = 0; i < s.resp_nparams; i++) {
                (void)mtp_container_add_uint32(resp, s.resp_params[i]);
            }
        }
        break;
    default:
        break;
    }
    if (code != MTP_RESP_OK) {
        ESP_LOGW(TAG, "operation 0x%04X : reponse 0x%04X", cb->command_container->header.code, code);
    }
    resp->header->code = code;
    const bool sent = tud_mtp_response_send(resp);
    MTP_TRACE("  donnees terminees (%u octets, resultat %d), reponse 0x%04X envoi=%d",
              (unsigned)cb->total_xferred_bytes, (int)cb->xfer_result, code, sent);
    objstore_unlock();
    return 0;
}

int32_t tud_mtp_response_complete_cb(tud_mtp_cb_data_t *cb)
{
    MTP_TRACE("  reponse partie (resultat %d)", (int)cb->xfer_result);
    return 0;
}

//--------------------------------------------------------------------+
// Requetes de controle de la classe
//--------------------------------------------------------------------+

bool tud_mtp_request_cancel_cb(tud_mtp_request_cb_data_t *cb)
{
    (void)cb;
    ESP_LOGW(TAG, "annulation demandee par le PC");
    objstore_lock();
    abort_transfers();
    s.pend_valid = false;
    objstore_unlock();
    return true;
}

bool tud_mtp_request_device_reset_cb(tud_mtp_request_cb_data_t *cb)
{
    (void)cb;
    ESP_LOGW(TAG, "reset MTP demande par le PC");
    objstore_lock();
    abort_transfers();
    s.pend_valid = false;
    objstore_unlock();
    return true;
}

int32_t tud_mtp_request_get_extended_event_cb(tud_mtp_request_cb_data_t *cb)
{
    (void)cb;
    return 0;   // non gere : la requete est refusee (STALL)
}

int32_t tud_mtp_request_get_device_status_cb(tud_mtp_request_cb_data_t *cb)
{
    const uint16_t status[2] = { 4, MTP_RESP_OK };
    MTP_TRACE("requete GetDeviceStatus");
    memcpy(cb->buf, status, sizeof(status));
    return 4;
}

bool tud_mtp_request_vendor_cb(tud_mtp_request_cb_data_t *cb)
{
    (void)cb;
    return false;
}
