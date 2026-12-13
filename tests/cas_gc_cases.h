/* Shared installed/native GC boundary consumer; fixtures own their byte IO. */
typedef struct { char key[75]; uint64_t size; bool removed; } gc_entry;
typedef struct {
  transport io;
  gc_entry entries[64]; size_t count, page_size, lists, reads, attempts, deletes, cas;
  dml_buffer metadata; const char *etag;
  dml_cas_gc *plan;
  unsigned mode; size_t fail_delete, change_read;
  bool fail_read, fail_list, fail_cas, cas_result, reentry;
} gc_transport;
static dml_buffer gc_owned(dml_bytes b) {
  dml_buffer out={0}; if(b.len) { out.data=malloc(b.len); CHECK(out.data); memcpy(out.data,b.data,b.len); out.len=b.len; } return out;
}
static int gc_compare(const void *a,const void *b) { return strcmp(((const gc_entry *)a)->key,((const gc_entry *)b)->key); }
static void gc_add(gc_transport *g,const char *key,uint64_t size) {
  for(size_t i=0;i<g->count;i++) if(!strcmp(g->entries[i].key,key)) { CHECK(g->entries[i].size==size); return; }
  CHECK(g->count<64&&strlen(key)<75); strcpy(g->entries[g->count].key,key); g->entries[g->count++].size=size;
}
static void gc_setup(gc_transport *g,dml_cas_snapshot *snapshot,const char *data,const dml_capture_result *capture) {
  *g=(gc_transport){.io={.data=data},.page_size=3,.etag="\"original\"",.cas_result=true};
  SERVICE(dml_cas_snapshot_metadata(snapshot,&g->metadata,NULL));
  gc_add(g,"metadata.json",g->metadata.len);
  for(size_t i=0;i<3;i++) {
    char digest[65],key[75],source[8192];
    const dml_manifest_info *info=&capture->per_root[i]; hex(info->manifest_sha256,32,digest);
    snprintf(key,sizeof(key),"manifests/%s",digest); gc_add(g,key,info->manifest_bytes);
    snprintf(source,sizeof(source),"%s/%s",data,key);
    dml_manifest *manifest=NULL; SERVICE(dml_manifest_open(source,info->manifest_sha256,&manifest,NULL));
    for(;;) {
      bool has=false; dml_manifest_row row={0};
      SERVICE(dml_manifest_next(manifest,&has,&row,NULL)); if(!has)break;
      hex(row.sha256,32,digest); snprintf(key,sizeof(key),"pieces/%s",digest); gc_add(g,key,row.size);
    }
    dml_manifest_close(manifest);
  }
  gc_add(g,"manifests/" HASH,17); gc_add(g,"pieces/" HASH,19);
  qsort(g->entries,g->count,sizeof(*g->entries),gc_compare);
}
static dml_service_code gc_list(void *ctx,dml_bytes continuation,size_t limit,dml_buffer *page,dml_service_error *e) {
  gc_transport *g=ctx; CHECK(limit==128); g->lists++;
  if(g->reentry) {
    g->reentry=false; dml_cas_gc_info info={0};
    CHECK(dml_cas_gc_get_info(g->plan,&info,NULL)==DML_SERVICE_INVALID_ARGUMENT); dml_cas_gc_close(g->plan);
  }
  if(g->fail_list)return transport_failure(e);
  if(g->mode==13||g->mode==14) {
    char raw[16384]; size_t used=(size_t)sprintf(raw,"{\"objects\":[");
    if(g->mode==13&&!continuation.len) {
      used+=(size_t)sprintf(raw+used,"{\"key\":\""); memset(raw+used,'a',1024); used+=1024;
      used+=(size_t)sprintf(raw+used,"\",\"size\":0}],\"continuation\":\""); memset(raw+used,'x',2048); used+=2048;
      used+=(size_t)sprintf(raw+used,"\"}");
    } else if(g->mode==14&&!continuation.len) {
      for(unsigned i=0;i<128;i++)used+=(size_t)sprintf(raw+used,"%s{\"key\":\"f%03u\",\"size\":0}",i?",":"",i);
      used+=(size_t)sprintf(raw+used,"],\"continuation\":\"next\"}");
    } else {
      CHECK(continuation.len==(g->mode==13?2048:4));
      if(g->mode==14)used+=(size_t)sprintf(raw+used,"{\"key\":\"f128\",\"size\":0},");
      used+=(size_t)sprintf(raw+used,"{\"key\":\"metadata.json\",\"size\":128}],\"continuation\":null}");
    }
    CHECK(used<sizeof(raw)); *page=gc_owned(bytes(raw)); return DML_SERVICE_OK;
  }
  if(g->mode>=10&&g->mode<=12) {
    char raw[16384]; size_t used=(size_t)sprintf(raw,"{\"objects\":[");
    if(g->mode==10) {
      for(unsigned i=0;i<129;i++)used+=(size_t)sprintf(raw+used,"%s{\"key\":\"x%03u\",\"size\":0}",i?",":"",i);
      used+=(size_t)sprintf(raw+used,"],\"continuation\":null}");
    } else if(g->mode==11) {
      used+=(size_t)sprintf(raw+used,"{\"key\":\"a\",\"size\":0}],\"continuation\":\"");
      memset(raw+used,'x',2049); used+=2049; used+=(size_t)sprintf(raw+used,"\"}");
    } else {
      used+=(size_t)sprintf(raw+used,"{\"key\":\""); memset(raw+used,'x',1025); used+=1025;
      used+=(size_t)sprintf(raw+used,"\",\"size\":0}],\"continuation\":null}");
    }
    CHECK(used<sizeof(raw)); *page=gc_owned(bytes(raw)); return DML_SERVICE_OK;
  }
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
  char raw[16384]; size_t used=(size_t)sprintf(raw,"{\"objects\":["); size_t rows=0,i=start;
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
static dml_service_code gc_fetch(void *ctx,dml_cas_object object,const uint8_t digest[32],uint64_t size,const char *destination,dml_service_error *e) {
  return fetch(&((gc_transport *)ctx)->io,object,digest,size,destination,e);
}
static dml_service_code gc_attempt(void *ctx,dml_service_error *e) { (void)e; ((gc_transport *)ctx)->attempts++; return DML_SERVICE_OK; }
static dml_service_code gc_cas(void *ctx,dml_bytes etag,dml_bytes metadata,bool *published,dml_service_error *e) {
  gc_transport *g=ctx; g->cas++; CHECK(etag.len==strlen(g->etag)&&!memcmp(etag.data,g->etag,etag.len));
  if(g->fail_cas)return transport_failure(e);
  *published=g->cas_result;
  if(*published) { dml_buffer_free(&g->metadata); g->metadata=gc_owned(metadata); g->etag="\"expired\""; }
  return DML_SERVICE_OK;
}
static dml_service_code gc_delete(void *ctx,dml_bytes key,dml_service_error *e) {
  gc_transport *g=ctx; g->deletes++;
  CHECK((key.len==74&&!memcmp(key.data,"manifests/",10))||(key.len==71&&!memcmp(key.data,"pieces/",7)));
  if(g->fail_delete==g->deletes)return transport_failure(e);
  bool found=false;
  for(size_t i=0;i<g->count;i++) if(strlen(g->entries[i].key)==key.len&&!memcmp(g->entries[i].key,key.data,key.len)) { CHECK(!g->entries[i].removed); g->entries[i].removed=true; found=true; }
  CHECK(found); return DML_SERVICE_OK;
}
static dml_cas_gc *gc_open_plan(gc_transport *g,dml_cas_snapshot *snapshot,const char *parent) {
  dml_cas_gc *plan=NULL; SERVICE(dml_cas_gc_open(snapshot,parent,32u<<20,&plan,NULL)); g->plan=plan; return plan;
}
static void gc_token(dml_buffer *report,char token[65]) {
  char *raw=malloc(report->len+1); CHECK(raw); memcpy(raw,report->data,report->len); raw[report->len]=0;
  char *start=strstr(raw,"\"token\":\""); CHECK(start); memcpy(token,start+9,64); token[64]=0; free(raw);
}
static dml_service_code gc_run(dml_cas_gc *plan,gc_transport *g,const char *token,uint64_t now,dml_buffer *out,dml_service_error *e) {
  return dml_cas_gc_collect(plan,bytes(token),true,now,gc_list,gc_fetch,gc_read,gc_attempt,gc_cas,gc_delete,g,out,e);
}
static void gc_done(gc_transport *g,dml_cas_gc *plan) { dml_cas_gc_close(plan); dml_buffer_free(&g->metadata); }
static void gc_contract(dml_cas_snapshot *snapshot,const char *data,const char *parent,const dml_capture_result *capture) {
  gc_transport g; gc_setup(&g,snapshot,data,capture); dml_cas_gc *plan=gc_open_plan(&g,snapshot,parent);
  dml_buffer report={0},out={0}; g.reentry=true;
  SERVICE(dml_cas_gc_inspect(plan,gc_list,gc_fetch,gc_read,&g,&report,NULL));
  char token[65]; gc_token(&report,token); CHECK(g.io.manifests==3&&g.io.pieces==9&&g.lists>1&&!g.attempts);
  SERVICE(gc_run(plan,&g,token,1,&out,NULL)); CHECK(g.deletes==2&&g.attempts==2&&!g.cas);
  dml_cas_gc_info info={0}; SERVICE(dml_cas_gc_get_info(plan,&info,NULL)); CHECK(info.removed==2&&info.removed_bytes==36&&info.terminal&&!info.unknown);
  dml_buffer key={0}; SERVICE(dml_cas_gc_removed_key(plan,0,&key,NULL)); CHECK(key.len==74&&!memcmp(key.data,"manifests/" HASH,key.len)); dml_buffer_free(&key);
  SERVICE(dml_cas_gc_removed_key(plan,1,&key,NULL)); CHECK(key.len==71&&!memcmp(key.data,"pieces/" HASH,key.len)); dml_buffer_free(&key);
  CHECK(dml_cas_gc_removed_key(plan,2,&key,NULL)==DML_SERVICE_NOT_FOUND);
  SERVICE(dml_cas_gc_finish(plan,true,NULL)); CHECK(gc_run(plan,&g,token,1,&key,NULL)==DML_SERVICE_INVALID_ARGUMENT);
  gc_done(&g,plan); CHECK(report.data&&out.data); dml_buffer_free(&out); dml_buffer_free(&report);
  /* A partial failed sweep exposes exactly the acknowledged prefix, never the
   * second key whose delete response was lost. The token is spent. */
  gc_setup(&g,snapshot,data,capture); plan=gc_open_plan(&g,snapshot,parent);
  SERVICE(dml_cas_gc_inspect(plan,gc_list,gc_fetch,gc_read,&g,&report,NULL)); gc_token(&report,token); dml_buffer_free(&report);
  g.fail_delete=2; dml_service_error error={0};
  CHECK(gc_run(plan,&g,token,1,&out,&error)==DML_SERVICE_TRANSPORT_ERROR&&!out.data&&!out.len);
  CHECK(!strcmp(error.detail,"injected read failure")); info=(dml_cas_gc_info){0}; SERVICE(dml_cas_gc_get_info(plan,&info,NULL));
  CHECK(info.removed==1&&info.removed_bytes==17&&info.unknown&&info.attempted&&g.deletes==2);
  SERVICE(dml_cas_gc_removed_key(plan,0,&key,NULL)); CHECK(key.len==74); dml_buffer_free(&key);
  CHECK(dml_cas_gc_removed_key(plan,1,&key,NULL)==DML_SERVICE_NOT_FOUND);
  CHECK(gc_run(plan,&g,token,1,&out,NULL)==DML_SERVICE_INVALID_ARGUMENT&&g.deletes==2); SERVICE(dml_cas_gc_finish(plan,true,NULL)); gc_done(&g,plan);
  for(unsigned mode=2;mode<=12;mode++) {
    gc_setup(&g,snapshot,data,capture); g.mode=mode; plan=gc_open_plan(&g,snapshot,parent);
    CHECK(dml_cas_gc_inspect(plan,gc_list,gc_fetch,gc_read,&g,&report,&error)==(mode==8?DML_SERVICE_INTEGRITY_ERROR:DML_SERVICE_PROTOCOL_ERROR));
    CHECK(!report.data&&!g.attempts); gc_done(&g,plan);
  }
  /* Foreign names are findings; a safe token never exists for that namespace. */
  gc_setup(&g,snapshot,data,capture); gc_add(&g,"foreign",1); qsort(g.entries,g.count,sizeof(*g.entries),gc_compare); plan=gc_open_plan(&g,snapshot,parent);
  SERVICE(dml_cas_gc_inspect(plan,gc_list,gc_fetch,gc_read,&g,&report,NULL));
  char *text=malloc(report.len+1); CHECK(text); memcpy(text,report.data,report.len); text[report.len]=0;
  CHECK(strstr(text,"\"collectible\":false")&&strstr(text,"\"token\":null")&&strstr(text,"\"foreign_keys\":[\"foreign\"]")); free(text); dml_buffer_free(&report);
  CHECK(gc_run(plan,&g,HASH,1,&out,&error)==DML_SERVICE_CORE_ERROR&&!g.attempts); gc_done(&g,plan);
  /* Shape/quiescence and stale tokens reject before writes. Metadata changes
   * during sweep stop before the next key; dirty session close remains unknown. */
  gc_setup(&g,snapshot,data,capture); plan=gc_open_plan(&g,snapshot,parent);
  CHECK(dml_cas_gc_collect(plan,bytes(HASH),false,1,gc_list,gc_fetch,gc_read,gc_attempt,gc_cas,gc_delete,&g,&out,&error)==DML_SERVICE_INVALID_ARGUMENT&&!g.lists);
  CHECK(gc_run(plan,&g,HASH,1,&out,&error)==DML_SERVICE_CORE_ERROR&&!g.attempts); gc_done(&g,plan);
  gc_setup(&g,snapshot,data,capture); plan=gc_open_plan(&g,snapshot,parent); g.change_read=1;
  CHECK(dml_cas_gc_inspect(plan,gc_list,gc_fetch,gc_read,&g,&report,&error)==DML_SERVICE_CORE_ERROR&&error.cause==DML_INVALID_STATE); gc_done(&g,plan);
  gc_setup(&g,snapshot,data,capture); plan=gc_open_plan(&g,snapshot,parent);
  SERVICE(dml_cas_gc_inspect(plan,gc_list,gc_fetch,gc_read,&g,&report,NULL)); gc_token(&report,token); dml_buffer_free(&report);
  g.change_read=g.reads+3; CHECK(gc_run(plan,&g,token,1,&out,&error)==DML_SERVICE_CORE_ERROR&&g.deletes==1);
  CHECK(dml_cas_gc_finish(plan,false,&error)==DML_SERVICE_TRANSPORT_ERROR); info=(dml_cas_gc_info){0}; SERVICE(dml_cas_gc_get_info(plan,&info,NULL)); CHECK(info.removed==1&&info.unknown); gc_done(&g,plan);
  /* A missing live namespace row or corrupt immutable bytes cannot sweep. */
  for(unsigned mode=0;mode<2;mode++) {
    gc_setup(&g,snapshot,data,capture); plan=gc_open_plan(&g,snapshot,parent);
    if(mode) g.io.corrupt_piece=true;
    else { for(size_t i=0;i<g.count;i++) if(!strncmp(g.entries[i].key,"pieces/",7)&&strcmp(g.entries[i].key,"pieces/" HASH)) { g.entries[i].removed=true; break; } }
    CHECK(dml_cas_gc_inspect(plan,gc_list,gc_fetch,gc_read,&g,&report,&error)==DML_SERVICE_INTEGRITY_ERROR&&!g.attempts); gc_done(&g,plan);
  }
  /* Maximum entry/cursor/page sizes are accepted, and a complete foreign
   * report is bounded without pretending its sample is the full namespace. */
  dml_cas_snapshot *empty_snapshot=NULL; SERVICE(open_raw(EMPTY,&empty_snapshot,NULL));
  /* Frozen independent stdlib SHA-256 vector: no Python/runtime helper is
   * involved in this installed-C token verification and guarded sweep. */
  g=(gc_transport){.io={.data=data},.page_size=3,.etag="\"original\"",.cas_result=true};
  SERVICE(dml_cas_snapshot_metadata(empty_snapshot,&g.metadata,NULL));
  gc_add(&g,"manifests/" HASH,17); gc_add(&g,"metadata.json",strlen(EMPTY)); gc_add(&g,"pieces/" HASH,19);
  plan=gc_open_plan(&g,empty_snapshot,parent);
  SERVICE(dml_cas_gc_inspect(plan,gc_list,gc_fetch,gc_read,&g,&report,NULL)); gc_token(&report,token); dml_buffer_free(&report);
  CHECK(!strcmp(token,"027d2dd91e6cc77533ee0d7d95abadd78c327fc4bd49ae08324b15117a5224ae"));
  SERVICE(gc_run(plan,&g,token,1,&out,NULL)); CHECK(g.deletes==2&&!g.io.manifests&&!g.io.pieces);
  dml_buffer_free(&out); SERVICE(dml_cas_gc_finish(plan,true,NULL)); gc_done(&g,plan);
  for(unsigned mode=13;mode<=14;mode++) {
    gc_setup(&g,empty_snapshot,data,capture); g.mode=mode; plan=gc_open_plan(&g,empty_snapshot,parent);
    SERVICE(dml_cas_gc_inspect(plan,gc_list,gc_fetch,gc_read,&g,&report,NULL));
    text=malloc(report.len+1); CHECK(text); memcpy(text,report.data,report.len); text[report.len]=0;
    CHECK(strstr(text,mode==13?"\"foreign_count\":1,":"\"foreign_count\":129,"));
    CHECK(strstr(text,mode==13?"\"foreign_keys_truncated\":false":"\"foreign_keys_truncated\":true"));
    CHECK(g.lists==2&&!g.io.manifests&&!g.io.pieces); free(text); dml_buffer_free(&report); gc_done(&g,plan);
  }
  dml_cas_snapshot_close(empty_snapshot);
  /* GC projects strict TTL; inclusive age pruning remains a different API.
   * A definite rejected metadata CAS stays rejected only after clean close. */
  dml_buffer original={0}; SERVICE(dml_cas_snapshot_metadata(snapshot,&original,NULL));
  char expiry_raw[16384]; CHECK(original.len<sizeof(expiry_raw)-64);
  CHECK(snprintf(expiry_raw,sizeof(expiry_raw),"%.*s,\"receipt_ttl_seconds\":10}",(int)(original.len-1),original.data)>0);
  dml_buffer_free(&original); dml_cas_snapshot *expiry_snapshot=NULL; SERVICE(open_raw(expiry_raw,&expiry_snapshot,NULL));
  for(unsigned mode=0;mode<5;mode++) {
    gc_setup(&g,expiry_snapshot,data,capture); plan=gc_open_plan(&g,expiry_snapshot,parent);
    SERVICE(dml_cas_gc_inspect(plan,gc_list,gc_fetch,gc_read,&g,&report,NULL)); gc_token(&report,token); dml_buffer_free(&report);
    g.cas_result=mode<2; g.fail_cas=mode==4;
    dml_service_code expected=mode<2?DML_SERVICE_OK:mode==4?DML_SERVICE_TRANSPORT_ERROR:DML_SERVICE_CONFLICT;
    CHECK(gc_run(plan,&g,token,mode?12:11,&out,&error)==expected);
    CHECK(g.cas==(mode?1:0)&&g.deletes==(mode==0?2:mode==1?3:0)); dml_buffer_free(&out);
    CHECK(dml_cas_gc_finish(plan,mode!=3,&error)==(mode==3?DML_SERVICE_TRANSPORT_ERROR:DML_SERVICE_OK));
    info=(dml_cas_gc_info){0}; SERVICE(dml_cas_gc_get_info(plan,&info,NULL));
    CHECK(info.unknown==(mode>=3)&&info.attempted&&info.closed); gc_done(&g,plan);
  }
  dml_cas_snapshot_close(expiry_snapshot);
  puts("Installed CAS GC: complete typed/receipt-only closure, exact token, paginated namespace, guarded one-key sweep, TTL/CAS, exact partial prefix and sticky close passed.");
}
