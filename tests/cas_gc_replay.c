/* Test-only dispatcher: exactly one stateful public C API call per argument. */
#include <dml/cas.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define ZERO "0000000000000000000000000000000000000000000000000000000000000000"
#define ONE "1111111111111111111111111111111111111111111111111111111111111111"
#define EMPTY "{\"heads\":{},\"packs\":{},\"profile\":\"dml-cas-packed-v1\",\"receipts\":{},\"tags\":{},\"version\":1}"
#define TARGET "{\"backend\":\"plugin\",\"label\":\"replay\"}"
static dml_bytes bytes(const char *s) { return (dml_bytes){(const uint8_t *)s,strlen(s)}; }
static dml_buffer owned(const char *s) {
  dml_buffer b={0}; b.len=strlen(s); b.data=malloc(b.len); if(!b.data)exit(4); memcpy(b.data,s,b.len); return b;
}
static const char *mode;
static unsigned deletes;
static dml_service_code listing(void *ctx,dml_bytes token,size_t limit,dml_buffer *out,dml_service_error *e) {
  (void)ctx;(void)e; if(token.len||limit!=128)exit(5);
  char page[1024];
  if(!strcmp(mode,"badpage")) *out=owned("{\"objects\":[],\"continuation\":\"cycle\"}");
  else {
    int n;
    if(!strcmp(mode,"foreign"))
      n=snprintf(page,sizeof(page),"{\"objects\":[{\"key\":\"foreign\",\"size\":1},{\"key\":\"metadata.json\",\"size\":%zu}],\"continuation\":null}",strlen(EMPTY));
    else n=snprintf(page,sizeof(page),"{\"objects\":[{\"key\":\"metadata.json\",\"size\":%zu},{\"key\":\"packs/" ZERO "\",\"size\":17},{\"key\":\"packs/" ONE "\",\"size\":19}],\"continuation\":null}",strlen(EMPTY));
    if(n<0||(size_t)n>=sizeof(page))exit(5);
    *out=owned(page);
  }
  return DML_SERVICE_OK;
}
static dml_service_code read_metadata(void *ctx,dml_buffer *metadata,dml_buffer *etag,dml_service_error *e) {
  (void)ctx;(void)e; *metadata=owned(EMPTY); *etag=owned(!strcmp(mode,"stale")?"\"changed\"":"\"original\""); return DML_SERVICE_OK;
}
static dml_service_code fetch(void *ctx,const uint8_t digest[32],uint64_t size,bool ranged,uint64_t start,uint64_t end,const char *path,dml_service_error *e) {
  (void)ctx;(void)digest;(void)size;(void)ranged;(void)start;(void)end;(void)path;(void)e; exit(6);
}
static dml_service_code available(void *ctx,const dml_cas_pack_info *packs,size_t count,bool *flags,dml_service_error *e) {
  (void)ctx;(void)packs;(void)count;(void)flags;(void)e; exit(6);
}
static dml_service_code attempt(void *ctx,dml_service_error *e) { (void)ctx;(void)e; return DML_SERVICE_OK; }
static dml_service_code metadata_cas(void *ctx,dml_bytes etag,dml_bytes metadata,bool *published,dml_service_error *e) {
  (void)ctx;(void)etag;(void)metadata;(void)published;(void)e; exit(7);
}
static dml_service_code delete_object(void *ctx,dml_bytes key,dml_service_error *e) {
  (void)ctx; if(key.len!=70||memcmp(key.data,"packs/",6))exit(8); deletes++;
  if(!strcmp(mode,"partial")&&deletes==2) { if(e)e->code=DML_SERVICE_TRANSPORT_ERROR; return DML_SERVICE_TRANSPORT_ERROR; }
  return DML_SERVICE_OK;
}
int main(int argc,char **argv) {
  if(argc<4)return 2;
  mode=argv[1]; const char *token=argv[2];
  dml_cas_snapshot *snapshot=NULL; dml_cas_gc *plan=NULL; dml_buffer out={0};
  for(int i=3;i<argc;i++) {
    const char *op=argv[i]; dml_service_code code=DML_SERVICE_OK; dml_cas_gc_info info={0};
    bool json=false,key=false; dml_service_error error={0};
    if(!strcmp(op,"snapshot"))code=dml_cas_snapshot_open(bytes(EMPTY),bytes("\"original\""),bytes(TARGET),&snapshot,&error);
    else if(!strcmp(op,"open")||!strcmp(op,"open_deep"))code=dml_cas_gc_open(snapshot,!strcmp(op,"open_deep"),NULL,32u<<20,&plan,&error);
    else if(!strcmp(op,"inspect")) { code=dml_cas_gc_inspect(plan,listing,fetch,available,read_metadata,NULL,&out,&error); json=!code; }
    else if(!strcmp(op,"collect")||!strcmp(op,"stale_token")||!strcmp(op,"no_quiescence")) {
      code=dml_cas_gc_collect(plan,bytes(!strcmp(op,"stale_token")?ZERO:token),strcmp(op,"no_quiescence")!=0,1,listing,fetch,available,read_metadata,attempt,metadata_cas,delete_object,NULL,&out,&error); json=!code;
    } else if(!strcmp(op,"info"))code=dml_cas_gc_get_info(plan,&info,&error);
    else if(!strcmp(op,"key0")||!strcmp(op,"key1")||!strcmp(op,"key2")) { code=dml_cas_gc_removed_key(plan,(uint64_t)(op[3]-'0'),&out,&error); key=!code; }
    else if(!strcmp(op,"report")) { code=dml_cas_gc_report(plan,&out,&error); json=!code; }
    else if(!strcmp(op,"finish")||!strcmp(op,"bad_close"))code=dml_cas_gc_finish(plan,strcmp(op,"bad_close")!=0,&error);
    else if(!strcmp(op,"free"))dml_buffer_free(&out);
    else if(!strcmp(op,"close")) { dml_cas_gc_close(plan); plan=NULL; }
    else if(!strcmp(op,"snapshot_close")) { dml_cas_snapshot_close(snapshot); snapshot=NULL; }
    else return 2;
    printf("{\"op\":\"%s\",\"status\":\"%s\",\"removed\":%llu,\"removed_bytes\":%llu,\"attempted\":%s,\"unknown\":%s,\"terminal\":%s,\"closed\":%s,\"payload\":",op,dml_service_code_name(code),(unsigned long long)info.removed,(unsigned long long)info.removed_bytes,info.attempted?"true":"false",info.unknown?"true":"false",info.terminal?"true":"false",info.closed?"true":"false");
    if(json)fwrite(out.data,1,out.len,stdout); else fputs("null",stdout);
    fputs(",\"key\":\"",stdout); if(key)fwrite(out.data,1,out.len,stdout); fputs("\"}\n",stdout);
  }
  return snapshot||plan||out.data?3:0;
}
