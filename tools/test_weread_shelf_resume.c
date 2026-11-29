/* SPDX-License-Identifier: LicenseRef-Kiikoread-Personal-Study-1.0
 * Execute production cache transactions across interrupted and incomplete syncs.
 */
#include "weread_shelf.h"
#include "weread_auth.h"
#include "weread_client.h"
#include "weread_store.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
static time_t clock_now=1794900000;
time_t resume_test_time(time_t *out){if(out)*out=clock_now;return clock_now;}
static unsigned get_calls,info_calls,total_ids=45,remote_key=100;
static bool fail_sync,reverse_ids,remove_three,progress_only;
static int arm_fault=-1,fault_after=-1;
static void *fault_alloc(size_t n){if(fault_after==0)return NULL;if(fault_after>0)--fault_after;return malloc(n);}
static char root[]="/tmp/weread-resume-XXXXXX";
static esp_err_t transport(const char *url,const char *method,const char *headers,
    const char *body,char **out,size_t *len,int *status,void *ctx){
    (void)headers;(void)body;(void)ctx;*status=200;cJSON *r=cJSON_CreateObject();assert(r);
    if(strstr(url,"/book/info?")){
        assert(!strcmp(method,"GET"));++info_calls;
        cJSON_AddStringToObject(r,"bookId","book_00");
        cJSON_AddStringToObject(r,"title","book_00_refreshed");
        cJSON_AddStringToObject(r,"format","epub");
        cJSON_AddNumberToObject(r,"version",remote_key+1);
    }else{
        assert(strstr(url,"/shelf/sync?")&&strstr(url,"lectureSynckey=0")&&!strstr(url,"onlyBookid=")&&!strcmp(method,"GET"));
        ++get_calls;
        if(fail_sync){cJSON_Delete(r);return ESP_ERR_INVALID_STATE;}
        const char *p=strstr(url,"synckey=");assert(p);unsigned base=(unsigned)strtoul(p+8,NULL,10);
        cJSON_AddNumberToObject(r,"synckey",remote_key);
        if(progress_only){
            cJSON *positions=cJSON_AddArrayToObject(r,"bookProgress"),*position=cJSON_CreateObject();
            cJSON_AddStringToObject(position,"bookId","book_00");cJSON_AddNumberToObject(position,"progress",77);
            cJSON_AddItemToArray(positions,position);
        }else if(base!=remote_key){
            cJSON *books_arr=cJSON_AddArrayToObject(r,"books");
            for(unsigned j=0;j<total_ids;++j){
                unsigned n=reverse_ids?total_ids-1-j:j;if(remove_three&&n==3)continue;
                char id[24];snprintf(id,sizeof(id),"book_%02u",n);
                cJSON *b=cJSON_CreateObject();assert(b);
                cJSON_AddStringToObject(b,"bookId",id);cJSON_AddStringToObject(b,"title",id);
                cJSON_AddStringToObject(b,"format","epub");cJSON_AddNumberToObject(b,"version",remote_key);
                cJSON_AddItemToArray(books_arr,b);
            }
        }
        if(remove_three){cJSON *removed=cJSON_AddArrayToObject(r,"removed");cJSON_AddItemToArray(removed,cJSON_CreateString("book_03"));}
    }
    *out=cJSON_PrintUnformatted(r);cJSON_Delete(r);assert(*out);*len=strlen(*out);
    if(arm_fault>=0&&strstr(url,"/shelf/sync?")){cJSON_Hooks hooks={.malloc_fn=fault_alloc,.free_fn=free};fault_after=arm_fault;cJSON_InitHooks(&hooks);}
    return ESP_OK;
}
static void account(const char *vid){weread_auth_session_t a={0};snprintf(a.vid,sizeof(a.vid),"%s",vid);
    strcpy(a.access_token,"test-token");strcpy(a.refresh_token,"test-refresh");
    assert(weread_auth_save_session(&a)==ESP_OK&&weread_auth_load_session(&a)==ESP_OK);
}
static void reload(void){weread_shelf_clear();assert(weread_shelf_load()==ESP_OK);}
static cJSON *saved(void){char path[512];snprintf(path,sizeof(path),"%s/shelf.json",root);cJSON *s=NULL;
    assert(wr_read_json(path,&s)==ESP_OK);return s;
}
static uint64_t file_hash(void){char path[512];snprintf(path,sizeof(path),"%s/shelf.json",root);FILE *f=fopen(path,"rb");assert(f);uint64_t h=14695981039346656037ULL;int c;while((c=fgetc(f))!=EOF)h=(h^(unsigned char)c)*1099511628211ULL;assert(!ferror(f));fclose(f);return h;}
int main(void){assert(mkdtemp(root));assert(weread_auth_init(root)==ESP_OK);account("123");weread_client_set_transport(transport,NULL);
    assert(weread_shelf_sync_step(true)==ESP_OK&&weread_shelf_count()==45&&!weread_shelf_sync_pending());
    assert(weread_shelf_synckey()==100&&weread_shelf_cache_fresh((uint64_t)clock_now));
    fail_sync=true;assert(weread_shelf_sync_step(false)==ESP_ERR_INVALID_STATE&&weread_shelf_count()==45);fail_sync=false;
    reload();assert(weread_shelf_cache_fresh((uint64_t)clock_now));clock_now+=301;assert(!weread_shelf_cache_fresh((uint64_t)clock_now));
    assert(weread_shelf_sync_step(true)==ESP_OK&&weread_shelf_cache_fresh((uint64_t)clock_now));
    puts("PASS: single-shot streaming sync, reload freshness, and transient failure preservation");
    progress_only=true;remote_key=101;clock_now+=301;reload();
    assert(weread_shelf_sync_step(true)==ESP_OK&&weread_shelf_synckey()==101);
    weread_book_t b;assert(weread_shelf_find("book_00",&b)&&b.progress==77);
    assert(weread_shelf_refresh_book("book_00")==ESP_OK&&info_calls==1&&weread_shelf_find("book_00",&b)&&b.book_version==102);
    progress_only=false;
    remote_key=102;total_ids=46;remove_three=true;reverse_ids=true;
    assert(weread_shelf_sync_step(true)==ESP_OK);
    assert(weread_shelf_synckey()==102&&weread_shelf_count()==45&&!weread_shelf_find("book_03",&b));
    for(unsigned i=0;i<46;++i)if(i!=3){char id[24];snprintf(id,sizeof(id),"book_%02u",i);assert(weread_shelf_find(id,&b)&&b.book_version==102);}
    puts("PASS: new cloud revision refreshes metadata/version and reconciles removals");
    account("456");weread_shelf_clear();assert(weread_shelf_load()!=ESP_OK&&!weread_shelf_count());
    reverse_ids=false;remove_three=false;total_ids=45;
    assert(weread_shelf_sync_step(true)==ESP_OK&&weread_shelf_count()==45);
    puts("PASS: another account cannot reuse previous metadata");
    remote_key=103;total_ids=10;cJSON *seed=saved();char path[512];snprintf(path,sizeof(path),"%s/shelf.json",root);
    unsigned failed=0,succeeded=0;
    for(int nth=0;nth<1200;++nth){weread_shelf_clear();assert(wr_write_json(path,seed)==ESP_OK&&weread_shelf_load()==ESP_OK);uint64_t before=file_hash();
        arm_fault=nth;int err=weread_shelf_sync_step(true);arm_fault=fault_after=-1;cJSON_InitHooks(NULL);
        assert(weread_shelf_count()==45&&weread_shelf_find("book_07",&b));
        if(err!=ESP_OK){++failed;assert(file_hash()==before&&b.book_version==102);}else{++succeeded;assert(b.book_version==103);}
    }assert(failed&&succeeded);printf("PASS: resume JSON OOM sweep: %u failures, %u commits; old durable metadata stays exact on failure\n",failed,succeeded);
    cJSON_Delete(seed);weread_shelf_clear();weread_auth_clear_session();return 0;
}
