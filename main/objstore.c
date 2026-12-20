#include "objstore.h"
#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "storage.h"

static const char *TAG = "objstore";

static obj_t s_objs[OBJ_MAX];
static uint32_t s_next_handle = 1;
static SemaphoreHandle_t s_lock;

void objstore_lock(void)
{
    xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
}

void objstore_unlock(void)
{
    xSemaphoreGiveRecursive(s_lock);
}

static bool is_tmp_name(const char *name)
{
    return strncmp(name, OBJ_TMP_PREFIX, strlen(OBJ_TMP_PREFIX)) == 0;
}

bool objstore_name_ok(const char *name)
{
    const size_t n = strlen(name);
    if (n == 0 || n >= OBJ_NAME_MAX || is_tmp_name(name) || strcmp(name, OBJ_DB_NAME) == 0) {
        return false;
    }
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        return false;
    }
    return strpbrk(name, "/\\") == NULL;
}

obj_t *objstore_get(uint32_t handle)
{
    if (handle == 0) {
        return NULL;
    }
    for (int i = 0; i < OBJ_MAX; i++) {
        if (s_objs[i].handle == handle) {
            return &s_objs[i];
        }
    }
    return NULL;
}

obj_t *objstore_find(uint32_t parent, const char *name)
{
    for (int i = 0; i < OBJ_MAX; i++) {
        if (s_objs[i].handle && s_objs[i].parent == parent && strcmp(s_objs[i].name, name) == 0) {
            return &s_objs[i];
        }
    }
    return NULL;
}

obj_t *objstore_next(int *iter)
{
    while (*iter < OBJ_MAX) {
        obj_t *o = &s_objs[(*iter)++];
        if (o->handle) {
            return o;
        }
    }
    return NULL;
}

uint32_t objstore_new_handle(void)
{
    return s_next_handle++;
}

obj_t *objstore_add(uint32_t handle, uint32_t parent, const char *name, bool is_dir)
{
    for (int i = 0; i < OBJ_MAX; i++) {
        if (s_objs[i].handle == 0) {
            obj_t *o = &s_objs[i];
            memset(o, 0, sizeof(*o));
            o->handle = handle ? handle : objstore_new_handle();
            o->parent = parent;
            o->is_dir = is_dir;
            strlcpy(o->name, name, sizeof(o->name));
            return o;
        }
    }
    ESP_LOGE(TAG, "table des objets pleine (%d)", OBJ_MAX);
    return NULL;
}

void objstore_remove(obj_t *obj)
{
    obj->handle = 0;
}

bool objstore_child_path(uint32_t parent, const char *name, char *buf, size_t len)
{
    int n;
    if (parent == 0) {
        n = snprintf(buf, len, STORAGE_ROOT "/%s", name);
    } else {
        const obj_t *p = objstore_get(parent);
        if (!p) {
            return false;
        }
        n = snprintf(buf, len, STORAGE_ROOT "/%s/%s", p->name, name);
    }
    return n > 0 && (size_t)n < len;
}

bool objstore_path(const obj_t *obj, char *buf, size_t len)
{
    return objstore_child_path(obj->parent, obj->name, buf, len);
}

bool objstore_rel_path(const obj_t *obj, char *buf, size_t len)
{
    int n;
    if (obj->parent == 0) {
        n = snprintf(buf, len, "%s", obj->name);
    } else {
        const obj_t *p = objstore_get(obj->parent);
        if (!p) {
            return false;
        }
        n = snprintf(buf, len, "%s/%s", p->name, obj->name);
    }
    return n > 0 && (size_t)n < len;
}

obj_t *objstore_find_rel(const char *rel)
{
    const char *slash = strchr(rel, '/');
    if (!slash) {
        return objstore_find(0, rel);
    }
    char dir[OBJ_NAME_MAX];
    const size_t n = (size_t)(slash - rel);
    if (n == 0 || n >= sizeof(dir)) {
        return NULL;
    }
    memcpy(dir, rel, n);
    dir[n] = 0;
    const obj_t *d = objstore_find(0, dir);
    return (d && d->is_dir) ? objstore_find(d->handle, slash + 1) : NULL;
}

void objstore_refresh(obj_t *obj)
{
    char path[2 * OBJ_NAME_MAX + 8];
    struct stat st;
    if (objstore_path(obj, path, sizeof(path)) && stat(path, &st) == 0) {
        obj->size = obj->is_dir ? 0 : (uint32_t)st.st_size;
        obj->mtime = st.st_mtime;
    }
}

// Indexe un dossier. Les temporaires sont supprimes, les noms trop longs ignores.
static void scan_dir(const char *path, uint32_t parent)
{
    DIR *dir = opendir(path);
    if (!dir) {
        return;
    }
    struct dirent *e;
    while ((e = readdir(dir)) != NULL) {
        char full[2 * OBJ_NAME_MAX + 8];
        if (snprintf(full, sizeof(full), "%s/%s", path, e->d_name) >= (int)sizeof(full)) {
            continue;
        }
        const bool is_dir = e->d_type == DT_DIR;
        if (is_tmp_name(e->d_name)) {
            if (!is_dir) {
                ESP_LOGW(TAG, "temporaire supprime : %s", full);
                unlink(full);
            }
            continue;
        }
        if (strcmp(e->d_name, OBJ_DB_NAME) == 0) {
            continue;
        }
        if (!objstore_name_ok(e->d_name) || (is_dir && parent != 0)) {
            ESP_LOGW(TAG, "ignore : %s", full);
            continue;
        }
        obj_t *o = objstore_add(0, parent, e->d_name, is_dir);
        if (o) {
            objstore_refresh(o);
        }
    }
    closedir(dir);
}

void objstore_init(void)
{
    s_lock = xSemaphoreCreateRecursiveMutex();
    scan_dir(STORAGE_ROOT, 0);
    // Deuxieme passe : contenu des dossiers de premier niveau.
    for (int i = 0; i < OBJ_MAX; i++) {
        if (s_objs[i].handle && s_objs[i].is_dir && s_objs[i].parent == 0) {
            char path[OBJ_NAME_MAX + 8];
            const uint32_t handle = s_objs[i].handle;
            snprintf(path, sizeof(path), STORAGE_ROOT "/%s", s_objs[i].name);
            scan_dir(path, handle);
        }
    }
    int n = 0, it = 0;
    while (objstore_next(&it)) {
        n++;
    }
    ESP_LOGI(TAG, "%d objet(s) indexes", n);
}
