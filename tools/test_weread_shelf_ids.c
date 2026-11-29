/* SPDX-License-Identifier: LicenseRef-Kiikoread-Personal-Study-1.0 */
#include "weread_shelf.h"
#include "weread_auth.h"
#include "weread_store.h"
#include "weread_client.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
static int json_fail=-1;
static void *json_allocate(size_t n){if(json_fail==0)return NULL;if(json_fail>0)--json_fail;return malloc(n);}
#include "weread_shelf.c"
static cJSON *reply;
static char *raw_response;
static bool use_raw;
static esp_err_t transport(const char *u,const char *m,const char *h,const char *b,char **out,size_t *n,int *status,void *ctx){
    (void)u;(void)m;(void)h;(void)b;(void)ctx;*status=200;
    *out=use_raw?strdup(raw_response):cJSON_PrintUnformatted(reply);
    assert(*out);*n=strlen(*out);return ESP_OK;
}
static void baseline(void){
    weread_shelf_clear();
    s_shelf=cJSON_Parse("{\"vid\":\"123\",\"synckey\":4,\"books\":[{\"bookId\":\"retained\",\"title\":\"Retained\",\"format\":\"epub\"}]}");
    assert(s_shelf);
}
static void response_books(size_t unique,unsigned repeat){
    cJSON_Delete(reply);reply=cJSON_CreateObject();
    cJSON_AddNumberToObject(reply,"synckey",5);
    cJSON *books_arr=cJSON_AddArrayToObject(reply,"books");
    for(unsigned pass=0;pass<repeat;pass++){
        for(size_t i=0;i<unique;i++){
            char id[64];snprintf(id,sizeof(id),"book_%04zu",i);
            cJSON *v=cJSON_CreateObject();
            cJSON_AddStringToObject(v,"bookId",id);
            cJSON_AddStringToObject(v,"title",id);
            cJSON_AddStringToObject(v,"format","epub");
            cJSON_AddNumberToObject(v,"version",pass+1);
            assert(cJSON_AddItemToArray(books_arr,v));
        }
    }
}
int main(void){
    char path[]="/tmp/weread-id-stream-XXXXXX";assert(mkdtemp(path));
    assert(weread_auth_init(path)==ESP_OK);
    weread_auth_session_t session={.vid="123",.access_token="test-token",.refresh_token="test-refresh"};
    assert(weread_auth_save_session(&session)==ESP_OK&&weread_auth_load_session(&session)==ESP_OK);
    weread_client_set_transport(transport,NULL);

    baseline();response_books(500,2);
    assert(weread_shelf_sync(false)==ESP_OK&&weread_shelf_count()==501);
    weread_book_t b0;assert(weread_shelf_find("book_0000",&b0)&&b0.book_version==2);
    printf("unique=500 repeat=2 dedup_ok count=%zu\n",weread_shelf_count());

    baseline();response_books(1024,1);
    assert(weread_shelf_sync(true)==ESP_OK&&weread_shelf_count()==1024);
    assert(weread_shelf_find("book_0000",&b0)&&b0.book_version==1);
    printf("unique=1024 count=%zu\n",weread_shelf_count());

    baseline();response_books(1025,1);
    cJSON *old=s_shelf;
    assert(weread_shelf_sync(true)==ESP_ERR_INVALID_SIZE&&s_shelf==old&&weread_shelf_count()==1);
    puts("1025 unique rejected; old snapshot untouched");

    unsigned oom_fails=0,oom_ok=0;
    for(int nth=0;nth<400;nth++){
        baseline();response_books(3,2);
        raw_response=cJSON_PrintUnformatted(reply);assert(raw_response);use_raw=true;old=s_shelf;
        cJSON_Hooks hook={.malloc_fn=json_allocate,.free_fn=free};
        cJSON_InitHooks(&hook);json_fail=nth;
        esp_err_t err=weread_shelf_sync(false);
        json_fail=-1;cJSON_InitHooks(NULL);use_raw=false;free(raw_response);raw_response=NULL;
        if(err==ESP_OK){oom_ok++;assert(weread_shelf_count()==4);}
        else{oom_fails++;assert(s_shelf==old&&weread_shelf_count()==1);}
    }
    assert(oom_ok&&oom_fails);
    printf("JSON OOM sweep: %u failures, %u commits; snapshot safe\n",oom_fails,oom_ok);

    baseline();cJSON_Delete(reply);
    reply=cJSON_Parse("{\"synckey\":5,\"books\":[{\"bookId\":\"retained\",\"type\":1,\"format\":\"epub\"},{\"bookId\":\"MP_WXS_1\",\"title\":\"MP\",\"format\":\"epub\"},{\"bookId\":\"lecture\",\"title\":\"L\",\"format\":\"epub\"},{\"bookId\":\"book_0000\",\"title\":\"OK\",\"format\":\"epub\",\"version\":9,\"paid\":0,\"finished\":0,\"price\":19.5,\"totalWords\":null,\"extra\":{\"n\":-3,\"b\":true}}],\"lectureBooks\":[\"lecture\"]}");
    assert(reply);
    assert(weread_shelf_sync(false)==ESP_OK&&weread_shelf_count()==1);
    weread_book_t b;
    assert(!weread_shelf_find("retained",&b)&&!weread_shelf_find("MP_WXS_1",&b)&&!weread_shelf_find("lecture",&b));
    assert(weread_shelf_find("book_0000",&b)&&b.book_version==9);
    puts("lecture/type/MP filtering and version normalization verified");

    cJSON_Delete(reply);weread_shelf_clear();weread_auth_clear_session();
    puts("Streaming shelf dedup/filter probe: PASS");
    return 0;
}
