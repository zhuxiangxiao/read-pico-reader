/*
 * SPDX-FileCopyrightText: 2026 kiikoread
 * SPDX-License-Identifier: LicenseRef-Kiikoread-Personal-Study-1.0
 * 中文：生产进度模块的冲突、节流、断网脏记录与签名回退验证。
 * English: Test production progress conflicts, throttling, offline dirty state and signed fallback.
 */
#include "weread_progress.h"
#include "weread_auth.h"
#include "weread_client.h"
#include "cJSON.h"
#include "weread_store.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int mode, requests, renewals, single_reads, batch_pos_reads, batch_time_reads;
static const char *progress_response, *info_response;
static bool fail_config, fail_feature;
static esp_err_t transport(const char *url, const char *method, const char *headers, const char *body,
                          char **out, size_t *len, int *status, void *ctx) {
    (void)headers; (void)ctx; ++requests; *status = 200;
    const char *response = NULL;
    if (strstr(url, "/login")) { ++renewals; if (mode == 3) mode = 0; response = "{\"vid\":\"123\",\"accessToken\":\"new-token\",\"refreshToken\":\"new-refresh\"}"; }
    else if (mode == 1) return ESP_ERR_TIMEOUT;
    else if (strstr(url, "/feature")) {
        assert(!strcmp(method, "GET"));
        if (fail_feature) { *status = 500; response = "{\"errcode\":-1}"; }
        else response = "{\"feature\":{\"guest_token\":\"mock_gt_123\"}}";
    } else if (strstr(url, "/config")) {
        assert(!strcmp(method, "GET"));
        if (fail_config) { *status = 500; response = "{\"errcode\":-1}"; }
        else response = "{\"token\":\"mock_ct_456\"}";
    } else if (strstr(url, "/book/batchUploadProgress")) {
        assert(!strcmp(method, "POST"));
        cJSON *req = cJSON_Parse(body);
        assert(cJSON_IsString(cJSON_GetObjectItem(req, "signature")));
        cJSON *b = cJSON_GetArrayItem(cJSON_GetObjectItem(req, "books"), 0);
        assert(b && cJSON_GetObjectItem(b, "isResendReadingInfo")->valueint == 1);
        assert(cJSON_IsString(cJSON_GetObjectItem(b, "signature")));
        if (cJSON_HasObjectItem(b, "chapterUid")) {
            ++batch_pos_reads;
            assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(b, "bookId")), "test_book_101"));
        } else {
            ++batch_time_reads;
            assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(b, "appId")), ""));
            assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(b, "installId")), ""));
            assert(!cJSON_HasObjectItem(b, "chapterIdx") && !cJSON_HasObjectItem(b, "chapterOffset"));
        }
        cJSON_Delete(req);
        if (mode == 4) {
            *status = 401;
            response = "{\"errCode\":-2012}";
        } else {
            response = "{\"succ\":1}";
        }
    } else if (strstr(url, "/book/read")) {
        assert(!strcmp(method, "POST"));
        cJSON *request = cJSON_Parse(body);
        assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(request, "bookId")), "test_book_101"));
        assert(cJSON_IsString(cJSON_GetObjectItem(request, "signature")));
        assert(cJSON_IsString(cJSON_GetObjectItem(request, "deviceId")));
        assert(cJSON_IsString(cJSON_GetObjectItem(request, "installId")));
        assert(!cJSON_HasObjectItem(request, "dirty") && !cJSON_HasObjectItem(request, "lastReportMs") && !cJSON_HasObjectItem(request,"positionPending"));
        assert(cJSON_GetObjectItem(request, "readingTime")->valueint < 100);
        cJSON_Delete(request);
        if (mode == 4) {
            *status = 401;
            response = "{\"errCode\":-2012}";
        } else {
            if (mode == 0 || mode == 3) ++single_reads;
            response = mode == 2 ? "{}" : mode == 3 ? "{\"errcode\":-2012}" : "{\"succ\":1}";
        }
    } else if (strstr(url, "/book/info")) {
        assert(!strcmp(method, "GET") && strstr(url, "bookId=test_book_101"));
        response = info_response ? info_response : "{\"bookId\":\"test_book_101\",\"bookVersion\":100}";
    } else if (strstr(url, "/book/getProgress")) {
        response = progress_response ? progress_response : "{\"bookId\":\"test_book_101\",\"book\":{\"chapterUid\":1,\"chapterIdx\":1,\"chapterOffset\":60,\"progress\":25,\"readingTime\":3600,\"updateTime\":400}}";
    } else assert(false);
    *out = strdup(response); assert(*out); *len = strlen(*out); return ESP_OK;
}
int main(void) {
    char root[] = "/tmp/kiiko-weread-progress-XXXXXX"; assert(mkdtemp(root));
    assert(weread_auth_init(root) == ESP_OK);
    weread_auth_session_t session = {0}; strcpy(session.vid, "123");
    strcpy(session.access_token, "test-token"); strcpy(session.refresh_token, "test-refresh");
    assert(weread_auth_save_session(&session) == ESP_OK && weread_auth_load_session(&session) == ESP_OK);
    weread_client_set_transport(transport, NULL);
    weread_progress_t local, cloud; bool conflict;
    const char *unread[] = {
        "{\"bookId\":\"test_book_101\",\"book\":null}",
        "{\"bookId\":\"test_book_101\",\"book\":{}}",
        "{\"bookId\":\"test_book_101\",\"book\":{\"chapterUid\":-1}}",
        "{\"bookId\":\"test_book_101\",\"book\":{\"chapterUid\":0,\"chapterIdx\":0,\"chapterOffset\":0,\"progress\":0}}",
    };
    for (size_t i = 0; i < sizeof(unread)/sizeof(*unread); ++i) {
        progress_response = unread[i];
        assert(weread_progress_sync("test_book_101", &local, &cloud, &conflict) == ESP_OK);
        assert(!conflict && !local.chapter_uid && !cloud.chapter_uid && !local.progress);
        // 未读候选不应留下无法恢复的零UID进度文件。/ Never persist an unusable zero-UID record.
        assert(weread_progress_load("test_book_101", &local) == ESP_ERR_NOT_FOUND);
    }
    const char *invalid[] = {
        "{\"book\":[]}", "{\"book\":{\"chapterUid\":\"0\"}}",
        "{\"book\":{\"chapterUid\":0,\"progress\":86}}", "{\"book\":{\"chapterOffset\":1}}",
        "{\"book\":{\"chapterIdx\":1}}", "{\"book\":{\"chapterUid\":1}}",
        "{\"book\":{\"chapterUid\":1,\"chapterIdx\":1,\"progress\":50}}",
        "{\"book\":{\"errcode\":-1}}", "{\"errcode\":-1}",
        "{\"bookId\":\"other_book\",\"book\":{}}",
    };
    for (size_t i = 0; i < sizeof(invalid)/sizeof(*invalid); ++i) {
        progress_response = invalid[i];
        assert(weread_progress_sync("test_book_101", &local, &cloud, &conflict) == ESP_ERR_INVALID_RESPONSE);
    }
    progress_response = NULL;
    assert(weread_progress_sync("test_book_101", &local, &cloud, &conflict) == ESP_OK);
    assert(!conflict && local.chapter_offset == 60 && local.reading_time == 0 && !local.dirty);
    assert(weread_progress_note_time("test_book_101",5,300)==ESP_OK);
    int time_requests=requests;
    assert(weread_progress_report("test_book_101",true,90000)==ESP_OK&&requests==time_requests);
    assert(weread_progress_load("test_book_101",&local)==ESP_OK&&local.reading_time==5&&local.dirty&&!local.position_pending&&local.chapter_offset==60);
    assert(weread_progress_checkpoint("test_book_101",&local)==ESP_OK&&weread_progress_load("test_book_101",&local)==ESP_OK&&!local.position_pending);
    assert(weread_progress_report("test_book_101",true,90001)==ESP_OK&&requests==time_requests);
    weread_progress_t clean=local;clean.chapter_uid=2;clean.chapter_index=2;clean.updated_at=900;
    assert(weread_progress_select("test_book_101",&clean,true)==ESP_OK);
    assert(weread_progress_sync("test_book_101",&local,&cloud,&conflict)==ESP_OK&&!conflict&&!local.dirty&&local.chapter_uid==2&&cloud.updated_at<local.updated_at);
    assert(weread_progress_note("test_book_101", 2, 2, 80, 30, 15, 1, "本机位置", 300) == ESP_OK);
    assert(weread_progress_sync("test_book_101", &local, &cloud, &conflict) == ESP_OK);
    assert(!conflict && local.chapter_uid == 2 && cloud.chapter_uid == 1);
    assert(weread_progress_load("test_book_101", &local) == ESP_OK && local.chapter_uid == 2 && local.dirty);
    assert(weread_progress_select("test_book_101", &cloud, true) == ESP_OK);
    assert(weread_progress_load("test_book_101", &local) == ESP_OK && !local.dirty && !local.reading_time);
    assert(weread_progress_note("test_book_101", 1, 1, 90, 28, 10, 1, "新位置", 500) == ESP_OK);
    int before = requests;
    assert(weread_progress_report("test_book_101", false, 1000) == ESP_OK && requests == before);
    mode = 1; assert(weread_progress_report("test_book_101", true, 2000) == ESP_ERR_TIMEOUT);
    assert(weread_progress_load("test_book_101", &local) == ESP_OK && local.dirty && local.reading_time == 10);
    before = requests;
    assert(weread_progress_report("test_book_101", false, 10000) == ESP_ERR_TIMEOUT && requests == before);
    mode = 2; assert(weread_progress_report("test_book_101", true, 2000) != ESP_OK);
    assert(weread_progress_load("test_book_101", &local) == ESP_OK && local.dirty);
    mode = 3; assert(weread_progress_report("test_book_101", true, 2000) == ESP_OK);
    assert(renewals == 1 && weread_auth_is_authenticated());
    assert(weread_progress_load("test_book_101", &local) == ESP_OK && !local.dirty && !local.pending_pages);
    assert(weread_progress_note("test_book_101", 1, 1, 110, 29, 3, 10, "十页", 600) == ESP_OK);
    mode = 0; before = single_reads;
    assert(weread_progress_report("test_book_101", false, 3000) == ESP_OK && single_reads == before + 1);
    assert(weread_progress_note("test_book_101", 1, 1, 130, 30, 2, 1, "计时", 700) == ESP_OK);
    before = single_reads; assert(weread_progress_report("test_book_101", false, 63000) == ESP_OK && single_reads == before + 1);
    assert(weread_progress_note("test_book_101", 1, 1, 130, 101, 2, 1, "", 700) == ESP_ERR_INVALID_ARG);
    assert(weread_progress_note("test_book_101",2,2,20,0,10,1,"native test",800)==ESP_OK);
    assert(weread_progress_load("test_book_101",&local)==ESP_OK);
    progress_response="{\"bookId\":\"test_book_101\",\"book\":{\"chapterUid\":2,\"chapterIdx\":45,\"chapterOffset\":20,\"progress\":86,\"readingTime\":3600}}";
    before=requests;
    assert(weread_progress_sync("test_book_101",&local,&cloud,&conflict)==ESP_OK&&requests==before+2);
    assert(!conflict&&local.progress==86&&local.chapter_index==45&&!local.dirty);
    assert(weread_progress_load("test_book_101",&local)==ESP_OK&&!local.dirty&&!local.reading_time&&!local.pending_pages);
    assert(weread_progress_ahead(&cloud,&(weread_progress_t){.chapter_uid=2,.chapter_index=2,.chapter_offset=20}));
    assert(!weread_progress_ahead(&(weread_progress_t){.chapter_uid=2,.chapter_index=2,.chapter_offset=20},&cloud));
    {
        weread_progress_t unread_cloud; uint32_t fresh_ver = 0, last_ch = 0;
        info_response = "{\"bookId\":\"test_book_101\",\"version\":100}";
        progress_response = "{\"bookId\":\"test_book_101\",\"book\":null}";
        before = requests; fresh_ver = 0; last_ch = 0;
        assert(weread_progress_fetch_version("test_book_101", &unread_cloud, &fresh_ver, &last_ch) == ESP_OK);
        assert(requests == before + 2 && !unread_cloud.chapter_uid && fresh_ver == 100);
        progress_response = "{\"bookId\":\"test_book_101\",\"book\":{}}";
        assert(weread_progress_fetch_version("test_book_101", &unread_cloud, &fresh_ver, &last_ch) == ESP_OK && !unread_cloud.chapter_uid && fresh_ver == 100);
        info_response = "{\"bookId\":\"other_book\"}";
        assert(weread_progress_fetch_version("test_book_101", &unread_cloud, &fresh_ver, &last_ch) == ESP_ERR_INVALID_RESPONSE);
        info_response = NULL;
        progress_response = NULL;
    }
    assert(weread_progress_note("test_book_101",1,1,60,25,1,1,"legacy",900)==ESP_OK);
    char path[512];cJSON *legacy=NULL;assert(wr_cache_path("test_book_101","P/progress.json",path,sizeof(path))==ESP_OK&&wr_read_json(path,&legacy)==ESP_OK);
    cJSON_DeleteItemFromObject(legacy,"positionPending");assert(wr_write_json(path,legacy)==ESP_OK);cJSON_Delete(legacy);
    assert(weread_progress_load("test_book_101",&local)==ESP_OK&&local.dirty&&local.position_pending);
    assert(weread_progress_report("test_book_101",true,90002)==ESP_OK);
    {
        // Route 2 (retry_count > 0 -> batchUploadProgress position_batch) & fallback when /config fails
        info_response = "{\"bookId\":\"test_book_101\",\"bookVersion\":100}";
        progress_response = "{\"bookId\":\"test_book_101\",\"book\":{\"chapterUid\":1,\"chapterIdx\":1,\"chapterOffset\":60,\"progress\":25,\"bookVersion\":100}}";
        weread_progress_t d2 = {.chapter_uid=1,.chapter_index=1,.chapter_offset=150,.progress=35,.reading_time=5,.pending_pages=1};
        strcpy(d2.summary, "route2-test"); bool noted2 = false;
        assert(weread_progress_store_version("test_book_101",&d2,true,100,1700000100,&noted2)==ESP_OK && noted2);
        mode = 1; // force first outbox failure to bump retry_count = 1
        weread_progress_t reported = {0};
        assert(weread_progress_outbox_report("test_book_101",90100,1700000110,&reported)==ESP_ERR_TIMEOUT && reported.retry_count==1);
        mode = 0;
        int bp_before = batch_pos_reads;
        assert(weread_progress_outbox_report("test_book_101",90200,1700000130,&reported)==ESP_OK);
        assert(batch_pos_reads == bp_before + 1 && !reported.dirty && !reported.position_pending);

        // Route 2 fallback to /book/read when /config fails
        weread_progress_outbox_reset();
        fail_config = true; fail_feature = true;
        weread_progress_t d2f = {.chapter_uid=1,.chapter_index=1,.chapter_offset=160,.progress=38,.reading_time=4,.pending_pages=1};
        strcpy(d2f.summary, "route2-fallback");
        assert(weread_progress_store_version("test_book_101",&d2f,true,100,1700000140,&noted2)==ESP_OK && noted2);
        mode = 1;
        assert(weread_progress_outbox_report("test_book_101",90300,1700000150,&reported)==ESP_ERR_TIMEOUT && reported.retry_count==1);
        mode = 0;
        int sr_before = single_reads;
        assert(weread_progress_outbox_report("test_book_101",90400,1700000170,&reported)==ESP_OK);
        assert(single_reads == sr_before + 1 && !reported.dirty);
        fail_config = false; fail_feature = false;

        // Route 3 (cloud equal/ahead with reading_time > 0 -> time-only batchUploadProgress)
        weread_progress_outbox_reset();
        weread_progress_t d3 = {.chapter_uid=1,.chapter_index=1,.chapter_offset=160,.progress=38,.reading_time=12,.pending_pages=1};
        strcpy(d3.summary, "route3-ahead");
        assert(weread_progress_store_version("test_book_101",&d3,true,100,1700000180,&noted2)==ESP_OK && noted2);
        progress_response = "{\"bookId\":\"test_book_101\",\"book\":{\"chapterUid\":2,\"chapterIdx\":2,\"chapterOffset\":10,\"progress\":50,\"bookVersion\":100}}";
        int bt_before = batch_time_reads; sr_before = single_reads;
        assert(weread_progress_outbox_report("test_book_101",90500,1700000190,&reported)==ESP_OK);
        assert(batch_time_reads == bt_before + 1 && single_reads == sr_before && reported.chapter_uid == 2 && !reported.dirty);

        // Repeated 401 on report fails cleanly with retry backoff and preserves dirty position
        weread_progress_outbox_reset();
        progress_response = "{\"bookId\":\"test_book_101\",\"book\":{\"chapterUid\":1,\"chapterIdx\":1,\"chapterOffset\":60,\"progress\":25,\"bookVersion\":100}}";
        assert(weread_progress_note("test_book_101",1,1,180,40,2,1,"outbox-401-retain",1700000200)==ESP_OK);
        mode = 4;
        assert(weread_progress_outbox_report("test_book_101",90600,1700000210,&reported) != ESP_OK);
        assert(reported.dirty && reported.position_pending && reported.retry_count >= 1);
        mode = 0; info_response = NULL; progress_response = NULL;
    }
    strcpy(session.vid, "999"); assert(weread_auth_save_session(&session) == ESP_OK && weread_auth_load_session(&session) == ESP_OK);
    assert(weread_progress_load("test_book_101", &local) != ESP_OK);
    weread_auth_clear_session();
    puts("WeRead progress: E-Ink 2.1.2 3-way routing, guest/config fallback, conflict preservation and throttling passed.");
    return 0;
}
