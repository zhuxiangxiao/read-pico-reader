/*
 * SPDX-FileCopyrightText: 2026 kiikoread
 * SPDX-License-Identifier: LicenseRef-Kiikoread-Personal-Study-1.0
 * 中文：微信读书目录增量同步与离线快照。
 * English: Incremental WeRead chapter index and offline snapshots.
 */
#pragma once
#include "weread_types.h"

typedef struct {
    uint32_t uid, index, level, word_count;
    uint64_t update_time;
    char title[256];
} weread_chapter_info_t;
typedef struct {
    uint64_t synckey, update_time, checked_at;
    uint32_t book_version;
    size_t count;
    weread_chapter_info_t *chapters;
} weread_toc_t;

/// 同步到磁盘；clearAll 先丢弃旧项，失败保留旧快照。/ Persist a delta; clearAll replaces old entries, failures retain the old snapshot.
esp_err_t weread_toc_sync(const char *book_id);
esp_err_t weread_toc_sync_version(const char *book_id,uint32_t expected_version);
/// 输出须为零初始化或已释放的对象。/ Output must be zero initialized or previously freed.
esp_err_t weread_toc_load(const char *book_id, weread_toc_t *out);
/// 同版本长期复用，未知版本一天兜底；失效时同步并交出验证后的目录。/ Reuse matching versions indefinitely, recheck unknown versions daily, and transfer the validated TOC after refresh.
esp_err_t weread_toc_prepare(const char *book_id,bool force,uint32_t fresh_version,weread_toc_t *out);
/// 查询章节外置插图 tar 包 URL（按需读盘，不增加常驻目录内存）。/ Look up optional chapter resource tar URL on disk without growing TOC RAM.
bool weread_toc_chapter_tar(const char *book_id, uint32_t uid, char *out_url, size_t cap);
void weread_toc_clear_tar_cache(void);
void weread_toc_free(weread_toc_t *toc);
