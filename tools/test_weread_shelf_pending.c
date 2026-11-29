/* SPDX-License-Identifier: LicenseRef-Kiikoread-Personal-Study-1.0 */
#include "weread_shelf.h"
#include "weread_auth.h"
#include "weread_client.h"
#include "weread_store.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <time.h>
static time_t now=1800000000;
static time_t test_time(time_t *out){if(out)*out=now;return now;}
#define time test_time
#include "weread_shelf.c"
#undef time
static char root[]="/tmp/weread-pending-XXXXXX";
static const char *native_reply,*detail_reply;
static int fault_after=-1,arm_native=-1;
static unsigned detail_calls,requested_a,requested_b;
static char last_url[256];
static void *fault_alloc(size_t n){if(fault_after==0)return NULL;if(fault_after>0)--fault_after;return malloc(n);}
static esp_err_t transport(const char *url,const char *method,const char *headers,const char *body,char **out,size_t *length,int *status,void *ctx){
    (void)method;(void)headers;(void)body;(void)ctx;bool detail=strstr(url,"/book/info")!=NULL;
    if(detail){++detail_calls;++requested_b;}
    else snprintf(last_url,sizeof(last_url),"%s",url);
    *out=strdup(detail?detail_reply:native_reply);assert(*out);*length=strlen(*out);*status=200;
    if(!detail&&arm_native>=0){fault_after=arm_native;cJSON_Hooks hooks={.malloc_fn=fault_alloc,.free_fn=free};cJSON_InitHooks(&hooks);}
    return ESP_OK;
}
static void account(void){weread_auth_session_t a={.vid="123",.access_token="token",.refresh_token="refresh"};assert(weread_auth_save_session(&a)==ESP_OK&&weread_auth_load_session(&a)==ESP_OK);}
static void path(char *out,const char *leaf){snprintf(out,512,"%s/%s",root,leaf);}
static uint64_t hash(void){char p[512];path(p,"shelf.json");FILE *f=fopen(p,"rb");assert(f);uint64_t h=14695981039346656037ULL;int ch;while((ch=fgetc(f))!=EOF)h=(h^(unsigned char)ch)*1099511628211ULL;assert(!ferror(f));fclose(f);return h;}
static void seed(const char *text){weread_shelf_clear();char p[512];path(p,"shelf.json");cJSON *j=cJSON_Parse(text);assert(j&&wr_write_json(p,j)==ESP_OK);cJSON_Delete(j);assert(weread_shelf_load()==ESP_OK);}
static void reload(void){weread_shelf_clear();assert(weread_shelf_load()==ESP_OK);}
static const char *base="{\"vid\":\"123\",\"synckey\":10,\"books\":[{\"bookId\":\"A\",\"title\":\"Old\",\"format\":\"epub\",\"bookVersion\":10}]}";
static void queue_progress(void){
    seed(base);
    // Test bookProgress appearing BEFORE books in /shelf/sync stream + out-of-order progress merge!
    native_reply="{\"synckey\":20,\"bookProgress\":[{\"bookId\":\"B\",\"progress\":86,\"updateTime\":44}],\"books\":[{\"bookId\":\"B\",\"title\":\"BookB\",\"format\":\"epub\",\"version\":1},{\"bookId\":\"C\",\"title\":\"BookC\",\"format\":\"epub\"}]}";
    assert(weread_shelf_sync(false)==ESP_OK&&weread_shelf_synckey()==20&&weread_shelf_count()==3);
    weread_book_t b;
    assert(weread_shelf_find("B",&b)&&b.progress==86&&b.read_update_time==44&&b.book_version==1);
    reload();
    native_reply="{\"synckey\":21,\"bookProgress\":[{\"bookId\":\"B\",\"progress\":88,\"updateTime\":45}]}";
    assert(weread_shelf_sync(false)==ESP_OK&&weread_shelf_synckey()==21);
    reload();assert(weread_shelf_find("B",&b)&&b.progress==88&&b.read_update_time==45);
    detail_reply="{\"bookId\":\"B\",\"title\":\"BookB2\",\"format\":\"epub\",\"version\":2,\"readingProgress\":{\"bookId\":\"B\",\"progress\":99,\"updateTime\":50}}";
    assert(weread_shelf_refresh_book("B")==ESP_OK&&weread_shelf_find("B",&b)&&b.progress==99&&b.book_version==2);
    assert(requested_a==0&&requested_b==1);
    reload();
    puts("PASS: out-of-order bookProgress merges with books and /book/info refreshes single book");
}
static void removals(void){
    const char *responses[]={
        "{\"synckey\":11,\"removed\":[\"A\"]}",
        "{\"synckey\":11,\"lectureBooks\":[\"A\"]}",
        "{\"synckey\":11,\"books\":[{\"bookId\":\"A\",\"type\":1,\"format\":\"epub\"}]}",
        "{\"synckey\":11,\"books\":[{\"bookId\":\"A\",\"format\":\"audio\"}]}",
        "{\"synckey\":11,\"books\":[{\"bookId\":\"A\",\"format\":\"pdf\"}]}"
    };
    for(unsigned i=0;i<sizeof(responses)/sizeof(*responses);++i){
        seed(base);native_reply=responses[i];
        assert(weread_shelf_sync(false)==ESP_OK&&weread_shelf_count()==0&&weread_shelf_synckey()==11);
        reload();
    }
    puts("PASS: removed/lecture/type!=0/audio/pdf remove book and advance cursor");
}
static void native_oom(void){unsigned failed=0,success=0;
    native_reply="{\"synckey\":11,\"bookProgress\":[{\"bookId\":\"B\",\"progress\":86}],\"books\":[{\"bookId\":\"B\",\"title\":\"B\",\"format\":\"epub\"},{\"bookId\":\"C\",\"title\":\"C\",\"format\":\"epub\"}]}";
    for(int nth=0;nth<300;++nth){seed(base);uint64_t before=hash();arm_native=nth;int err=weread_shelf_sync(false);arm_native=fault_after=-1;cJSON_InitHooks(NULL);
        if(err!=ESP_OK){++failed;assert(hash()==before&&weread_shelf_synckey()==10&&weread_shelf_count()==1);}else{++success;assert(weread_shelf_synckey()==11&&weread_shelf_count()==3);}reload();}
    assert(failed&&success);printf("PASS: E-Ink streaming 300 JSON OOM sweep: %u unchanged durable hashes/%u complete commits\n",failed,success);
    seed(base);char p[512];path(p,"shelf.json.tmp");assert(!mkdir(p,0700));uint64_t before=hash();assert(weread_shelf_sync(false)!=ESP_OK&&hash()==before&&weread_shelf_synckey()==10);assert(!rmdir(p));reload();
    puts("PASS: failed file transaction never advances durable or in-memory cursor");
}
static char *large(bool native,unsigned start,unsigned count){cJSON *r=cJSON_CreateObject();assert(r);cJSON_AddNumberToObject(r,"synckey",30);if(!native)cJSON_AddStringToObject(r,"vid","123");
    cJSON *a=cJSON_AddArrayToObject(r,"books");for(unsigned i=start;i<start+count;++i){char id[32];snprintf(id,sizeof(id),"book_%04u",i);cJSON *v=cJSON_CreateObject();cJSON_AddStringToObject(v,"bookId",id);cJSON_AddStringToObject(v,"title",id);cJSON_AddStringToObject(v,"format","epub");assert(cJSON_AddItemToArray(a,v));}
    char *s=cJSON_PrintUnformatted(r);assert(s);cJSON_Delete(r);return s;
}
static void limits(void){char *old=large(false,0,1024);seed(old);free(old);uint64_t before=hash();
    native_reply="{\"synckey\":31,\"books\":[{\"bookId\":\"extra\",\"title\":\"E\",\"format\":\"epub\"}]}";
    assert(weread_shelf_sync(false)==ESP_ERR_INVALID_SIZE&&hash()==before&&weread_shelf_count()==1024);reload();
    char *replacement=large(true,1024,1024);native_reply=replacement;
    assert(weread_shelf_sync(false)==ESP_ERR_INVALID_SIZE);
    assert(weread_shelf_sync(true)==ESP_OK&&weread_shelf_count()==1024&&weread_shelf_synckey()==30);reload();
    free(replacement);
    replacement=large(true,0,1025);native_reply=replacement;before=hash();assert(weread_shelf_sync(true)==ESP_ERR_INVALID_SIZE&&hash()==before);free(replacement);
    puts("PASS: 1024 limit, full replacement and rollback preserve durable cursor and count");
}
int main(void){assert(mkdtemp(root));assert(weread_auth_init(root)==ESP_OK);account();weread_client_set_transport(transport,NULL);queue_progress();removals();native_oom();limits();weread_shelf_clear();weread_auth_clear_session();return 0;}
