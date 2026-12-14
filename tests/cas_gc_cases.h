/* Shared external-C/native packed-GC consumer. Only public APIs are used. */
#define GC_ZERO "0000000000000000000000000000000000000000000000000000000000000000"
#define GC_ONE "1111111111111111111111111111111111111111111111111111111111111111"
typedef struct { char key[1025]; uint64_t size; bool removed; } gc_entry;
typedef struct {
  transport io;
  gc_entry entries[256]; size_t count, page_size, lists, reads, attempts, deletes, cas;
  dml_buffer metadata; const char *etag;
  dml_cas_gc *plan;
  unsigned mode; size_t fail_delete, change_read;
  bool fail_read, fail_list, fail_cas, cas_result, reentry, missing_head;
} gc_transport;
static dml_buffer gc_owned(dml_bytes b) {
  dml_buffer out={0}; if(b.len) { out.data=malloc(b.len); CHECK(out.data); memcpy(out.data,b.data,b.len); out.len=b.len; } return out;
}
static int gc_compare(const void *a,const void *b) { return strcmp(((const gc_entry *)a)->key,((const gc_entry *)b)->key); }
static void gc_add(gc_transport *g,const char *key,uint64_t size) {
  for(size_t i=0;i<g->count;i++) if(!strcmp(g->entries[i].key,key)) { CHECK(g->entries[i].size==size); return; }
  CHECK(g->count<256&&strlen(key)<1025); strcpy(g->entries[g->count].key,key); g->entries[g->count++].size=size;
}
static void gc_setup(gc_transport *g,dml_cas_snapshot *snapshot,const char *data) {
  *g=(gc_transport){.io={.data=data},.page_size=2,.etag="\"original\"",.cas_result=true};
  SERVICE(dml_cas_snapshot_metadata(snapshot,&g->metadata,NULL));
  gc_add(g,"metadata.json",g->metadata.len);
  for(size_t i=0;i<dml_cas_snapshot_pack_count(snapshot);i++) {
    char digest[65],key[75]; dml_cas_pack_info pack={0};
    SERVICE(dml_cas_snapshot_pack(snapshot,i,&pack,NULL)); hex(pack.sha256,32,digest);
    snprintf(key,sizeof(key),"packs/%s",digest); gc_add(g,key,pack.size);
  }
  gc_add(g,"packs/" GC_ZERO,17); gc_add(g,"packs/" GC_ONE,19);
  qsort(g->entries,g->count,sizeof(*g->entries),gc_compare);
}
static dml_service_code gc_list(void *ctx,dml_bytes continuation,size_t limit,dml_buffer *page,dml_service_error *e) {
  gc_transport *g=ctx; CHECK(limit==128); g->lists++;
  if(g->reentry) {
    g->reentry=false; dml_cas_gc_info info={0};
    CHECK(dml_cas_gc_get_info(g->plan,&info,NULL)==DML_SERVICE_INVALID_ARGUMENT); dml_cas_gc_close(g->plan);
  }
  if(g->fail_list)return transport_failure(e);
  if(g->mode>=2&&g->mode<=7) {
    const char *bad=g->mode==2?"{\"objects\":[],\"continuation\":\"cycle\"}":
      g->mode==3?"{\"objects\":[{\"key\":\"a\",\"size\":1},{\"key\":\"a\",\"size\":1}],\"continuation\":null}":
      g->mode==4?"{\"objects\":[{\"key\":\"b\",\"size\":1},{\"key\":\"a\",\"size\":1}],\"continuation\":null}":
      g->mode==5?"{\"objects\":[{\"key\":\"a\",\"size\":true}],\"continuation\":null}":
      g->mode==6?"{\"objects\":[],\"continuation\":null,\"extra\":0}":
      "{\"objects\":[{\"key\":\"a\",\"size\":-1}],\"continuation\":null}";
    *page=gc_owned(bytes(bad)); return DML_SERVICE_OK;
  }
  size_t start=0;
  if(continuation.len) {
    char value[32]; CHECK(continuation.len<sizeof(value)); memcpy(value,continuation.data,continuation.len); value[continuation.len]=0;
    start=(size_t)strtoul(value,NULL,10); CHECK(start<=g->count);
  }
  char raw[32768]; size_t used=(size_t)sprintf(raw,"{\"objects\":["),rows=0,i=start;
  for(;i<g->count&&rows<g->page_size;i++) {
    if(g->entries[i].removed)continue;
    if(g->mode==8&&!strcmp(g->entries[i].key,"metadata.json"))continue;
    used+=(size_t)sprintf(raw+used,"%s{\"key\":\"%s\",\"size\":%llu}",rows?",":"",g->entries[i].key,(unsigned long long)g->entries[i].size); rows++;
  }
  if(i<g->count) used+=(size_t)sprintf(raw+used,"],\"continuation\":\"%zu\"}",g->mode==9?(size_t)1:i);
  else used+=(size_t)sprintf(raw+used,"],\"continuation\":null}");
  CHECK(used<sizeof(raw)); *page=gc_owned(bytes(raw)); return DML_SERVICE_OK;
}
static dml_service_code gc_read(void *ctx,dml_buffer *metadata,dml_buffer *etag,dml_service_error *e) {
  gc_transport *g=ctx; g->reads++; if(g->fail_read)return transport_failure(e);
  *metadata=gc_owned((dml_bytes){g->metadata.data,g->metadata.len});
  *etag=gc_owned(bytes(g->change_read&&g->reads>=g->change_read?"\"changed\"":g->etag)); return DML_SERVICE_OK;
}
static dml_service_code gc_fetch(void *ctx,const uint8_t digest[32],uint64_t size,bool ranged,uint64_t start,uint64_t end,const char *destination,dml_service_error *e) {
  return fetch(&((gc_transport *)ctx)->io,digest,size,ranged,start,end,destination,e);
}
static dml_service_code gc_available(void *ctx,const dml_cas_pack_info *packs,size_t count,bool *flags,dml_service_error *e) {
  gc_transport *g=ctx;
  dml_service_code code=available(&g->io,packs,count,flags,e);
  if(!code&&g->missing_head)flags[0]=false;
  return code;
}
static dml_service_code gc_attempt(void *ctx,dml_service_error *e) { (void)e; ((gc_transport *)ctx)->attempts++; return DML_SERVICE_OK; }
static dml_service_code gc_cas(void *ctx,dml_bytes etag,dml_bytes metadata,bool *published,dml_service_error *e) {
  gc_transport *g=ctx; g->cas++; CHECK(etag.len==strlen(g->etag)&&!memcmp(etag.data,g->etag,etag.len));
  if(g->fail_cas)return transport_failure(e);
  *published=g->cas_result;
  if(*published) {
    dml_buffer_free(&g->metadata); g->metadata=gc_owned(metadata); g->etag="\"expired\"";
    for(size_t i=0;i<g->count;i++)if(!strcmp(g->entries[i].key,"metadata.json"))g->entries[i].size=metadata.len;
  }
  return DML_SERVICE_OK;
}
static dml_service_code gc_delete(void *ctx,dml_bytes key,dml_service_error *e) {
  gc_transport *g=ctx; g->deletes++;
  CHECK(key.len==70&&!memcmp(key.data,"packs/",6));
  if(g->fail_delete==g->deletes)return transport_failure(e);
  bool found=false;
  for(size_t i=0;i<g->count;i++) if(strlen(g->entries[i].key)==key.len&&!memcmp(g->entries[i].key,key.data,key.len)) { CHECK(!g->entries[i].removed); g->entries[i].removed=true; found=true; }
  CHECK(found); return DML_SERVICE_OK;
}
static dml_cas_gc *gc_open_plan(gc_transport *g,dml_cas_snapshot *snapshot,const char *parent,bool deep) {
  dml_cas_gc *plan=NULL; SERVICE(dml_cas_gc_open(snapshot,deep,parent,32u<<20,&plan,NULL)); g->plan=plan; return plan;
}
static void gc_token(dml_buffer *report,char token[65]) {
  char *raw=malloc(report->len+1); CHECK(raw); memcpy(raw,report->data,report->len); raw[report->len]=0;
  char *start=strstr(raw,"\"token\":\""); CHECK(start); memcpy(token,start+9,64); token[64]=0; free(raw);
}
static bool gc_contains(const dml_buffer *report,const char *text) {
  char *raw=malloc(report->len+1); CHECK(raw); memcpy(raw,report->data,report->len); raw[report->len]=0;
  bool found=strstr(raw,text)!=NULL; free(raw); return found;
}
static dml_service_code gc_inspect_plan(dml_cas_gc *plan,gc_transport *g,dml_buffer *out,dml_service_error *e) {
  return dml_cas_gc_inspect(plan,gc_list,gc_fetch,gc_available,gc_read,g,out,e);
}
static dml_service_code gc_run(dml_cas_gc *plan,gc_transport *g,const char *token,uint64_t now,dml_buffer *out,dml_service_error *e) {
  return dml_cas_gc_collect(plan,bytes(token),true,now,gc_list,gc_fetch,gc_available,gc_read,gc_attempt,gc_cas,gc_delete,g,out,e);
}
static void gc_done(gc_transport *g,dml_cas_gc *plan) { dml_cas_gc_close(plan); dml_buffer_free(&g->metadata); }
static void gc_contract(dml_cas_snapshot *snapshot,const char *data,const char *parent) {
  gc_transport g; dml_buffer report={0},out={0}; dml_cas_gc *plan=NULL;
  char token[65],deep_token[65]; size_t catalog=dml_cas_snapshot_pack_count(snapshot); CHECK(catalog>0);
  gc_setup(&g,snapshot,data); plan=gc_open_plan(&g,snapshot,parent,false); g.reentry=true;
  SERVICE(gc_inspect_plan(plan,&g,&report,NULL)); gc_token(&report,token);
  CHECK(gc_contains(&report,"\"deep\":false")&&gc_contains(&report,"\"target\":")&&gc_contains(&report,"\"unreachable\":{\"bytes\":36,\"count\":2}"));
  CHECK(g.io.indexes==catalog&&g.io.bodies==0&&g.io.heads==catalog&&!g.attempts);
  dml_buffer_free(&report); SERVICE(gc_run(plan,&g,token,1,&out,NULL)); dml_buffer_free(&out);
  CHECK(g.deletes==2&&g.attempts==2&&g.io.bodies==0);
  dml_buffer key={0}; SERVICE(dml_cas_gc_removed_key(plan,0,&key,NULL)); CHECK(key.len==70&&!memcmp(key.data,"packs/" GC_ZERO,70)); dml_buffer_free(&key);
  SERVICE(dml_cas_gc_removed_key(plan,1,&key,NULL)); CHECK(key.len==70&&!memcmp(key.data,"packs/" GC_ONE,70)); dml_buffer_free(&key);
  CHECK(dml_cas_gc_removed_key(plan,2,&key,NULL)==DML_SERVICE_NOT_FOUND&&!key.data);
  SERVICE(dml_cas_gc_finish(plan,true,NULL)); dml_cas_gc_info info={0}; SERVICE(dml_cas_gc_get_info(plan,&info,NULL));
  CHECK(info.removed==2&&info.removed_bytes==36&&info.attempted&&!info.unknown&&info.closed); gc_done(&g,plan);

  gc_setup(&g,snapshot,data); plan=gc_open_plan(&g,snapshot,parent,true);
  SERVICE(gc_inspect_plan(plan,&g,&report,NULL)); gc_token(&report,deep_token);
  CHECK(gc_contains(&report,"\"deep\":true")&&strcmp(token,deep_token)&&g.io.bodies==catalog);
  dml_buffer_free(&report); CHECK(gc_run(plan,&g,token,1,&out,NULL)==DML_SERVICE_CORE_ERROR&&!out.data&&!g.deletes); gc_done(&g,plan);

  for(unsigned mode=2;mode<=9;mode++) {
    gc_setup(&g,snapshot,data); plan=gc_open_plan(&g,snapshot,parent,false); g.mode=mode;
    dml_service_code c=gc_inspect_plan(plan,&g,&report,NULL);
    CHECK(c==(mode==8?DML_SERVICE_INTEGRITY_ERROR:DML_SERVICE_PROTOCOL_ERROR)&&!report.data&&!g.attempts); gc_done(&g,plan);
  }
  const char *foreign[]={"notes.txt","pieces/" GC_ZERO,"manifests/" GC_ONE};
  for(size_t i=0;i<3;i++) {
    gc_setup(&g,snapshot,data); gc_add(&g,foreign[i],7); qsort(g.entries,g.count,sizeof(*g.entries),gc_compare);
    plan=gc_open_plan(&g,snapshot,parent,false); SERVICE(gc_inspect_plan(plan,&g,&report,NULL));
    CHECK(gc_contains(&report,"\"collectible\":false")&&gc_contains(&report,"\"token\":null")); dml_buffer_free(&report);
    CHECK(gc_run(plan,&g,token,1,&out,NULL)==DML_SERVICE_CORE_ERROR&&!out.data&&!g.deletes); gc_done(&g,plan);
  }
  for(unsigned fault=0;fault<6;fault++) {
    gc_setup(&g,snapshot,data); plan=gc_open_plan(&g,snapshot,parent,false);
    if(fault==0)g.fail_list=true;
    if(fault==1)g.fail_read=true;
    if(fault==2)g.change_read=1;
    if(fault==3)g.missing_head=true;
    if(fault>=4)for(size_t i=0;i<g.count;i++)if(!strncmp(g.entries[i].key,"packs/",6)&&strcmp(g.entries[i].key,"packs/" GC_ZERO)&&strcmp(g.entries[i].key,"packs/" GC_ONE)) {
      if(fault==4)g.entries[i].removed=true; else g.entries[i].size++; break;
    }
    dml_service_code code=gc_inspect_plan(plan,&g,&report,NULL);
    CHECK(code==(fault<2?DML_SERVICE_TRANSPORT_ERROR:fault==2?DML_SERVICE_CORE_ERROR:DML_SERVICE_INTEGRITY_ERROR)&&!report.data&&!g.attempts); gc_done(&g,plan);
  }
  for(unsigned fault=0;fault<3;fault++) {
    gc_setup(&g,snapshot,data); plan=gc_open_plan(&g,snapshot,parent,false);
    if(fault<2)g.fail_delete=fault+1; else g.change_read=3;
    CHECK(gc_run(plan,&g,token,1,&out,NULL)==(fault<2?DML_SERVICE_TRANSPORT_ERROR:DML_SERVICE_CORE_ERROR)&&!out.data);
    info=(dml_cas_gc_info){0}; SERVICE(dml_cas_gc_get_info(plan,&info,NULL)); CHECK(info.terminal&&info.removed==(fault==0?0:1));
    if(fault<2)CHECK(info.unknown);
    CHECK(gc_run(plan,&g,token,1,&out,NULL)==DML_SERVICE_INVALID_ARGUMENT); gc_done(&g,plan);
  }
  gc_setup(&g,snapshot,data); plan=gc_open_plan(&g,snapshot,parent,false);
  SERVICE(gc_run(plan,&g,token,1,&out,NULL)); dml_buffer_free(&out);
  CHECK(dml_cas_gc_finish(plan,false,NULL)==DML_SERVICE_TRANSPORT_ERROR); info=(dml_cas_gc_info){0};
  SERVICE(dml_cas_gc_get_info(plan,&info,NULL)); CHECK(info.unknown&&info.closed); gc_done(&g,plan);
  CHECK(dml_cas_gc_request_validate(bytes(token),false,NULL)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_cas_gc_request_validate(bytes("bad"),true,NULL)==DML_SERVICE_INVALID_ARGUMENT);
  plan=NULL; CHECK(dml_cas_gc_open(snapshot,false,parent,1048575,&plan,NULL)==DML_SERVICE_INVALID_BOUNDS&&!plan);
  CHECK(dml_cas_gc_open(NULL,false,parent,32u<<20,&plan,NULL)==DML_SERVICE_INVALID_ARGUMENT&&!plan);
}
#undef GC_ZERO
#undef GC_ONE
