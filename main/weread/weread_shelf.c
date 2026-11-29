/*
 * SPDX-FileCopyrightText: 2026 kiikoread
 * SPDX-License-Identifier: LicenseRef-Kiikoread-Personal-Study-1.0
 * 中文：账号隔离的 E-Ink 2.1.2 流式书架事务与离线读取；由单一微信读书工作线程调用。
 * English: Account-bound E-Ink 2.1.2 streaming shelf transactions and offline reads, called by one WeRead worker.
 */
// 网络和缓存按体积优化，保留双板原应用分区。/ Optimize network/cache code for size within the original app slots.
#if defined(ESP_PLATFORM) && defined(__GNUC__) && !defined(__clang__) && !(defined(KIIKO_BOARD_METALIO47) && KIIKO_BOARD_METALIO47)
#pragma GCC optimize ("Os")
#endif
#include "weread_shelf.h"
#include "weread_client.h"
#include "weread_store.h"
#include "weread_auth.h"
#include "esp_log.h"
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

_Static_assert(sizeof(weread_shelf_item_t) < 512, "weread_shelf_item_t budget");

static uint16_t clamp_u16(uint64_t v) { return v > UINT16_MAX ? UINT16_MAX : (uint16_t)v; }

static cJSON *s_shelf;
static cJSON **s_shelf_index;
static uint64_t s_checked_at, s_checked_key;
static size_t s_sync_done, s_sync_total, s_sync_skipped;
static bool s_counts_dirty;

#define SHELF_HASH_SLOTS 2048u
#define SHELF_HASH_TOMB ((cJSON *)(uintptr_t)1)
static cJSON *books(cJSON *s) { return cJSON_GetObjectItemCaseSensitive(s, "books"); }
static const char *item_id(const cJSON *v) {
    return cJSON_IsString(v) ? v->valuestring : wr_string(v, "bookId");
}
static uint32_t id_hash(const char *id) {
    uint32_t hash = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)id; *p; ++p) hash = (hash ^ *p) * 16777619u;
    return hash;
}
static cJSON *find(cJSON *array, const char *id) {
    cJSON *v;
    cJSON_ArrayForEach(v, array) {
        const char *s = item_id(v);
        if (s && !strcmp(s, id)) return v;
    }
    return NULL;
}
static cJSON **obj_idx_slot(cJSON **idx, const char *id, bool for_insert) {
    if (!idx || !id) return NULL;
    size_t slot = id_hash(id) & (SHELF_HASH_SLOTS - 1u), tomb = SHELF_HASH_SLOTS;
    for (size_t step = 0; step < SHELF_HASH_SLOTS; ++step, slot = (slot + 1u) & (SHELF_HASH_SLOTS - 1u)) {
        if (!idx[slot]) return for_insert ? &idx[tomb < SHELF_HASH_SLOTS ? tomb : slot] : NULL;
        if (idx[slot] == SHELF_HASH_TOMB) { if (tomb == SHELF_HASH_SLOTS) tomb = slot; continue; }
        const char *s = item_id(idx[slot]);
        if (s && !strcmp(s, id)) return &idx[slot];
    }
    return (for_insert && tomb < SHELF_HASH_SLOTS) ? &idx[tomb] : NULL;
}
static inline cJSON *obj_idx_find(cJSON *const *idx, const char *id) {
    cJSON **p = obj_idx_slot((cJSON **)idx, id, false);
    return p ? *p : NULL;
}
static inline void obj_idx_put(cJSON **idx, cJSON *node) {
    const char *id = node ? item_id(node) : NULL;
    cJSON **p = id ? obj_idx_slot(idx, id, true) : NULL;
    if (p) *p = node;
}
static inline void obj_idx_del(cJSON **idx, const char *id) {
    cJSON **p = obj_idx_slot(idx, id, false);
    if (p) *p = SHELF_HASH_TOMB;
}
static cJSON **obj_idx_build(cJSON *array) {
    if (!cJSON_IsArray(array) || !array->child) return NULL;
    cJSON **idx = wr_alloc(SHELF_HASH_SLOTS * sizeof(*idx));
    if (!idx) return NULL;
    cJSON *v;
    cJSON_ArrayForEach(v, array) obj_idx_put(idx, v);
    return idx;
}
static void shelf_index_rebuild(void) {
    free(s_shelf_index);
    cJSON *array = wr_owner_matches(s_shelf) ? books(s_shelf) : NULL;
    s_shelf_index = array ? obj_idx_build(array) : NULL;
}
static cJSON *find_shelf(const char *id) {
    if (!s_shelf || !id) return NULL;
    cJSON *array = books(s_shelf);
    return s_shelf_index ? obj_idx_find(s_shelf_index, id) : find(array, id);
}
static inline cJSON *find_maybe(cJSON *array, cJSON *const *idx, const char *id) {
    return idx ? obj_idx_find(idx, id) : find(array, id);
}
static void remove_id_idx(cJSON *array, cJSON **idx, const char *id) {
    cJSON *v = find_maybe(array, idx, id);
    if (v) {
        if (idx) obj_idx_del(idx, id);
        cJSON_Delete(cJSON_DetachItemViaPointer(array, v));
    }
}
static void remove_id(cJSON *array, const char *id) {
    remove_id_idx(array, NULL, id);
}
static bool readable_format(const char *f) {
    return !f || !*f || !strcasecmp(f, "epub") || !strcasecmp(f, "txt");
}
static bool readable_id(const char *id) {
    return wr_valid_id(id) && strncmp(id, "MP_WXS_", 7) != 0;
}
static bool readable(const cJSON *v) {
    const char *id = item_id(v);
    uint64_t type = 0;
    if (wr_uint(v, "type", &type) && type != 0) return false;
    return readable_id(id) && readable_format(wr_string(v, "format"));
}
static uint64_t number(const cJSON *o, const char *key);
static esp_err_t apply_book_fields(cJSON *dst, const cJSON *v) {
    uint64_t new_ver = number(v, "bookVersion");
    if (!new_ver) new_ver = number(v, "version");
    bool version_changed = new_ver && number(dst, "bookVersion") != new_ver;
    // 缓存阅读实际使用的完整字段，兼容 E-Ink 2.1.2 的 version/bookVersion 并跳过简介等大字段。
    // Keep reader fields, normalizing version->bookVersion while skipping large unused fields like intro.
    const char *fields[]={"bookId","title","author","cover","format","bookVersion","totalWords","readUpdateTime","updateTime","readingProgress"};
    for(unsigned i=0;i<sizeof(fields)/sizeof(*fields);++i){
        const cJSON *field=cJSON_GetObjectItemCaseSensitive(v,fields[i]);
        if(!field&&!strcmp(fields[i],"bookVersion"))field=cJSON_GetObjectItemCaseSensitive(v,"version");
        if(field&&!wr_set_copy(dst,fields[i],field))return ESP_ERR_NO_MEM;
    }
    if (version_changed) {
        cJSON_DeleteItemFromObjectCaseSensitive(dst, "cachedChapters");
        cJSON_DeleteItemFromObjectCaseSensitive(dst, "totalChapters");
    }
    return ESP_OK;
}
static cJSON *ensure_owned(cJSON *array, cJSON **idx, cJSON *node) {
    if (!node || !(node->type & cJSON_IsReference)) return node;
    const char *id = item_id(node);
    cJSON *copy = wr_dup_json(node);
    if (!copy) return NULL;
    if (idx && id) obj_idx_del(idx, id);
    cJSON_ReplaceItemViaPointer(array, node, copy);
    if (idx) obj_idx_put(idx, copy);
    return copy;
}
static cJSON *clone_shelf_shallow(const cJSON *src) {
    cJSON *dst = src ? cJSON_Duplicate(src, false) : cJSON_CreateObject();
    if (!dst) return NULL;
    for (const cJSON *c = src ? src->child : NULL; c; c = c->next) {
        if (c->string && !strcmp(c->string, "books") && cJSON_IsArray(c)) {
            cJSON *arr = cJSON_AddArrayToObject(dst, "books");
            if (!arr) { cJSON_Delete(dst); return NULL; }
            cJSON *v;
            cJSON_ArrayForEach(v, c) {
                if (!cJSON_AddItemReferenceToArray(arr, v)) { cJSON_Delete(dst); return NULL; }
            }
        } else if (c->string && !wr_set_copy(dst, c->string, c)) {
            cJSON_Delete(dst);
            return NULL;
        }
    }
    return dst;
}
static void commit_shelf_tree(cJSON *next) {
    cJSON *w;
    cJSON_ArrayForEach(w, books(next)) {
        if (w->type & cJSON_IsReference) {
            cJSON *orig = find_shelf(item_id(w));
            if (orig && orig->child == w->child) orig->child = NULL;
            w->type &= ~cJSON_IsReference;
        }
    }
    cJSON_Delete(s_shelf);
    s_shelf = next;
    s_checked_at = s_checked_key = 0;
    s_counts_dirty = false;
    shelf_index_rebuild();
}
static esp_err_t merge_book_idx(cJSON *array, cJSON **idx, const cJSON *v) {
    const char *id = item_id(v);
    if (!cJSON_IsObject(v) || !wr_valid_id(id)) return ESP_ERR_INVALID_RESPONSE;
    if (!readable(v)) { remove_id_idx(array, idx, id); return ESP_OK; }
    cJSON *old = find_maybe(array, idx, id);
    if (!old) {
        cJSON *copy = cJSON_CreateObject();
        if (!copy) return ESP_ERR_NO_MEM;
        if (!cJSON_AddItemToArray(array, copy)) { cJSON_Delete(copy); return ESP_ERR_NO_MEM; }
        old = copy;
    } else {
        old = ensure_owned(array, idx, old);
        if (!old) return ESP_ERR_NO_MEM;
    }
    esp_err_t err = apply_book_fields(old, v);
    if (err == ESP_OK && idx) obj_idx_put(idx, old);
    return err;
}
static esp_err_t merge_book(cJSON *array, const cJSON *v) {
    return merge_book_idx(array, NULL, v);
}
static esp_err_t apply_progress_entry(cJSON *array, const cJSON *v) {
    const char *id = item_id(v);
    if (!cJSON_IsObject(v) || !wr_valid_id(id)) return ESP_ERR_INVALID_RESPONSE;
    cJSON *b = find(array, id);
    if (!b) return ESP_OK;
    if (!wr_set_copy(b, "readingProgress", v)) return ESP_ERR_NO_MEM;
    const cJSON *t = cJSON_GetObjectItemCaseSensitive(v, "updateTime");
    if (t && !wr_set_copy(b, "readUpdateTime", t)) return ESP_ERR_NO_MEM;
    return ESP_OK;
}
static uint64_t number(const cJSON *o, const char *key) {
    uint64_t v = 0; wr_uint(o, key, &v); return v;
}
static int compare(const void *a, const void *b) {
    const cJSON *x = *(const cJSON *const *)a, *y = *(const cJSON *const *)b;
    uint64_t xt = number(x, "readUpdateTime"), yt = number(y, "readUpdateTime");
    if (xt != yt) return xt > yt ? -1 : 1;
    xt = number(x, "updateTime"); yt = number(y, "updateTime");
    return xt != yt ? (xt > yt ? -1 : 1) : strcmp(item_id(x), item_id(y));
}
static int compare_id(const void *a, const void *b) {
    return strcmp(item_id(*(const cJSON *const *)a), item_id(*(const cJSON *const *)b));
}
static esp_err_t validate_books(cJSON *array) {
    size_t count = (size_t)cJSON_GetArraySize(array), i = 0;
    if (count > WEREAD_SHELF_LIMIT) return ESP_ERR_INVALID_RESPONSE;
    if (!count) return ESP_OK;
    cJSON **items = wr_alloc(count * sizeof(*items));
    if (!items) return ESP_ERR_NO_MEM;
    esp_err_t err = ESP_OK; cJSON *v;
    cJSON_ArrayForEach(v, array) {
        if (!cJSON_IsObject(v) || !wr_valid_id(item_id(v)) || !readable(v)) { err = ESP_ERR_INVALID_RESPONSE; break; }
        items[i++] = v;
    }
    if (err == ESP_OK) {
        qsort(items, count, sizeof(*items), compare_id);
        for (i = 1; i < count; ++i) {
            if (!compare_id(&items[i - 1], &items[i])) { err = ESP_ERR_INVALID_RESPONSE; break; }
        }
    }
    free(items);
    return err;
}
static void relink_array(cJSON *array, cJSON *const *ptrs, size_t n) {
    if (!array) return;
    if (!n) { array->child = NULL; return; }
    array->child = ptrs[0];
    for (size_t i = 0; i < n; ++i) {
        ptrs[i]->next = (i + 1u < n) ? ptrs[i + 1u] : NULL;
        ptrs[i]->prev = (i > 0u) ? ptrs[i - 1u] : ptrs[n - 1u];
    }
}
static esp_err_t sort_shelf(cJSON *s) {
    cJSON *array = books(s);
    size_t n = (size_t)cJSON_GetArraySize(array);
    if (n <= 1u) return ESP_OK;
    cJSON **ptrs = wr_alloc_raw(n * sizeof(*ptrs));
    if (!ptrs) return ESP_ERR_NO_MEM;
    size_t i = 0; bool sorted = true;
    cJSON *v;
    cJSON_ArrayForEach(v, array) {
        ptrs[i] = v;
        if (i > 0u && compare(&ptrs[i - 1u], &ptrs[i]) > 0) sorted = false;
        ++i;
    }
    if (!sorted) {
        qsort(ptrs, n, sizeof(*ptrs), compare);
        relink_array(array, ptrs, n);
    }
    free(ptrs);
    return ESP_OK;
}
static esp_err_t shelf_path(char *out, size_t cap) {
    int n = snprintf(out, cap, "%s/shelf.json", weread_auth_get_storage_root());
    return n >= 0 && (size_t)n < cap ? ESP_OK : ESP_ERR_INVALID_SIZE;
}
static esp_err_t persist(cJSON *s) {
    char path[512];
    esp_err_t err = shelf_path(path, sizeof(path));
    if (err == ESP_OK) err = wr_write_json(path, s);
    if (err == ESP_OK && s == s_shelf) s_counts_dirty = false;
    return err;
}
void weread_shelf_sync_discard(void) {
    // 单次流式同步不滞留中间响应对象；仅清零可见状态。/ Single-shot streaming sync retains no intermediate DOM response.
}
bool weread_shelf_sync_pending(void) { return false; }
void weread_shelf_sync_progress(size_t *done, size_t *total, size_t *skipped) {
    if (done) *done = s_sync_done;
    if (total) *total = s_sync_total;
    if (skipped) *skipped = s_sync_skipped;
}
void weread_shelf_clear(void) { WR_GUARD;
    weread_shelf_sync_discard();
    cJSON_Delete(s_shelf);
    s_shelf = NULL;
    free(s_shelf_index);
    s_shelf_index = NULL;
    s_checked_at = s_checked_key = 0;
    s_sync_done = s_sync_total = s_sync_skipped = 0;
    s_counts_dirty = false;
}
size_t weread_shelf_count(void) { WR_GUARD;
    return wr_owner_matches(s_shelf) ? (size_t)cJSON_GetArraySize(books(s_shelf)) : 0;
}
uint64_t weread_shelf_synckey(void) { WR_GUARD;
    return wr_owner_matches(s_shelf) ? number(s_shelf, "synckey") : 0;
}
bool weread_shelf_cache_fresh(uint64_t now) { WR_GUARD;
    if (now > INT64_MAX || !wr_owner_matches(s_shelf) ||
        cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(s_shelf, "syncPending"))) return false;
    uint64_t checked = number(s_shelf, "checkedAt");
    if (checked > now) checked = 0;
    if (s_checked_key == weread_shelf_synckey() && s_checked_at <= now && s_checked_at > checked) checked = s_checked_at;
    return checked >= 1700000000 && now >= checked && now - checked < 300;
}
static esp_err_t checked_path(char *path, size_t cap) {
    int n = snprintf(path, cap, "%s/shelf-check.json", weread_auth_get_storage_root());
    return n >= 0 && (size_t)n < cap ? ESP_OK : ESP_ERR_INVALID_SIZE;
}
static void load_checked(void) {
    char path[544]; if (checked_path(path, sizeof(path) - 10) != ESP_OK) return;
    time_t current = time(NULL); if (current < 1700000000) return;
    size_t base = strlen(path); uint64_t now = (uint64_t)current, key = weread_shelf_synckey();
    if (!key) return;
    for (unsigned previous = 0; previous < 2; ++previous) {
        if (previous) strcpy(path + base, ".previous");
        FILE *f = fopen(path, "rb"); if (!f) continue;
        char text[256]; size_t n = fread(text, 1, sizeof(text) - 1, f);
        bool ok = n && fgetc(f) == EOF && !ferror(f); if (fclose(f)) ok = false;
        if (!ok) continue;
        text[n] = 0; cJSON *o = wr_parse_json(text, n + 1);
        uint64_t stamp = number(o, "checkedAt");
        if (wr_owner_matches(o) && number(o, "synckey") == key && stamp >= 1700000000 && stamp <= now && stamp > s_checked_at) {
            s_checked_at = stamp; s_checked_key = key;
        }
        cJSON_Delete(o);
    }
}
static esp_err_t save_checked(uint64_t key) {
    time_t current = time(NULL); if (current < 1700000000) return ESP_OK;
    uint64_t now = (uint64_t)current;
    cJSON *o = cJSON_CreateObject(); char path[512]; esp_err_t err = ESP_ERR_NO_MEM;
    if (o && wr_set_owner(o) && cJSON_AddNumberToObject(o, "synckey", (double)key) &&
        cJSON_AddNumberToObject(o, "checkedAt", (double)now)) {
        err = checked_path(path, sizeof(path));
        if (err == ESP_OK) err = wr_write_json(path, o);
    }
    cJSON_Delete(o);
    if (err == ESP_OK) { s_checked_at = now; s_checked_key = key; }
    return err;
}

uint64_t weread_cover_key(const char *id, const char *url) { WR_GUARD;
    const weread_auth_session_t *session = weread_auth_get_current_session();
    uint64_t key = UINT64_C(14695981039346656037);
    const char *parts[] = {session ? session->vid : "", id ? id : "", url ? url : "", "gray-v1-176x240"};
    for (unsigned i = 0; i < sizeof(parts) / sizeof(*parts); ++i) {
        const unsigned char *p = (const unsigned char *)parts[i];
        do { key = (key ^ *p) * UINT64_C(1099511628211); } while (*p++);
    }
    return key;
}
esp_err_t weread_cover_cache_path(const char *id,const char *kind,char *path,size_t cap){WR_GUARD;
    if(!wr_owner_matches(s_shelf)||!wr_valid_id(id)||!kind||
       (strcmp(kind,"img")&&strcmp(kind,"gray")&&strcmp(kind,"failed")))return ESP_ERR_INVALID_ARG;
    const cJSON *book=find_shelf(id);if(!book)return ESP_ERR_NOT_FOUND;
    char leaf[64];snprintf(leaf,sizeof(leaf),"cover-%016" PRIx64 ".%s",weread_cover_key(id,wr_string(book,"cover")),kind);
    return wr_cache_path(id,leaf,path,cap);
}
bool weread_cover_is_original(const char *id,const char *url){WR_GUARD;
    const char *raw=wr_owner_matches(s_shelf)?wr_string(find_shelf(id),"cover"):NULL;
    if(!raw||!url||strncmp(url,"https://",8))return false;
    if(!strncmp(raw,"http://",7))raw+=7;
    else if(!strncmp(raw,"https://",8))raw+=8;
    else return false;
    return !strcmp(raw, url + 8);
}
static bool decode(const cJSON *b, weread_book_t *out) {
    if (!b || !out) return false;
    memset(out, 0, sizeof(*out));
    wr_copy(out->book_id, sizeof(out->book_id), item_id(b));
    const char *keys[] = {"title", "author", "cover", "format"};
    char *dest[] = {out->title, out->author, out->cover, out->format};
    size_t caps[] = {sizeof(out->title), sizeof(out->author), sizeof(out->cover), sizeof(out->format)};
    for (size_t i = 0; i < 4; ++i) {
        const char *v = wr_string(b, keys[i]);
        if (v) wr_display_copy(dest[i], caps[i], v);
    }
    out->book_version = (uint32_t)number(b, "bookVersion");
    if (!out->book_version) out->book_version = (uint32_t)number(b, "version");
    for (char *p = out->format; *p; ++p) if (*p >= 'A' && *p <= 'Z') *p += 'a' - 'A';
    out->total_words = (uint32_t)number(b, "totalWords");
    out->read_update_time = number(b, "readUpdateTime");
    out->update_time = number(b, "updateTime");
    out->progress = (uint32_t)number(cJSON_GetObjectItemCaseSensitive(b, "readingProgress"), "progress");
    return true;
}
bool weread_shelf_get(size_t i, weread_book_t *out) { WR_GUARD;
    return i < weread_shelf_count() && decode(cJSON_GetArrayItem(books(s_shelf), (int)i), out);
}
esp_err_t weread_shelf_snapshot(weread_shelf_item_t **out,size_t *count){WR_GUARD;
    if(!out||!count)return ESP_ERR_INVALID_ARG;
    *out=NULL;*count=weread_shelf_count();if(!*count)return ESP_OK;
    weread_shelf_item_t *items=wr_alloc(*count*sizeof(*items));
    if(!items){*count=0;return ESP_ERR_NO_MEM;}
    size_t i=0;cJSON *book;
    cJSON_ArrayForEach(book,books(s_shelf)){
        weread_shelf_item_t *item=&items[i++];const char *id=item_id(book),*url=wr_string(book,"cover");
        if(!wr_valid_id(id)){free(items);*count=0;return ESP_ERR_INVALID_RESPONSE;}
        wr_copy(item->book_id,sizeof(item->book_id),id);wr_display_copy(item->title,sizeof(item->title),wr_string(book,"title"));
        wr_display_copy(item->author,sizeof(item->author),wr_string(book,"author"));item->has_cover=url&&*url;
        item->read_update_time=number(book,"readUpdateTime");item->update_time=number(book,"updateTime");
        item->chapter_index=(uint32_t)number(cJSON_GetObjectItemCaseSensitive(book,"readingProgress"),"chapterIdx");
        item->cover_key=weread_cover_key(id,url);item->progress=(uint32_t)number(cJSON_GetObjectItemCaseSensitive(book,"readingProgress"),"progress");
        item->cached_chapters=clamp_u16(number(book,"cachedChapters"));
        item->total_chapters=clamp_u16(number(book,"totalChapters"));
        if(item->total_chapters>0&&item->cached_chapters>item->total_chapters)item->cached_chapters=item->total_chapters;
    }
    *out = items;
    return ESP_OK;
}
bool weread_shelf_find(const char *id, weread_book_t *out) { WR_GUARD;
    return wr_valid_id(id) && wr_owner_matches(s_shelf) && decode(find_shelf(id), out);
}
uint32_t weread_shelf_book_version(const char *id) { WR_GUARD;
    if (!wr_valid_id(id) || !wr_owner_matches(s_shelf)) return 0;
    const cJSON *b = find_shelf(id);
    uint32_t v = (uint32_t)number(b, "bookVersion");
    return v ? v : (uint32_t)number(b, "version");
}
esp_err_t weread_shelf_set_version(const char *id,uint32_t version){WR_GUARD;
    cJSON *book=wr_valid_id(id)&&wr_owner_matches(s_shelf)?find_shelf(id):NULL;
    if(!book)return ESP_ERR_NOT_FOUND;
    if(!version||number(book,"bookVersion")==version)return ESP_OK;
    cJSON *value=cJSON_CreateNumber(version);if(!value)return ESP_ERR_NO_MEM;
    cJSON *old=cJSON_DetachItemFromObjectCaseSensitive(book,"bookVersion");
    cJSON *old_c=cJSON_DetachItemFromObjectCaseSensitive(book,"cachedChapters");
    cJSON *old_t=cJSON_DetachItemFromObjectCaseSensitive(book,"totalChapters");
    cJSON_AddItemToObjectCS(book,"bookVersion",value);
    esp_err_t err=persist(s_shelf);
    // 持续OOM时恢复旧节点也不能分配key。/ Restoring the old node must not allocate a key during persistent OOM.
    if(err!=ESP_OK){
        cJSON_DeleteItemFromObject(book,"bookVersion");
        if(old)cJSON_AddItemToObjectCS(book,"bookVersion",old);
        if(old_c)cJSON_AddItemToObjectCS(book,"cachedChapters",old_c);
        if(old_t)cJSON_AddItemToObjectCS(book,"totalChapters",old_t);
    }else{cJSON_Delete(old);cJSON_Delete(old_c);cJSON_Delete(old_t);}
    return err;
}
esp_err_t weread_shelf_set_format(const char *id,const char *format){WR_GUARD;
    cJSON *book=wr_valid_id(id)&&wr_owner_matches(s_shelf)?find_shelf(id):NULL;
    if(!book)return ESP_ERR_NOT_FOUND;
    if(!format||(strcmp(format,"epub")!=0&&strcmp(format,"txt")!=0))return ESP_OK;
    const char *cur=wr_string(book,"format");
    if(cur&&!strcmp(cur,format))return ESP_OK;
    cJSON *value=cJSON_CreateString(format);if(!value)return ESP_ERR_NO_MEM;
    cJSON *old=cJSON_DetachItemFromObjectCaseSensitive(book,"format");
    cJSON_AddItemToObjectCS(book,"format",value);
    esp_err_t err=persist(s_shelf);
    if(err!=ESP_OK){
        cJSON_DeleteItemFromObjectCaseSensitive(book,"format");
        if(old)cJSON_AddItemToObjectCS(book,"format",old);
    }else{cJSON_Delete(old);}
    return err;
}
bool weread_shelf_get_chapter_counts(const char *book_id, uint16_t *cached, uint16_t *total) { WR_GUARD;
    if (cached) *cached = 0;
    if (total) *total = 0;
    if (!wr_valid_id(book_id) || !wr_owner_matches(s_shelf)) return false;
    cJSON *book = find_shelf(book_id);
    if (!book) return false;
    uint16_t c = clamp_u16(number(book, "cachedChapters"));
    uint16_t t = clamp_u16(number(book, "totalChapters"));
    if (t > 0 && c > t) c = t;
    if (cached) *cached = c;
    if (total) *total = t;
    return true;
}
static esp_err_t set_chapter_counts_locked(const char *book_id, uint16_t cached, uint16_t total,
    bool persist_now, bool *changed_out) {
    if (changed_out) *changed_out = false;
    if (!wr_valid_id(book_id)) return ESP_ERR_INVALID_ARG;
    if (!wr_owner_matches(s_shelf)) return ESP_ERR_INVALID_STATE;
    cJSON *book = find_shelf(book_id);
    if (!book) return ESP_ERR_NOT_FOUND;
    if (total > 0 && cached > total) cached = total;
    if (number(book, "cachedChapters") == cached && number(book, "totalChapters") == total) {
        return (persist_now && s_counts_dirty) ? persist(s_shelf) : ESP_OK;
    }
    cJSON *nc = cJSON_CreateNumber(cached);
    cJSON *nt = cJSON_CreateNumber(total);
    if (!nc || !nt) {
        cJSON_Delete(nc);
        cJSON_Delete(nt);
        return ESP_ERR_NO_MEM;
    }
    cJSON *old_c = cJSON_DetachItemFromObjectCaseSensitive(book, "cachedChapters");
    cJSON *old_t = cJSON_DetachItemFromObjectCaseSensitive(book, "totalChapters");
    cJSON_AddItemToObjectCS(book, "cachedChapters", nc);
    cJSON_AddItemToObjectCS(book, "totalChapters", nt);
    esp_err_t err = persist_now ? persist(s_shelf) : ESP_OK;
    if (err != ESP_OK) {
        cJSON_DeleteItemFromObjectCaseSensitive(book, "cachedChapters");
        cJSON_DeleteItemFromObjectCaseSensitive(book, "totalChapters");
        if (old_c) cJSON_AddItemToObjectCS(book, "cachedChapters", old_c);
        if (old_t) cJSON_AddItemToObjectCS(book, "totalChapters", old_t);
    } else {
        cJSON_Delete(old_c);
        cJSON_Delete(old_t);
        if (!persist_now) s_counts_dirty = true;
        if (changed_out) *changed_out = true;
    }
    return err;
}
esp_err_t weread_shelf_set_chapter_counts(const char *book_id, uint16_t cached, uint16_t total) { WR_GUARD;
    return set_chapter_counts_locked(book_id, cached, total, true, NULL);
}
esp_err_t weread_shelf_set_chapter_counts_mem(const char *book_id, uint16_t cached, uint16_t total, bool *changed) { WR_GUARD;
    return set_chapter_counts_locked(book_id, cached, total, false, changed);
}
esp_err_t weread_shelf_flush_counts(void) { WR_GUARD;
    if (!s_counts_dirty) return ESP_OK;
    if (!wr_owner_matches(s_shelf)) { s_counts_dirty = false; return ESP_OK; }
    return persist(s_shelf);
}
esp_err_t weread_shelf_save(void) { WR_GUARD;
    return wr_owner_matches(s_shelf) ? persist(s_shelf) : ESP_ERR_INVALID_STATE;
}
esp_err_t weread_shelf_load(void) { WR_GUARD;
    char path[512];
    esp_err_t err = shelf_path(path, sizeof(path));
    cJSON *s = NULL;
    if (err == ESP_OK) err = wr_read_json(path, &s);
    cJSON *array = books(s);
    if (err == ESP_OK && (!wr_owner_matches(s) || !cJSON_IsArray(array) ||
        !wr_uint(s, "synckey", NULL) || cJSON_GetArraySize(array) > WEREAD_SHELF_LIMIT)) {
        err = ESP_ERR_INVALID_RESPONSE;
    }
    if (err == ESP_OK) err = validate_books(array);
    if (err == ESP_OK) err = sort_shelf(s);
    if (err == ESP_OK) { weread_shelf_clear(); s_shelf = s; s_counts_dirty = false; shelf_index_rebuild(); load_checked(); }
    else cJSON_Delete(s);
    return err;
}

/* ---- 零 DOM 流式 JSON 扫描器（针对完整 /shelf/sync 控制 PSRAM 峰值）------ */
/* ---- Zero-DOM streaming JSON scanner for bounded PSRAM on full /shelf/sync */

typedef struct {
    FILE *file;
    const char *mem;
    size_t mem_len, mem_pos;
    uint8_t buf[4096];
    size_t buf_pos, buf_len;
    bool eof, io_err;
} wr_jstream_t;

static int js_peek(wr_jstream_t *s) {
    if (s->io_err || s->eof) return -1;
    if (s->mem) {
        if (s->mem_pos >= s->mem_len) { s->eof = true; return -1; }
        return (unsigned char)s->mem[s->mem_pos];
    }
    if (s->buf_pos >= s->buf_len) {
        s->buf_len = fread(s->buf, 1, sizeof(s->buf), s->file);
        s->buf_pos = 0;
        if (!s->buf_len) {
            if (ferror(s->file)) s->io_err = true;
            s->eof = true;
            return -1;
        }
    }
    return s->buf[s->buf_pos];
}

static int js_get(wr_jstream_t *s) {
    int c = js_peek(s);
    if (c < 0) return -1;
    if (s->mem) ++s->mem_pos;
    else ++s->buf_pos;
    return c;
}
static int js_skip_ws(wr_jstream_t *s) {
    for (;;) {
        int c = js_peek(s);
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') { (void)js_get(s); continue; }
        return c;
    }
}

static int hex_val(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool js_read_u16_hex(wr_jstream_t *s, uint16_t *out) {
    uint16_t v = 0;
    for (int i = 0; i < 4; ++i) {
        int c = js_get(s), d = hex_val(c);
        if (d < 0) return false;
        v = (uint16_t)((v << 4) | (uint16_t)d);
    }
    *out = v;
    return true;
}

static void append_utf8(char *out, size_t cap, size_t *pos, uint32_t cp, bool *trunc) {
    char tmp[4];
    size_t n = 0;
    if (cp <= 0x7Fu) { tmp[0] = (char)cp; n = 1; }
    else if (cp <= 0x7FFu) {
        tmp[0] = (char)(0xC0u | (cp >> 6));
        tmp[1] = (char)(0x80u | (cp & 0x3Fu));
        n = 2;
    } else if (cp <= 0xFFFFu) {
        tmp[0] = (char)(0xE0u | (cp >> 12));
        tmp[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        tmp[2] = (char)(0x80u | (cp & 0x3Fu));
        n = 3;
    } else {
        tmp[0] = (char)(0xF0u | (cp >> 18));
        tmp[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
        tmp[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        tmp[3] = (char)(0x80u | (cp & 0x3Fu));
        n = 4;
    }
    if (!out || !cap) return;
    if (*pos + n >= cap) { *trunc = true; return; }
    memcpy(out + *pos, tmp, n);
    *pos += n;
}

static bool js_read_string(wr_jstream_t *s, char *out, size_t cap, bool *trunc) {
    if (trunc) *trunc = false;
    if (js_skip_ws(s) != '"') return false;
    (void)js_get(s);
    size_t pos = 0;
    bool dummy = false;
    bool *tr = trunc ? trunc : &dummy;
    for (;;) {
        int c = js_get(s);
        if (c < 0 || (c < 0x20)) return false;
        if (c == '"') {
            if (out && cap) out[pos < cap ? pos : cap - 1] = '\0';
            return true;
        }
        if (c == '\\') {
            int e = js_get(s);
            if (e < 0) return false;
            if (e == '"' || e == '\\' || e == '/') {
                append_utf8(out, cap, &pos, (uint32_t)e, tr);
            } else if (e == 'b') { append_utf8(out, cap, &pos, '\b', tr); }
            else if (e == 'f') { append_utf8(out, cap, &pos, '\f', tr); }
            else if (e == 'n') { append_utf8(out, cap, &pos, '\n', tr); }
            else if (e == 'r') { append_utf8(out, cap, &pos, '\r', tr); }
            else if (e == 't') { append_utf8(out, cap, &pos, '\t', tr); }
            else if (e == 'u') {
                uint16_t hi = 0;
                if (!js_read_u16_hex(s, &hi)) return false;
                uint32_t cp = hi;
                if (hi >= 0xD800u && hi <= 0xDBFFu && js_peek(s) == '\\') {
                    // 仅当紧随 \uDCxx 低代理时合并代理对。/ Combine surrogate pair when followed by \uDCxx.
                    (void)js_get(s);
                    if (js_get(s) != 'u') return false;
                    uint16_t lo = 0;
                    if (!js_read_u16_hex(s, &lo)) return false;
                    if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                        cp = 0x10000u + (((uint32_t)(hi - 0xD800u) << 10) | (uint32_t)(lo - 0xDC00u));
                    } else {
                        append_utf8(out, cap, &pos, cp, tr);
                        cp = lo;
                    }
                }
                append_utf8(out, cap, &pos, cp, tr);
            } else {
                return false;
            }
        } else {
            if (out && cap) {
                if (pos + 1u < cap) out[pos++] = (char)c;
                else *tr = true;
            }
        }
    }
}

static bool js_read_number_token(wr_jstream_t *s, char *tok, size_t cap) {
    int c = js_skip_ws(s);
    size_t pos = 0, seen = 0;
    if (c == '-') {
        if (tok && pos + 1u < cap) tok[pos++] = (char)c;
        (void)js_get(s);
    }
    int d0 = js_peek(s);
    if (d0 < '0' || d0 > '9') return false;
    while ((c = js_peek(s)) != -1) {
        if ((c >= '0' && c <= '9') || c == '.' || c == 'e' || c == 'E' || c == '+' || c == '-') {
            if (tok && pos + 1u < cap) tok[pos++] = (char)c;
            ++seen;
            (void)js_get(s);
        } else {
            break;
        }
    }
    if (tok && cap) tok[pos] = '\0';
    return seen > 0;
}

static bool js_read_u64(wr_jstream_t *s, uint64_t *out, bool *is_uint) {
    char tok[48] = {0};
    if (!js_read_number_token(s, tok, sizeof(tok))) return false;
    if (is_uint) *is_uint = false;
    if (tok[0] == '-' || strpbrk(tok, ".eE")) return true;
    errno = 0;
    char *end = NULL;
    unsigned long long v = strtoull(tok, &end, 10);
    if (errno == 0 && end && *end == '\0') {
        if (out) *out = (uint64_t)v;
        if (is_uint) *is_uint = true;
    }
    return true;
}

static bool js_expect_lit(wr_jstream_t *s, const char *lit) {
    for (size_t i = 0; lit[i]; ++i) {
        if (js_get(s) != (unsigned char)lit[i]) return false;
    }
    return true;
}

static bool js_skip_value(wr_jstream_t *s, int depth) {
    if (depth > 32) return false;
    int c = js_skip_ws(s);
    if (c < 0) return false;
    if (c == '"') return js_read_string(s, NULL, 0, NULL);
    if (c == 't') return js_expect_lit(s, "true");
    if (c == 'f') return js_expect_lit(s, "false");
    if (c == 'n') return js_expect_lit(s, "null");
    if (c == '-' || (c >= '0' && c <= '9')) return js_read_number_token(s, NULL, 0);
    if (c == '{') {
        (void)js_get(s);
        if (js_skip_ws(s) == '}') { (void)js_get(s); return true; }
        for (;;) {
            if (!js_read_string(s, NULL, 0, NULL) || js_skip_ws(s) != ':') return false;
            (void)js_get(s);
            if (!js_skip_value(s, depth + 1)) return false;
            int sep = js_skip_ws(s);
            if (sep == '}') { (void)js_get(s); return true; }
            if (sep != ',') return false;
            (void)js_get(s);
        }
    }
    if (c == '[') {
        (void)js_get(s);
        if (js_skip_ws(s) == ']') { (void)js_get(s); return true; }
        for (;;) {
            if (!js_skip_value(s, depth + 1)) return false;
            int sep = js_skip_ws(s);
            if (sep == ']') { (void)js_get(s); return true; }
            if (sep != ',') return false;
            (void)js_get(s);
        }
    }
    return false;
}

static esp_err_t set_str_field(cJSON *obj, const char *key, const char *val) {
    cJSON *item = cJSON_CreateString(val ? val : "");
    if (!item) return ESP_ERR_NO_MEM;
    if (!wr_set_copy(obj, key, item)) { cJSON_Delete(item); return ESP_ERR_NO_MEM; }
    cJSON_Delete(item);
    return ESP_OK;
}

static esp_err_t set_num_field(cJSON *obj, const char *key, uint64_t val) {
    cJSON *item = cJSON_CreateNumber((double)val);
    if (!item) return ESP_ERR_NO_MEM;
    if (!wr_set_copy(obj, key, item)) { cJSON_Delete(item); return ESP_ERR_NO_MEM; }
    cJSON_Delete(item);
    return ESP_OK;
}

typedef struct {
    cJSON *books;
    cJSON *removals;
    cJSON *pending_prog;
    uint64_t synckey;
    int64_t errcode;
    size_t seen_books;
    bool has_synckey;
    bool has_books;
    bool has_changes;
    bool has_errcode;
} sync_scan_ctx_t;

static esp_err_t add_string_array(cJSON *arr, const char *val) {
    cJSON *s = cJSON_CreateString(val);
    if (!s || !cJSON_AddItemToArray(arr, s)) { cJSON_Delete(s); return ESP_ERR_NO_MEM; }
    return ESP_OK;
}

static esp_err_t scan_book_obj(wr_jstream_t *s, cJSON **out_obj, int depth) {
    *out_obj = NULL;
    if (depth > 30 || js_skip_ws(s) != '{') return ESP_ERR_INVALID_RESPONSE;
    (void)js_get(s);

    cJSON *obj = cJSON_CreateObject();
    if (!obj) return ESP_ERR_NO_MEM;
    char *str_buf = wr_alloc(1024);
    if (!str_buf) { cJSON_Delete(obj); return ESP_ERR_NO_MEM; }

    esp_err_t err = ESP_OK;
    bool has_book_version = false;
    uint64_t version_alias = 0;
    bool has_version_alias = false;
    bool skip_entry = false;

    if (js_skip_ws(s) == '}') { (void)js_get(s); free(str_buf); *out_obj = obj; return ESP_OK; }

    for (;;) {
        char key[64] = {0};
        if (!js_read_string(s, key, sizeof(key), NULL) || js_skip_ws(s) != ':') {
            err = ESP_ERR_INVALID_RESPONSE; break;
        }
        (void)js_get(s);
        int val_c = js_skip_ws(s);

        if (!strcmp(key, "bookId") || !strcmp(key, "title") || !strcmp(key, "author") ||
            !strcmp(key, "cover") || !strcmp(key, "format")) {
            if (val_c == '"') {
                if (!js_read_string(s, str_buf, 1024, NULL)) { err = ESP_ERR_INVALID_RESPONSE; break; }
                err = set_str_field(obj, key, str_buf);
                if (err != ESP_OK) break;
            } else if (val_c == 'n') {
                if (!js_expect_lit(s, "null")) { err = ESP_ERR_INVALID_RESPONSE; break; }
            } else {
                err = ESP_ERR_INVALID_RESPONSE; break;
            }
        } else if (!strcmp(key, "bookVersion") || !strcmp(key, "version") || !strcmp(key, "totalWords") ||
                   !strcmp(key, "readUpdateTime") || !strcmp(key, "updateTime") || !strcmp(key, "type")) {
            if (val_c == 'n') {
                if (!js_expect_lit(s, "null")) { err = ESP_ERR_INVALID_RESPONSE; break; }
            } else {
                uint64_t num = 0; bool is_uint = false;
                if (!js_read_u64(s, &num, &is_uint)) { err = ESP_ERR_INVALID_RESPONSE; break; }
                if (is_uint) {
                    if (!strcmp(key, "bookVersion")) { has_book_version = true; err = set_num_field(obj, "bookVersion", num); }
                    else if (!strcmp(key, "version")) { has_version_alias = true; version_alias = num; }
                    else if (!strcmp(key, "type")) { if (num != 0) skip_entry = true; }
                    else { err = set_num_field(obj, key, num); }
                    if (err != ESP_OK) break;
                }
            }
        } else {
            if (!js_skip_value(s, depth + 1)) { err = ESP_ERR_INVALID_RESPONSE; break; }
        }

        int sep = js_skip_ws(s);
        if (sep == '}') { (void)js_get(s); break; }
        if (sep != ',') { err = ESP_ERR_INVALID_RESPONSE; break; }
        (void)js_get(s);
    }

    free(str_buf);
    if (err == ESP_OK && !has_book_version && has_version_alias) {
        err = set_num_field(obj, "bookVersion", version_alias);
    }
    if (err == ESP_OK && skip_entry) {
        cJSON *t = cJSON_CreateNumber(1);
        if (!t || !cJSON_AddItemToObject(obj, "type", t)) { cJSON_Delete(t); err = ESP_ERR_NO_MEM; }
    }
    if (err != ESP_OK) { cJSON_Delete(obj); obj = NULL; }
    *out_obj = obj;
    return err;
}

static esp_err_t scan_progress_obj(wr_jstream_t *s, cJSON **out_obj, int depth) {
    *out_obj = NULL;
    if (depth > 30 || js_skip_ws(s) != '{') return ESP_ERR_INVALID_RESPONSE;
    (void)js_get(s);

    cJSON *obj = cJSON_CreateObject();
    if (!obj) return ESP_ERR_NO_MEM;
    char *str_buf = wr_alloc(512);
    if (!str_buf) { cJSON_Delete(obj); return ESP_ERR_NO_MEM; }
    esp_err_t err = ESP_OK;

    if (js_skip_ws(s) == '}') { (void)js_get(s); free(str_buf); *out_obj = obj; return ESP_OK; }

    for (;;) {
        char key[64] = {0};
        if (!js_read_string(s, key, sizeof(key), NULL) || js_skip_ws(s) != ':') {
            err = ESP_ERR_INVALID_RESPONSE; break;
        }
        (void)js_get(s);
        int val_c = js_skip_ws(s);

        if (!strcmp(key, "bookId") || !strcmp(key, "summary")) {
            if (val_c == '"') {
                if (!js_read_string(s, str_buf, 512, NULL)) { err = ESP_ERR_INVALID_RESPONSE; break; }
                err = set_str_field(obj, key, str_buf);
                if (err != ESP_OK) break;
            } else if (val_c == 'n') {
                if (!js_expect_lit(s, "null")) { err = ESP_ERR_INVALID_RESPONSE; break; }
            } else {
                err = ESP_ERR_INVALID_RESPONSE; break;
            }
        } else if (!strcmp(key, "progress") || !strcmp(key, "chapterUid") || !strcmp(key, "chapterIdx") ||
                   !strcmp(key, "chapterOffset") || !strcmp(key, "updateTime") || !strcmp(key, "bookVersion")) {
            if (val_c == 'n') {
                if (!js_expect_lit(s, "null")) { err = ESP_ERR_INVALID_RESPONSE; break; }
            } else {
                uint64_t num = 0; bool is_uint = false;
                if (!js_read_u64(s, &num, &is_uint)) { err = ESP_ERR_INVALID_RESPONSE; break; }
                if (is_uint) {
                    err = set_num_field(obj, key, num);
                    if (err != ESP_OK) break;
                }
            }
        } else {
            if (!js_skip_value(s, depth + 1)) { err = ESP_ERR_INVALID_RESPONSE; break; }
        }

        int sep = js_skip_ws(s);
        if (sep == '}') { (void)js_get(s); break; }
        if (sep != ',') { err = ESP_ERR_INVALID_RESPONSE; break; }
        (void)js_get(s);
    }

    free(str_buf);
    if (err != ESP_OK) { cJSON_Delete(obj); obj = NULL; }
    *out_obj = obj;
    return err;
}

static esp_err_t scan_id_array(wr_jstream_t *s, sync_scan_ctx_t *ctx, int depth) {
    if (js_skip_ws(s) != '[') return ESP_ERR_INVALID_RESPONSE;
    (void)js_get(s);
    if (js_skip_ws(s) == ']') { (void)js_get(s); return ESP_OK; }
    ctx->has_changes = true;

    for (;;) {
        int c = js_skip_ws(s);
        if (c == '"') {
            char id[96] = {0};
            bool trunc = false;
            if (!js_read_string(s, id, sizeof(id), &trunc) || trunc || !wr_valid_id(id)) return ESP_ERR_INVALID_RESPONSE;
            esp_err_t err = add_string_array(ctx->removals, id);
            if (err != ESP_OK) return err;
        } else if (c == '{') {
            cJSON *obj = NULL;
            esp_err_t err = scan_book_obj(s, &obj, depth + 1);
            if (err != ESP_OK) return err;
            const char *id = item_id(obj);
            if (!wr_valid_id(id)) { cJSON_Delete(obj); return ESP_ERR_INVALID_RESPONSE; }
            err = add_string_array(ctx->removals, id);
            cJSON_Delete(obj);
            if (err != ESP_OK) return err;
        } else {
            return ESP_ERR_INVALID_RESPONSE;
        }
        int sep = js_skip_ws(s);
        if (sep == ']') { (void)js_get(s); return ESP_OK; }
        if (sep != ',') return ESP_ERR_INVALID_RESPONSE;
        (void)js_get(s);
    }
}

static esp_err_t scan_shelf_sync_stream(wr_jstream_t *s, sync_scan_ctx_t *ctx) {
    if (js_skip_ws(s) != '{') return ESP_ERR_INVALID_RESPONSE;
    (void)js_get(s);
    if (js_skip_ws(s) == '}') { (void)js_get(s); return ESP_ERR_INVALID_RESPONSE; }

    for (;;) {
        char key[64] = {0};
        if (!js_read_string(s, key, sizeof(key), NULL) || js_skip_ws(s) != ':') {
            return ESP_ERR_INVALID_RESPONSE;
        }
        (void)js_get(s);

        if (!strcmp(key, "synckey")) {
            uint64_t val = 0; bool is_uint = false;
            if (!js_read_u64(s, &val, &is_uint) || !is_uint) return ESP_ERR_INVALID_RESPONSE;
            ctx->synckey = val;
            ctx->has_synckey = true;
        } else if (!strcmp(key, "errcode") || !strcmp(key, "errCode")) {
            char tok[48] = {0};
            if (!js_read_number_token(s, tok, sizeof(tok))) return ESP_ERR_INVALID_RESPONSE;
            ctx->errcode = strtoll(tok, NULL, 10);
            ctx->has_errcode = true;
        } else if (!strcmp(key, "books")) {
            if (js_skip_ws(s) != '[') return ESP_ERR_INVALID_RESPONSE;
            (void)js_get(s);
            ctx->has_books = true;
            if (js_skip_ws(s) != ']') {
                ctx->has_changes = true;
                for (;;) {
                    if (++ctx->seen_books > (size_t)(WEREAD_SHELF_LIMIT + 128)) return ESP_ERR_INVALID_SIZE;
                    cJSON *book = NULL;
                    esp_err_t err = scan_book_obj(s, &book, 1);
                    if (err == ESP_OK) {
                        const char *bid = item_id(book);
                        if (!wr_valid_id(bid)) err = ESP_ERR_INVALID_RESPONSE;
                        else if (!readable(book)) {
                            remove_id(ctx->books, bid);
                            err = add_string_array(ctx->removals, bid);
                        } else {
                            err = merge_book(ctx->books, book);
                        }
                    }
                    cJSON_Delete(book);
                    if (err != ESP_OK) return err;
                    int sep = js_skip_ws(s);
                    if (sep == ']') { (void)js_get(s); break; }
                    if (sep != ',') return ESP_ERR_INVALID_RESPONSE;
                    (void)js_get(s);
                }
            } else {
                (void)js_get(s);
            }
        } else if (!strcmp(key, "bookProgress")) {
            if (js_skip_ws(s) != '[') return ESP_ERR_INVALID_RESPONSE;
            (void)js_get(s);
            if (js_skip_ws(s) != ']') {
                ctx->has_changes = true;
                for (;;) {
                    cJSON *prog = NULL;
                    esp_err_t err = scan_progress_obj(s, &prog, 1);
                    if (err == ESP_OK) {
                        const char *pid = item_id(prog);
                        if (!wr_valid_id(pid)) err = ESP_ERR_INVALID_RESPONSE;
                        else if (find(ctx->books, pid)) err = apply_progress_entry(ctx->books, prog);
                        else if (!cJSON_AddItemToArray(ctx->pending_prog, prog)) err = ESP_ERR_NO_MEM;
                        else prog = NULL;
                    }
                    cJSON_Delete(prog);
                    if (err != ESP_OK) return err;
                    int sep = js_skip_ws(s);
                    if (sep == ']') { (void)js_get(s); break; }
                    if (sep != ',') return ESP_ERR_INVALID_RESPONSE;
                    (void)js_get(s);
                }
            } else {
                (void)js_get(s);
            }
        } else if (!strcmp(key, "removed") || !strcmp(key, "lectureBooks")) {
            esp_err_t err = scan_id_array(s, ctx, 1);
            if (err != ESP_OK) return err;
        } else {
            if (!js_skip_value(s, 1)) return ESP_ERR_INVALID_RESPONSE;
        }

        int sep = js_skip_ws(s);
        if (sep == '}') { (void)js_get(s); break; }
        if (sep != ',') return ESP_ERR_INVALID_RESPONSE;
        (void)js_get(s);
    }

    if (js_skip_ws(s) != -1 || s->io_err) return ESP_ERR_INVALID_RESPONSE;
    if (ctx->has_errcode && ctx->errcode != 0) {
        return (ctx->errcode == WEREAD_ERR_CODE_RATE_LIMIT_1 ||
                ctx->errcode == WEREAD_ERR_CODE_RATE_LIMIT_2)
                   ? ESP_ERR_TIMEOUT : ESP_ERR_INVALID_RESPONSE;
    }
    if (!ctx->has_synckey) return ESP_ERR_INVALID_RESPONSE;
    return ESP_OK;
}

static bool shelf_cancelled(void *ctx) {
    (void)ctx;
    return weread_client_cancelled();
}

static esp_err_t fetch_shelf_stream(const char *endpoint, sync_scan_ctx_t *ctx) {
    char url[768];
    int un = snprintf(url, sizeof(url), "%s%s", weread_client_get_base_url(), endpoint);
    if (un < 0 || (size_t)un >= sizeof(url)) return ESP_ERR_INVALID_SIZE;

    wr_jstream_t *js = wr_alloc(sizeof(*js));
    if (!js) return ESP_ERR_NO_MEM;
    memset(js, 0, sizeof(*js));

    if (!weread_client_has_custom_transport()) {
        char tmp_path[512];
        int pn = snprintf(tmp_path, sizeof(tmp_path), "%s/shelf.sync.tmp", weread_auth_get_storage_root());
        if (pn < 0 || (size_t)pn >= sizeof(tmp_path)) { free(js); return ESP_ERR_INVALID_SIZE; }
        FILE *f = fopen(tmp_path, "w+b");
        if (!f) { free(js); return ESP_FAIL; }
        weread_download_info_t info = {0};
        esp_err_t err = weread_client_download(url, f, 6u * 1024u * 1024u, shelf_cancelled, NULL, &info);
        if (err == ESP_OK && info.status != 200) err = (info.status == 429) ? ESP_ERR_TIMEOUT : ESP_ERR_INVALID_RESPONSE;
        if (err == ESP_OK && (fflush(f) || fseek(f, 0, SEEK_SET))) err = ESP_FAIL;
        if (err == ESP_OK) {
            js->file = f;
            err = scan_shelf_sync_stream(js, ctx);
        }
        fclose(f);
        unlink(tmp_path);
        free(js);
        return err;
    }

    char *resp = NULL;
    size_t len = 0;
    int status = 0;
    esp_err_t err = weread_client_request(url, "GET", NULL, NULL, &resp, &len, &status);
    if (err == ESP_OK && status != 200) err = (status == 429) ? ESP_ERR_TIMEOUT : ESP_ERR_INVALID_RESPONSE;
    if (err == ESP_OK && (!resp || !len || len > 6u * 1024u * 1024u)) err = ESP_ERR_INVALID_SIZE;
    if (err == ESP_OK) {
        js->mem = resp;
        js->mem_len = len;
        err = scan_shelf_sync_stream(js, ctx);
    }
    free(resp);
    free(js);
    return err;
}

esp_err_t weread_shelf_sync(bool full) { WR_MEMORY_SCOPE;
    char endpoint[160] = "";
    char owner_vid[WEREAD_VID_MAX_LEN] = "";
    uint64_t base_key = 0;
    bool had_owner = false;
    {
        WR_GUARD;
        const weread_auth_session_t *sess = weread_auth_get_current_session();
        if (!sess || !weread_auth_is_authenticated()) return ESP_ERR_INVALID_STATE;
        wr_copy(owner_vid, sizeof(owner_vid), sess->vid);
        had_owner = wr_owner_matches(s_shelf);
        bool legacy_pending = had_owner && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(s_shelf, "syncPending"));
        if (!full && (!had_owner || !weread_shelf_synckey() || legacy_pending)) full = true;
        base_key = full ? 0 : weread_shelf_synckey();
        snprintf(endpoint, sizeof(endpoint), "/shelf/sync?synckey=%" PRIu64 "&lectureSynckey=0", base_key);
    }

    cJSON *next = NULL;
    sync_scan_ctx_t ctx = {0};
    {
        WR_GUARD;
        next = cJSON_CreateObject();
        cJSON *books_arr = cJSON_CreateArray();
        ctx.removals = cJSON_CreateArray();
        ctx.pending_prog = cJSON_CreateArray();
        if (!next || !books_arr || !ctx.removals || !ctx.pending_prog ||
            !cJSON_AddItemToObject(next, "books", books_arr)) {
            if (!next || !cJSON_GetObjectItemCaseSensitive(next, "books")) cJSON_Delete(books_arr);
            cJSON_Delete(next);
            cJSON_Delete(ctx.removals);
            cJSON_Delete(ctx.pending_prog);
            return ESP_ERR_NO_MEM;
        }
        ctx.books = books_arr;
    }

    esp_err_t err = fetch_shelf_stream(endpoint, &ctx);
    WR_GUARD;
    const weread_auth_session_t *live = weread_auth_get_current_session();
    if (!live || !weread_auth_is_authenticated() || strcmp(live->vid, owner_vid) != 0) err = ESP_ERR_INVALID_STATE;

    bool unchanged = (err == ESP_OK && !full && base_key && base_key == ctx.synckey && !ctx.has_changes && had_owner);
    if (unchanged) {
        err = save_checked(ctx.synckey);
        cJSON_Delete(next);
        cJSON_Delete(ctx.removals);
        cJSON_Delete(ctx.pending_prog);
        if (err == ESP_OK) {
            s_sync_done = s_sync_total = weread_shelf_count();
            s_sync_skipped = 0;
        }
        return err;
    }
    if (err == ESP_OK && full && !ctx.has_books) err = ESP_ERR_INVALID_RESPONSE;

    // 增量同步且确认有变更时，再基于旧书架合并；无变更路径零克隆。
    // Clone the existing shelf only when an incremental sync actually carries changes; no-op paths perform zero clones.
    if (err == ESP_OK && !full && had_owner) {
        cJSON *merged = cJSON_Duplicate(books(s_shelf), true);
        if (!merged) {
            err = ESP_ERR_NO_MEM;
        } else {
            cJSON **m_idx = obj_idx_build(merged);
            cJSON *in_b;
            cJSON_ArrayForEach(in_b, ctx.books) {
                err = merge_book_idx(merged, m_idx, in_b);
                if (err != ESP_OK) break;
            }
            free(m_idx);
            if (err == ESP_OK) {
                if (!cJSON_ReplaceItemInObjectCaseSensitive(next, "books", merged)) {
                    cJSON_Delete(merged);
                    err = ESP_ERR_NO_MEM;
                } else {
                    ctx.books = merged;
                }
            } else {
                cJSON_Delete(merged);
            }
        }
    }

    // 剥离 removed 与 lectureBooks；补充在 books 之前出现的 bookProgress。
    // Apply removed/lectureBooks entries and merge any bookProgress entries parsed before books.
    if (err == ESP_OK) {
        cJSON *r_entry;
        cJSON_ArrayForEach(r_entry, ctx.removals) remove_id(ctx.books, r_entry->valuestring);
        cJSON *p_entry;
        cJSON_ArrayForEach(p_entry, ctx.pending_prog) {
            err = apply_progress_entry(ctx.books, p_entry);
            if (err != ESP_OK) break;
        }
        // 仅当 full 同步时，保留旧书架已缓存的 readingProgress（若新响应省略）及未改版书目的本地缓存章数。
        // During full sync, preserve cached readingProgress (if omitted) and local chapter counts when bookVersion is unchanged.
        if (err == ESP_OK && full && had_owner) {
            cJSON *new_b;
            cJSON_ArrayForEach(new_b, ctx.books) {
                const cJSON *old_b = find_shelf(item_id(new_b));
                if (!old_b) continue;
                if (!cJSON_GetObjectItemCaseSensitive(new_b, "readingProgress")) {
                    const cJSON *old_p = cJSON_GetObjectItemCaseSensitive(old_b, "readingProgress");
                    if (old_p && !wr_set_copy(new_b, "readingProgress", old_p)) { err = ESP_ERR_NO_MEM; break; }
                }
                if (number(old_b, "bookVersion") == number(new_b, "bookVersion")) {
                    const cJSON *old_c = cJSON_GetObjectItemCaseSensitive(old_b, "cachedChapters");
                    const cJSON *old_t = cJSON_GetObjectItemCaseSensitive(old_b, "totalChapters");
                    if (old_c && !wr_set_copy(new_b, "cachedChapters", old_c)) { err = ESP_ERR_NO_MEM; break; }
                    if (old_t && !wr_set_copy(new_b, "totalChapters", old_t)) { err = ESP_ERR_NO_MEM; break; }
                }
            }
        }
    }
    cJSON_Delete(ctx.removals);
    cJSON_Delete(ctx.pending_prog);

    if (err == ESP_OK && cJSON_GetArraySize(ctx.books) > WEREAD_SHELF_LIMIT) err = ESP_ERR_INVALID_SIZE;
    if (err == ESP_OK && (!cJSON_AddNumberToObject(next, "synckey", (double)ctx.synckey) || !wr_set_owner(next))) {
        err = ESP_ERR_NO_MEM;
    }
    if (err == ESP_OK) {
        time_t now = time(NULL);
        if (now >= 1700000000 && !cJSON_AddNumberToObject(next, "checkedAt", (double)now)) err = ESP_ERR_NO_MEM;
    }
    if (err == ESP_OK) err = sort_shelf(next);
    if (err == ESP_OK) err = persist(next);
    if (err == ESP_OK) {
        commit_shelf_tree(next);
        next = NULL;
        s_sync_done = s_sync_total = (size_t)cJSON_GetArraySize(books(s_shelf));
        s_sync_skipped = 0;
    }
    cJSON_Delete(next);
    return err;
}

esp_err_t weread_shelf_sync_step(bool restart) { WR_MEMORY_SCOPE;
    (void)restart;
    return weread_shelf_sync(false);
}

esp_err_t weread_shelf_refresh_book(const char *id) { WR_MEMORY_SCOPE;
    char enc_id[WEREAD_UID_MAX_LEN * 3];
    char url[768];
    {
        WR_GUARD;
        if (!wr_valid_id(id) || !wr_owner_matches(s_shelf)) return ESP_ERR_INVALID_ARG;
        if (!weread_auth_is_authenticated()) return ESP_ERR_INVALID_STATE;
        if (!weread_client_url_encode(id, enc_id, sizeof(enc_id))) return ESP_ERR_INVALID_SIZE;
        int n = snprintf(url, sizeof(url), "%s/book/info?bookId=%s&myzy=1", weread_client_get_base_url(), enc_id);
        if (n < 0 || (size_t)n >= sizeof(url)) return ESP_ERR_INVALID_SIZE;
    }

    char *raw = NULL;
    size_t raw_len = 0;
    int status = 0;
    esp_err_t err = weread_client_request(url, "GET", NULL, NULL, &raw, &raw_len, &status);
    WR_GUARD;
    if (!wr_owner_matches(s_shelf)) { free(raw); return ESP_ERR_INVALID_STATE; }
    if (err != ESP_OK) { free(raw); return err; }
    if (status != 200 || !raw || !raw_len || raw_len > 256u * 1024u) { free(raw); return ESP_ERR_INVALID_RESPONSE; }

    cJSON *resp = wr_parse_json(raw, raw_len + 1);
    free(raw);
    if (!resp) return wr_memory_failed() ? ESP_ERR_NO_MEM : ESP_ERR_INVALID_RESPONSE;

    const cJSON *ec = cJSON_GetObjectItemCaseSensitive(resp, "errcode");
    if (!ec) ec = cJSON_GetObjectItemCaseSensitive(resp, "errCode");
    if (cJSON_IsNumber(ec) && (int)ec->valuedouble != 0) { cJSON_Delete(resp); return ESP_ERR_INVALID_RESPONSE; }

    cJSON *book = cJSON_GetObjectItemCaseSensitive(resp, "book");
    if (!cJSON_IsObject(book)) book = resp;
    const char *ret_id = item_id(book);
    if (!cJSON_IsObject(book) || (ret_id && strcmp(ret_id, id) != 0)) {
        cJSON_Delete(resp);
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (!ret_id && !cJSON_AddStringToObject(book, "bookId", id)) {
        cJSON_Delete(resp);
        return ESP_ERR_NO_MEM;
    }

    cJSON *next = clone_shelf_shallow(s_shelf);
    err = next ? ESP_OK : ESP_ERR_NO_MEM;
    if (err == ESP_OK) err = merge_book(books(next), book);
    if (err == ESP_OK && cJSON_GetArraySize(books(next)) > WEREAD_SHELF_LIMIT) err = ESP_ERR_INVALID_SIZE;
    cJSON_Delete(resp);
    if (err == ESP_OK) err = sort_shelf(next);
    if (err == ESP_OK) err = persist(next);
    if (err == ESP_OK) {
        commit_shelf_tree(next);
        next = NULL;
    }
    cJSON_Delete(next);
    return err;
}

esp_err_t weread_cover_get_url(const char *raw, char *out, size_t cap) {
    if (!raw || !out || !cap || strpbrk(raw, "\r\n\\")) return ESP_ERR_INVALID_ARG;
    bool http = !strncmp(raw, "http://", 7), https = !strncmp(raw, "https://", 8);
    if (!http && !https) return ESP_ERR_INVALID_ARG;
    const char *host = raw + (http ? 7 : 8), *path = strchr(host, '/');
    size_t host_len = strcspn(host, "/?#");
    if (!host_len || memchr(host, '@', host_len)) return ESP_ERR_INVALID_ARG;
    const char *match = path ? strstr(path, "/s_") : NULL;
    const char *end = strpbrk(host, "?#");
    if (match && end && match >= end) match = NULL;
    size_t len = strlen(raw) + (http ? 1 : 0) + (match ? 1 : 0);
    if (len >= cap) return ESP_ERR_INVALID_SIZE;
    size_t pos = 0;
    memcpy(out, "https://", 8); pos = 8;
    const char *rest = host;
    if (match) {
        size_t n = (size_t)(match - rest);
        memcpy(out + pos, rest, n); pos += n;
        memcpy(out + pos, "/t6_", 4); pos += 4;
        rest = match + 3;
    }
    strcpy(out + pos, rest);
    return ESP_OK;
}
esp_err_t weread_cover_retry_url(const char *raw, const weread_cover_retry_t *retry,
    uint64_t now, char *out, size_t cap) {
    if (!raw || !retry || !out || !cap) return ESP_ERR_INVALID_ARG;
    if (retry->not_before_ms > now) return ESP_ERR_TIMEOUT;
    if (!retry->original) return weread_cover_get_url(raw, out, cap);
    if (strpbrk(raw, "\r\n\\")) return ESP_ERR_INVALID_ARG;
    bool http = !strncmp(raw, "http://", 7), https = !strncmp(raw, "https://", 8);
    if (!http && !https) return ESP_ERR_INVALID_ARG;
    const char *host = raw + (http ? 7 : 8);
    size_t host_len = strcspn(host, "/?#");
    if (!host_len || memchr(host, '@', host_len)) return ESP_ERR_INVALID_ARG;
    if (8 + strlen(host) >= cap) return ESP_ERR_INVALID_SIZE;
    memcpy(out, "https://", 8);
    strcpy(out + 8, host);
    return ESP_OK;
}
void weread_cover_retry_result(weread_cover_retry_t *retry, int status, uint64_t now) {
    if (!retry) return;
    if (status == 200) { memset(retry, 0, sizeof(*retry)); return; }
    if (status == 404 && !retry->original) { retry->original = true; retry->not_before_ms = now; return; }
    static const unsigned waits[] = {5000, 15000, 45000, 120000};
    unsigned wait = waits[retry->failures < 4 ? retry->failures : 3];
    if (retry->failures < 10) ++retry->failures;
    retry->not_before_ms = now > UINT64_MAX - wait ? UINT64_MAX : now + wait;
}
