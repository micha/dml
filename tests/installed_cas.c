/* External C-only CAS metadata/planning consumer. */
#include <dml/cas.h>
#include <dml/dml.h>
#include <dml/operation.h>
#include <dml/sync.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <direct.h>
#define mkdir_private(p) _mkdir(p)
#else
#include <sys/stat.h>
#define mkdir_private(p) mkdir(p,0700)
#endif
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"installed_cas:%d: %s\n",__LINE__,#x); exit(1); } } while (0)
#define OK(x) CHECK((x)==DML_OK)
#define SERVICE(x) CHECK((x)==DML_SERVICE_OK)
#define HASH "0000000000000000000000000000000000000000000000000000000000000000"
#define ID "00000000000000000000000000000000"
#define TARGET "{\"backend\":\"plugin\",\"label\":\"x\"}"
#define EMPTY "{\"heads\":{},\"inventory_scope\":\"typed-sha256\",\"profile\":\"dml-cas-typed-refs-v1\",\"receipts\":{},\"tags\":{},\"version\":1}"
#define POINTER "{\"ref_kind\":\"head\",\"root\":\"" ID "\",\"manifest_sha256\":\"" HASH "\",\"stream_sha256\":\"" HASH "\"}"
#define INTENT "{\"profile\":\"dml-sync-operation-v1\",\"version\":1,\"action\":\"push\",\"target\":" TARGET ",\"operation_id\":\"receipt\",\"updates\":[{\"kind\":\"head\",\"name\":\"old\",\"op\":\"put\",\"expected\":null,\"target\":\"" ID "\"}],\"roots\":[\"" ID "\"],\"pointers\":[" POINTER "],\"stream_sha256\":\"" HASH "\",\"manifest_sha256\":\"" HASH "\",\"local\":null}"
#define METADATA_PREFIX "{\"profile\":\"dml-cas-typed-refs-v1\",\"inventory_scope\":\"typed-sha256\",\"version\":1,"
static dml_bytes bytes(const char *s) { return (dml_bytes){(const uint8_t *)s,strlen(s)}; }
static void path(char *out,size_t size,const char *parent,const char *name) {
  int n=snprintf(out,size,"%s/%s",parent,name); CHECK(n>0&&(size_t)n<size);
}
static void hex(const uint8_t *in,size_t n,char *out) {
  const char *digits="0123456789abcdef";
  for(size_t i=0;i<n;i++) { out[i*2]=digits[in[i]>>4]; out[i*2+1]=digits[in[i]&15]; }
  out[n*2]=0;
}
static dml_buffer canonical(const char *raw) {
  dml_buffer out={0}; dml_structured_options options={DML_CAS_METADATA_MAX_SIZE,DML_CAS_METADATA_MAX_SIZE,false};
  SERVICE(dml_structured_canonicalize(bytes(raw),&options,&out,NULL)); return out;
}
static dml_service_code open_raw(const char *raw,dml_cas_snapshot **out,dml_service_error *e) {
  dml_buffer b=canonical(raw);
  dml_service_code code=dml_cas_snapshot_open((dml_bytes){b.data,b.len},bytes("\"original\""),bytes(TARGET),out,e);
  dml_buffer_free(&b); return code;
}
static void rejected(const char *raw,dml_service_code expected) {
  dml_cas_snapshot *snapshot=NULL; dml_service_error error={0};
  CHECK(open_raw(raw,&snapshot,&error)==expected); CHECK(!snapshot&&error.code==expected);
}
static dml_object_id put(dml_txn *tx,dml_object_input input) {
  dml_buffer packed={0}; dml_object_id id;
  OK(dml_object_encode(&input,&packed,NULL));
  OK(dml_txn_put_object(tx,input.type,packed.data,packed.len,&id,NULL));
  dml_buffer_free(&packed); return id;
}
static size_t pointer_json(char *out,size_t size,const char *kind,const dml_manifest_info *info) {
  char root[33],manifest[65],stream[65];
  hex(info->roots[0].bytes,16,root); hex(info->manifest_sha256,32,manifest); hex(info->stream_sha256,32,stream);
  int n=snprintf(out,size,"{\"ref_kind\":\"%s\",\"root\":\"%s\",\"manifest_sha256\":\"%s\",\"stream_sha256\":\"%s\"}",kind,root,manifest,stream);
  CHECK(n>0&&(size_t)n<size); return (size_t)n;
}
typedef struct {
  const char *data;
  size_t manifests,pieces,probes,batch_max;
  dml_cas_snapshot *snapshot;
  bool fail_fetch, corrupt_piece, fail_probe, test_reentry;
} transport;
static dml_service_code transport_failure(dml_service_error *e) {
  if(e) { dml_service_error_clear(e); e->code=DML_SERVICE_TRANSPORT_ERROR; e->cause=DML_OK; strcpy(e->detail,"injected read failure"); }
  return DML_SERVICE_TRANSPORT_ERROR;
}
static dml_service_code fetch(void *ctx,dml_cas_object kind,const uint8_t digest[32],uint64_t size,const char *destination,dml_service_error *e) {
  transport *t=ctx; char hash[65],source[4096]; hex(digest,32,hash);
  int n=snprintf(source,sizeof(source),"%s/%s/%s",t->data,kind==DML_CAS_MANIFEST?"manifests":"pieces",hash);
  CHECK(n>0&&(size_t)n<sizeof(source));
  if(t->test_reentry) {
    t->test_reentry=false;
    CHECK(dml_cas_snapshot_validate(t->snapshot,fetch,NULL,ctx,NULL,32u<<20,NULL)==DML_SERVICE_INVALID_ARGUMENT);
    dml_cas_snapshot_close(t->snapshot); /* active handle is not destroyed */
  }
  FILE *input=fopen(source,"rb"),*output=fopen(destination,"wbx"); CHECK(input&&output);
  uint8_t block[65536]; uint64_t total=0; size_t count;
  while((count=fread(block,1,sizeof(block),input))) {
    if(t->corrupt_piece&&kind==DML_CAS_PIECE) block[count-1]^=1;
    CHECK(fwrite(block,1,count,output)==count); total+=count;
    if(t->fail_fetch) break;
  }
  CHECK(!ferror(input)&&fclose(input)==0&&fclose(output)==0);
  if(kind==DML_CAS_MANIFEST) { CHECK(!size); t->manifests++; } else { CHECK(size==total); t->pieces++; }
  if(t->fail_fetch) return transport_failure(e);
  return DML_SERVICE_OK;
}
static dml_service_code probe(void *ctx,dml_cas_object kind,const dml_manifest_row *rows,size_t count,dml_service_error *e) {
  transport *t=ctx; CHECK(count&&count<=DML_REF_BATCH_MAX); t->probes++; if(count>t->batch_max)t->batch_max=count;
  for(size_t i=0;i<count;i++) { CHECK(rows[i].size>0); if(kind==DML_CAS_PIECE)CHECK(rows[i].kind>=DML_REC_DATUM&&rows[i].kind<=DML_REC_COMMIT); else CHECK(!rows[i].kind); }
  return t->fail_probe?transport_failure(e):DML_SERVICE_OK;
}
static dml_service_code never_fetch(void *ctx,dml_cas_object kind,const uint8_t digest[32],uint64_t size,const char *destination,dml_service_error *e) {
  (void)kind; (void)digest; (void)size; (void)destination;
  ++*(size_t *)ctx; return transport_failure(e);
}
static void metadata_contract(void) {
  dml_cas_snapshot *s=NULL; dml_buffer out={0}; dml_service_error error={0};
  SERVICE(dml_cas_snapshot_open((dml_bytes){0},(dml_bytes){0},bytes(TARGET),&s,&error));
  CHECK(dml_cas_snapshot_pointer_count(s)==0);
  SERVICE(dml_cas_snapshot_metadata(s,&out,&error)); CHECK(out.len==strlen(EMPTY)&&!memcmp(out.data,EMPTY,out.len)); dml_buffer_free(&out);
  SERVICE(dml_cas_snapshot_etag(s,&out,NULL)); CHECK(!out.data&&!out.len);
  SERVICE(dml_cas_snapshot_target(s,&out,NULL)); CHECK(out.len==strlen(TARGET)&&!memcmp(out.data,TARGET,out.len));
  dml_cas_snapshot_close(s); s=NULL;
  CHECK(!memcmp(out.data,TARGET,out.len)); dml_buffer_free(&out);
  rejected("{\"profile\":\"dml-cas-typed-refs-v1\",\"inventory_scope\":\"typed-sha256\",\"version\":2,\"heads\":{},\"tags\":{},\"receipts\":{}}",DML_SERVICE_UNSUPPORTED_PROFILE);
  rejected(METADATA_PREFIX "\"heads\":{},\"tags\":{},\"receipts\":{},\"unknown\":1}",DML_SERVICE_INTEGRITY_ERROR);
  rejected(METADATA_PREFIX "\"heads\":{\"main\":{\"root\":\"" ID "\",\"manifest_sha256\":\"" HASH "\",\"stream_sha256\":\"" HASH "\"}},\"tags\":{},\"receipts\":{}}",DML_SERVICE_INTEGRITY_ERROR);
  rejected(METADATA_PREFIX "\"heads\":{},\"tags\":{\"v1\":" POINTER "},\"receipts\":{}}",DML_SERVICE_INTEGRITY_ERROR);
  rejected(METADATA_PREFIX "\"heads\":{},\"tags\":{},\"receipts\":{},\"receipt_ttl_seconds\":true}",DML_SERVICE_INTEGRITY_ERROR);
  rejected(METADATA_PREFIX "\"heads\":{},\"tags\":{},\"receipts\":{},\"receipt_ttl_seconds\":18446744073709551616}",DML_SERVICE_INTEGRITY_ERROR);
  rejected(METADATA_PREFIX "\"heads\":{},\"tags\":{},\"receipts\":{},\"receipt_ttl_seconds\":0}",DML_SERVICE_INTEGRITY_ERROR);
  rejected(METADATA_PREFIX "\"heads\":{},\"tags\":{},\"receipts\":{\"wrong\":{\"intent\":" INTENT ",\"created_at\":1}}}",DML_SERVICE_INTEGRITY_ERROR);
  char foreign[8192];
  snprintf(foreign,sizeof(foreign),METADATA_PREFIX "\"heads\":{},\"tags\":{},\"receipts\":{\"receipt\":{\"intent\":%s,\"created_at\":1}}}",INTENT);
  char *label=strstr(foreign,"\"label\":\"x\""); CHECK(label); label[strlen("\"label\":\"")]='y';
  rejected(foreign,DML_SERVICE_INTEGRITY_ERROR);
  SERVICE(open_raw(METADATA_PREFIX "\"heads\":{},\"tags\":{},\"receipts\":{\"receipt\":{\"intent\":" INTENT ",\"created_at\":18446744073709551615}},\"receipt_ttl_seconds\":18446744073709551615}",&s,NULL));
  CHECK(dml_cas_snapshot_pointer_count(s)==1); dml_cas_pointer p={0}; SERVICE(dml_cas_snapshot_pointer(s,0,&p,NULL)); CHECK(p.ref_kind==DML_REF_HEAD);
  dml_cas_snapshot_close(s); s=NULL;
  /* Cross-pointer closure damage must not prevent metadata-only exact deletion
   * from opening/copying the original snapshot. Planning still rejects it
   * before any callback or scratch import, rather than silently deduplicating. */
  SERVICE(open_raw(METADATA_PREFIX "\"heads\":{\"a\":" POINTER ",\"b\":{\"ref_kind\":\"head\",\"root\":\"11111111111111111111111111111111\",\"manifest_sha256\":\"" HASH "\",\"stream_sha256\":\"" HASH "\"}},\"tags\":{},\"receipts\":{}}",&s,NULL));
  CHECK(dml_cas_snapshot_pointer_count(s)==2);
  SERVICE(dml_cas_snapshot_metadata(s,&out,NULL)); CHECK(out.data&&out.len); dml_buffer_free(&out);
  size_t callbacks=0;
  CHECK(dml_cas_snapshot_validate(s,never_fetch,NULL,&callbacks,NULL,32u<<20,&error)==DML_SERVICE_INTEGRITY_ERROR);
  CHECK(callbacks==0);
  SERVICE(dml_cas_snapshot_etag(s,&out,NULL)); CHECK(out.len==10&&!memcmp(out.data,"\"original\"",10)); dml_buffer_free(&out);
  dml_cas_snapshot_close(s); s=NULL;
  CHECK(dml_cas_snapshot_open(bytes(" {}"),bytes("\"a\""),bytes(TARGET),&s,&error)==DML_SERVICE_INTEGRITY_ERROR);
  CHECK(dml_cas_snapshot_open(bytes(EMPTY),bytes("a"),bytes(TARGET),&s,&error)==DML_SERVICE_INTEGRITY_ERROR);
  CHECK(dml_cas_snapshot_open(bytes(EMPTY),bytes("\"a b\""),bytes(TARGET),&s,&error)==DML_SERVICE_INTEGRITY_ERROR);
  CHECK(dml_cas_snapshot_open((dml_bytes){0},bytes("\"a\""),bytes(TARGET),&s,&error)==DML_SERVICE_INTEGRITY_ERROR);
  CHECK(dml_cas_snapshot_open(bytes(EMPTY),(dml_bytes){0},bytes(TARGET),&s,&error)==DML_SERVICE_INTEGRITY_ERROR);
  char *large=malloc(DML_CAS_METADATA_MAX_SIZE+1); CHECK(large); memset(large,' ',DML_CAS_METADATA_MAX_SIZE+1);
  CHECK(dml_cas_snapshot_open((dml_bytes){(uint8_t *)large,DML_CAS_METADATA_MAX_SIZE+1},bytes("\"a\""),bytes(TARGET),&s,&error)==DML_SERVICE_INVALID_BOUNDS); free(large);
  char *many=malloc(200000); CHECK(many); size_t used=(size_t)sprintf(many,METADATA_PREFIX "\"heads\":{");
  for(unsigned i=0;i<257;i++) {
    used+=(size_t)sprintf(many+used,"%s\"n%u\":{\"ref_kind\":\"head\",\"root\":\"%032x\",\"manifest_sha256\":\"%064x\",\"stream_sha256\":\"%064x\"}",i?",":"",i,i+1,i+1,i+1);
  }
  strcpy(many+used,"},\"tags\":{},\"receipts\":{}}"); rejected(many,DML_SERVICE_INVALID_BOUNDS); free(many);
}
typedef struct {
  transport io;
  size_t attempts,puts,cas;
  bool present,cas_result,fail_put,fail_cas,disk;
  dml_sync *driver;
  uint64_t sequence;
  dml_buffer metadata;
  const char *etag;
} publisher;
static dml_service_code pub_fetch(void *ctx,dml_cas_object kind,const uint8_t digest[32],uint64_t size,const char *destination,dml_service_error *e) {
  return fetch(&((publisher *)ctx)->io,kind,digest,size,destination,e);
}
static dml_service_code pub_probe(void *ctx,dml_cas_object kind,const dml_manifest_row *rows,size_t count,dml_service_error *e) {
  return probe(&((publisher *)ctx)->io,kind,rows,count,e);
}
static dml_service_code pub_available(void *ctx,dml_cas_object kind,const dml_manifest_row *rows,size_t count,bool *available,dml_service_error *e) {
  publisher *p=ctx; (void)e; CHECK(count&&count<=256);
  for(size_t i=0;i<count;i++) {
    CHECK(rows[i].size); available[i]=p->present;
    if(p->disk) {
      char digest[65],source[8192]; hex(rows[i].sha256,32,digest);
      snprintf(source,sizeof(source),"%s/%s/%s",p->io.data,kind==DML_CAS_MANIFEST?"manifests":"pieces",digest);
      FILE *file=fopen(source,"rb"); available[i]=file!=NULL;
      if(file)CHECK(fclose(file)==0);
    }
  }
  return DML_SERVICE_OK;
}
static dml_service_code pub_attempt(void *ctx,dml_service_error *e) {
  publisher *p=ctx; p->attempts++;
  if(p->driver) {
    dml_sync_event event={.kind=DML_SYNC_EVENT_ATTEMPT,.sequence=p->sequence};
    return dml_sync_accept_event(p->driver,&event,e);
  }
  return DML_SERVICE_OK;
}
static dml_service_code pub_put(void *ctx,dml_cas_object kind,const uint8_t digest[32],uint64_t size,const char *source,dml_service_error *e) {
  publisher *p=ctx; CHECK(p->attempts==p->puts+p->cas+1&&size&&source); p->puts++;
  if(p->disk) {
    char hash[65],destination[8192]; hex(digest,32,hash);
    snprintf(destination,sizeof(destination),"%s/%s/%s",p->io.data,kind==DML_CAS_MANIFEST?"manifests":"pieces",hash);
    FILE *input=fopen(source,"rb"),*output=fopen(destination,"wbx"); CHECK(input&&output);
    uint8_t block[65536]; uint64_t total=0; size_t count;
    while((count=fread(block,1,sizeof(block),input))) { CHECK(fwrite(block,1,count,output)==count); total+=count; }
    CHECK(!ferror(input)&&total==size&&fclose(input)==0&&fclose(output)==0);
  }
  return p->fail_put?transport_failure(e):DML_SERVICE_OK;
}
static dml_service_code pub_cas(void *ctx,dml_bytes etag,dml_bytes metadata,bool *published,dml_service_error *e) {
  publisher *p=ctx; CHECK(p->attempts==p->puts+p->cas+1); p->cas++;
  CHECK(etag.len==(p->etag?strlen(p->etag):0)&&(!etag.len||!memcmp(etag.data,p->etag,etag.len)));
  CHECK(!p->metadata.data); p->metadata.data=malloc(metadata.len); CHECK(p->metadata.data); memcpy(p->metadata.data,metadata.data,metadata.len); p->metadata.len=metadata.len;
  if(p->fail_cas)return transport_failure(e);
  *published=p->cas_result; return DML_SERVICE_OK;
}
static dml_cas_publication *publication(const char *raw,const char *intent,const char *parent,publisher *p) {
  dml_cas_snapshot *snapshot=NULL; dml_cas_publication *plan=NULL; dml_buffer normalized={0};
  SERVICE(open_raw(raw,&snapshot,NULL));
  SERVICE(dml_operation_canonicalize(DML_OPERATION_INTENT,bytes(intent),false,&normalized,NULL));
  SERVICE(dml_cas_publication_open(snapshot,(dml_bytes){normalized.data,normalized.len},100,parent,32u<<20,&plan,NULL));
  dml_cas_snapshot_close(snapshot); dml_buffer_free(&normalized);
  SERVICE(dml_cas_publication_prepare(plan,pub_fetch,pub_probe,p,NULL)); return plan;
}
static void publication_contract(const char *data,const char *parent,const dml_manifest_info *info) {
  char pointer[512],root[33],stream[65],manifest[65],intent[4096],source[4096],raw[8192];
  pointer_json(pointer,sizeof(pointer),"head",info); hex(info->roots[0].bytes,16,root); hex(info->stream_sha256,32,stream); hex(info->manifest_sha256,32,manifest);
  int n=snprintf(intent,sizeof(intent),"{\"profile\":\"dml-sync-operation-v1\",\"version\":1,\"action\":\"push\",\"target\":" TARGET ",\"operation_id\":\"new\",\"updates\":[{\"kind\":\"head\",\"name\":\"fresh\",\"op\":\"put\",\"expected\":null,\"target\":\"%s\"}],\"roots\":[\"%s\"],\"pointers\":[%s],\"stream_sha256\":\"%s\",\"manifest_sha256\":\"%s\",\"local\":null}",root,root,pointer,stream,manifest);
  CHECK(n>0&&(size_t)n<sizeof(intent));
  publisher p={.io={.data=data},.cas_result=true,.etag="\"original\""};
  dml_cas_publication *plan=publication(EMPTY,intent,parent,&p);
  dml_cas_publication_info status={0}; SERVICE(dml_cas_publication_inspect(plan,&status,NULL)); CHECK(status.prepared&&!status.attempted&&!status.historical);
  snprintf(source,sizeof(source),"%s/manifests/%s",data,manifest);
  dml_manifest_row row={.size=info->manifest_bytes}; memcpy(row.sha256,info->manifest_sha256,32);
  SERVICE(dml_cas_publication_stage(plan,DML_CAS_MANIFEST,&row,source,source,pub_available,pub_attempt,pub_put,&p,NULL)); CHECK(p.puts==1&&p.attempts==1);
  p.present=true;
  SERVICE(dml_cas_publication_stage(plan,DML_CAS_MANIFEST,&row,source,source,pub_available,pub_attempt,pub_put,&p,NULL)); CHECK(p.puts==1&&p.attempts==1);
  SERVICE(dml_cas_publication_publish(plan,pub_fetch,pub_probe,pub_attempt,pub_cas,&p,101,NULL)); CHECK(p.cas==1&&p.attempts==2);
  status=(dml_cas_publication_info){0}; SERVICE(dml_cas_publication_inspect(plan,&status,NULL)); CHECK(status.terminal&&status.published&&!status.unknown);
  CHECK(dml_cas_publication_publish(plan,pub_fetch,pub_probe,pub_attempt,pub_cas,&p,102,NULL)==DML_SERVICE_INVALID_ARGUMENT); CHECK(p.cas==1);
  dml_cas_publication_close(plan);
  /* Exact historical retry ignores now-stale absence guards and never writes. */
  CHECK(p.metadata.len<sizeof(raw)); memcpy(raw,p.metadata.data,p.metadata.len); raw[p.metadata.len]=0;
  dml_buffer_free(&p.metadata); p=(publisher){.io={.data=data},.cas_result=true,.etag="\"original\""};
  plan=publication(raw,intent,parent,&p);
  SERVICE(dml_cas_publication_publish(plan,pub_fetch,pub_probe,pub_attempt,pub_cas,&p,102,NULL));
  status=(dml_cas_publication_info){0}; SERVICE(dml_cas_publication_inspect(plan,&status,NULL)); CHECK(status.historical&&status.published&&!p.cas&&!p.attempts);
  dml_cas_publication_close(plan);
  /* A cached historical retry crossing strict TTL must recheck old guards. */
  size_t raw_size=strlen(raw); CHECK(raw_size&&raw[raw_size-1]=='}');
  CHECK(snprintf(raw+raw_size-1,sizeof(raw)-raw_size+1,",\"receipt_ttl_seconds\":10}")>0);
  p=(publisher){.io={.data=data},.cas_result=true,.etag="\"original\""}; plan=publication(raw,intent,parent,&p);
  dml_service_error crossing={0};
  CHECK(dml_cas_publication_publish(plan,pub_fetch,pub_probe,pub_attempt,pub_cas,&p,112,&crossing)==DML_SERVICE_CORE_ERROR);
  CHECK(crossing.cause==DML_INVALID_STATE&&!p.cas&&!p.attempts); dml_cas_publication_close(plan);
  /* A lost original-ETag CAS is terminal: no second metadata read or retry. */
  p=(publisher){.io={.data=data},.etag="\"original\""}; plan=publication(EMPTY,intent,parent,&p);
  CHECK(dml_cas_publication_publish(plan,pub_fetch,pub_probe,pub_attempt,pub_cas,&p,102,NULL)==DML_SERVICE_CONFLICT); CHECK(p.cas==1);
  status=(dml_cas_publication_info){0}; SERVICE(dml_cas_publication_inspect(plan,&status,NULL)); CHECK(status.terminal&&!status.published&&!status.unknown);
  dml_cas_publication_close(plan); dml_buffer_free(&p.metadata);
  /* The callback may have written before timeout; uncertainty is sticky. */
  p=(publisher){.io={.data=data},.etag="\"original\"",.fail_cas=true}; plan=publication(EMPTY,intent,parent,&p);
  CHECK(dml_cas_publication_publish(plan,pub_fetch,pub_probe,pub_attempt,pub_cas,&p,102,NULL)==DML_SERVICE_TRANSPORT_ERROR);
  status=(dml_cas_publication_info){0}; SERVICE(dml_cas_publication_inspect(plan,&status,NULL)); CHECK(status.terminal&&status.attempted&&status.unknown&&p.cas==1);
  dml_cas_publication_close(plan); dml_buffer_free(&p.metadata);
  /* A failed final availability check cannot reach metadata ATTEMPT/CAS. */
  p=(publisher){.io={.data=data,.fail_probe=true},.etag="\"original\""}; plan=publication(EMPTY,intent,parent,&p);
  CHECK(dml_cas_publication_publish(plan,pub_fetch,pub_probe,pub_attempt,pub_cas,&p,102,NULL)==DML_SERVICE_TRANSPORT_ERROR);
  status=(dml_cas_publication_info){0}; SERVICE(dml_cas_publication_inspect(plan,&status,NULL)); CHECK(status.terminal&&!status.attempted&&!status.unknown&&!p.cas&&!p.attempts);
  dml_cas_publication_close(plan);
  p=(publisher){.io={.data=data},.fail_put=true}; plan=publication(EMPTY,intent,parent,&p);
  CHECK(dml_cas_publication_stage(plan,DML_CAS_MANIFEST,&row,source,source,pub_available,pub_attempt,pub_put,&p,NULL)==DML_SERVICE_TRANSPORT_ERROR);
  status=(dml_cas_publication_info){0}; SERVICE(dml_cas_publication_inspect(plan,&status,NULL)); CHECK(status.unknown&&status.terminal&&p.puts==1);
  dml_cas_publication_close(plan);
  p=(publisher){.io={.data=data}}; plan=publication(EMPTY,intent,parent,&p);
  dml_manifest *opened=NULL; bool has=false; dml_manifest_row piece={0};
  SERVICE(dml_manifest_open(source,info->manifest_sha256,&opened,NULL)); SERVICE(dml_manifest_next(opened,&has,&piece,NULL)); CHECK(has); dml_manifest_close(opened);
  char piece_digest[65],piece_path[8192]; hex(piece.sha256,32,piece_digest); snprintf(piece_path,sizeof(piece_path),"%s/pieces/%s",data,piece_digest);
  dml_manifest_row wrong=piece; wrong.kind=piece.kind==DML_REC_COMMIT?DML_REC_TREE:DML_REC_COMMIT;
  CHECK(dml_cas_publication_stage(plan,DML_CAS_PIECE,&wrong,piece_path,source,pub_available,pub_attempt,pub_put,&p,NULL)==DML_SERVICE_INTEGRITY_ERROR); CHECK(!p.puts&&!p.attempts);
  dml_cas_publication_close(plan);
  /* Existing published damage cannot be repaired by staging matching bytes. */
  snprintf(raw,sizeof(raw),METADATA_PREFIX "\"heads\":{\"old\":%s},\"tags\":{},\"receipts\":{}}",pointer);
  dml_cas_snapshot *snapshot=NULL; dml_buffer normalized={0}; plan=NULL;
  SERVICE(open_raw(raw,&snapshot,NULL)); SERVICE(dml_operation_canonicalize(DML_OPERATION_INTENT,bytes(intent),false,&normalized,NULL));
  SERVICE(dml_cas_publication_open(snapshot,(dml_bytes){normalized.data,normalized.len},100,parent,32u<<20,&plan,NULL));
  p=(publisher){.io={.data=data,.corrupt_piece=true}};
  CHECK(dml_cas_publication_prepare(plan,pub_fetch,pub_probe,&p,NULL)==DML_SERVICE_INTEGRITY_ERROR);
  CHECK(dml_cas_publication_stage(plan,DML_CAS_MANIFEST,&row,source,source,pub_available,pub_attempt,pub_put,&p,NULL)==DML_SERVICE_INVALID_ARGUMENT); CHECK(!p.puts&&!p.cas&&!p.attempts);
  dml_cas_publication_close(plan); dml_cas_snapshot_close(snapshot); dml_buffer_free(&normalized);
}
static void publication_variants(const char *data,const char *parent,const dml_manifest_info *info) {
  char head[512],tag[512],root[33],stream[65],manifest[65],intent[8192],raw[16384];
  pointer_json(head,sizeof(head),"head",info); pointer_json(tag,sizeof(tag),"tag",info);
  hex(info->roots[0].bytes,16,root); hex(info->stream_sha256,32,stream); hex(info->manifest_sha256,32,manifest);
  snprintf(intent,sizeof(intent),"{\"profile\":\"dml-sync-operation-v1\",\"version\":1,\"action\":\"push\",\"target\":" TARGET ",\"operation_id\":\"batch\",\"updates\":[{\"kind\":\"head\",\"name\":\"fresh\",\"op\":\"put\",\"expected\":null,\"target\":\"%s\"},{\"kind\":\"tag\",\"name\":\"v1\",\"op\":\"put\",\"expected\":null,\"target\":\"%s\"}],\"roots\":[\"%s\"],\"pointers\":[%s,%s],\"stream_sha256\":\"%s\",\"manifest_sha256\":\"%s\",\"local\":null}",root,root,root,head,tag,stream,manifest);
  publisher p={.io={.data=data},.cas_result=true,.etag="\"original\""};
  dml_cas_publication *plan=publication(EMPTY,intent,parent,&p);
  SERVICE(dml_cas_publication_publish(plan,pub_fetch,pub_probe,pub_attempt,pub_cas,&p,101,NULL)); CHECK(p.cas==1);
  dml_cas_snapshot *snapshot=NULL; SERVICE(dml_cas_snapshot_open((dml_bytes){p.metadata.data,p.metadata.len},bytes("\"original\""),bytes(TARGET),&snapshot,NULL));
  CHECK(dml_cas_snapshot_pointer_count(snapshot)==2); dml_cas_snapshot_close(snapshot);
  CHECK(p.metadata.len<sizeof(raw)); memcpy(raw,p.metadata.data,p.metadata.len); raw[p.metadata.len]=0;
  dml_buffer_free(&p.metadata); dml_cas_publication_close(plan);
  /* Mixed-kind delete-only still shares the same authority and one CAS. */
  dml_manifest_info empty={0}; char output[8192]; path(output,sizeof(output),parent,"empty-manifest");
  SERVICE(dml_manifest_union(NULL,0,data,output,parent,&empty,NULL));
  hex(empty.stream_sha256,32,stream); hex(empty.manifest_sha256,32,manifest);
  snprintf(intent,sizeof(intent),"{\"profile\":\"dml-sync-operation-v1\",\"version\":1,\"action\":\"push\",\"target\":" TARGET ",\"operation_id\":\"deletion\",\"updates\":[{\"kind\":\"head\",\"name\":\"fresh\",\"op\":\"delete\",\"expected\":\"%s\",\"target\":null},{\"kind\":\"tag\",\"name\":\"v1\",\"op\":\"delete\",\"expected\":\"%s\",\"target\":null}],\"roots\":[],\"pointers\":[],\"stream_sha256\":\"%s\",\"manifest_sha256\":\"%s\",\"local\":null}",root,root,stream,manifest);
  p=(publisher){.io={.data=data},.cas_result=true,.etag="\"original\""}; plan=publication(raw,intent,parent,&p);
  SERVICE(dml_cas_publication_publish(plan,pub_fetch,pub_probe,pub_attempt,pub_cas,&p,102,NULL)); CHECK(p.cas==1);
  snapshot=NULL; SERVICE(dml_cas_snapshot_open((dml_bytes){p.metadata.data,p.metadata.len},bytes("\"original\""),bytes(TARGET),&snapshot,NULL));
  /* The previous receipt still retains both typed pointer identities. */
  CHECK(dml_cas_snapshot_pointer_count(snapshot)==2); dml_cas_snapshot_close(snapshot);
  dml_buffer_free(&p.metadata); dml_cas_publication_close(plan);
}
static void publication_driver_contract(const char *data,const char *parent,const dml_manifest_info *info) {
  char pointer[512],root[33],stream[65],manifest[65],raw[4096],union_path[8192],remote[8192],directory[8192];
  pointer_json(pointer,sizeof(pointer),"head",info); hex(info->roots[0].bytes,16,root); hex(info->stream_sha256,32,stream); hex(info->manifest_sha256,32,manifest);
  snprintf(raw,sizeof(raw),"{\"profile\":\"dml-sync-operation-v1\",\"version\":1,\"action\":\"push\",\"target\":" TARGET ",\"operation_id\":\"native-driver\",\"updates\":[{\"kind\":\"head\",\"name\":\"fresh\",\"op\":\"put\",\"expected\":null,\"target\":\"%s\"}],\"roots\":[\"%s\"],\"pointers\":[%s],\"stream_sha256\":\"%s\",\"manifest_sha256\":\"%s\",\"local\":null}",root,root,pointer,stream,manifest);
  dml_buffer intent={0}; SERVICE(dml_operation_canonicalize(DML_OPERATION_INTENT,bytes(raw),false,&intent,NULL));
  snprintf(union_path,sizeof(union_path),"%s/manifests/%s",data,manifest);
  path(remote,sizeof(remote),parent,"driver-remote"); CHECK(mkdir_private(remote)==0);
  path(directory,sizeof(directory),remote,"manifests"); CHECK(mkdir_private(directory)==0);
  path(directory,sizeof(directory),remote,"pieces"); CHECK(mkdir_private(directory)==0);
  dml_sync_options options={.intent={intent.data,intent.len},.directory=data,.scratch_parent=parent,.protocol=DML_ENDPOINT_CAS_STORE};
  dml_sync *driver=NULL; SERVICE(dml_sync_create(&options,&driver,NULL));
  publisher p={.io={.data=remote},.disk=true,.cas_result=true,.etag="\"original\"",.driver=driver};
  dml_cas_publication *plan=NULL; bool prepared=false,ready=false,done=false;
  for(size_t step=0;step<1000&&!done;step++) {
    dml_sync_action action={0}; SERVICE(dml_sync_next_action(driver,&action,NULL)); p.sequence=action.sequence;
    dml_sync_event event={.kind=DML_SYNC_EVENT_COMPLETE,.sequence=action.sequence};
    switch(action.kind) {
      case DML_SYNC_ACTION_NEGOTIATE:
        event.kind=DML_SYNC_EVENT_CAPABILITIES;
        event.bytes=bytes("{\"checksum\":\"sha256\",\"features\":[\"head_batch\"],\"identity\":\"" HASH "\",\"limits\":{\"batch_max\":256,\"metadata_max\":1048576,\"object_max\":2147483648},\"mode\":\"cas-store\",\"protocol\":\"dml-remote-adapter-v1\"}"); break;
      case DML_SYNC_ACTION_LOOKUP:event.kind=DML_SYNC_EVENT_NOT_FOUND;break;
      case DML_SYNC_ACTION_SNAPSHOT:event.kind=DML_SYNC_EVENT_METADATA;event.bytes=bytes(EMPTY);event.etag=bytes("\"original\"");break;
      case DML_SYNC_ACTION_PREFLIGHT: {
        CHECK(action.snapshot&&action.etag.len==10&&!memcmp(action.etag.data,"\"original\"",10));
        SERVICE(dml_cas_publication_open(action.snapshot,action.intent,100,parent,32u<<20,&plan,NULL));
        SERVICE(dml_cas_publication_prepare(plan,pub_fetch,pub_probe,&p,NULL)); prepared=true;break; }
      case DML_SYNC_ACTION_VALIDATE_RETAINED:CHECK(prepared);break;
      case DML_SYNC_ACTION_PROBE: {
        bool available[256]={0}; CHECK(action.count&&action.count<=256);
        SERVICE(pub_available(&p,action.object,action.rows,action.count,available,NULL));
        event.kind=DML_SYNC_EVENT_AVAILABLE; event.available=available;event.count=action.count;
        SERVICE(dml_sync_accept_event(driver,&event,NULL));continue; }
      case DML_SYNC_ACTION_STAGE:
        CHECK(prepared&&!action.attempted&&action.count==1);
        SERVICE(dml_cas_publication_stage(plan,action.object,action.rows,action.path,union_path,pub_available,pub_attempt,pub_put,&p,NULL));break;
      case DML_SYNC_ACTION_INVENTORY:break;
      case DML_SYNC_ACTION_PUBLISH:
        CHECK(prepared&&p.puts>0&&!action.attempted&&action.etag.len==10&&!memcmp(action.etag.data,"\"original\"",10));
        SERVICE(dml_cas_publication_publish(plan,pub_fetch,pub_probe,pub_attempt,pub_cas,&p,101,NULL));break;
      case DML_SYNC_ACTION_CLOSE:
        event.kind=DML_SYNC_EVENT_CLOSED; event.close_ack=event.eof=event.exit_ok=event.reaped=true;
        SERVICE(dml_sync_accept_event(driver,&event,NULL)); event=(dml_sync_event){.kind=DML_SYNC_EVENT_FINISH,.sequence=action.sequence};break;
      case DML_SYNC_ACTION_LOCAL_READY:
        CHECK(action.acknowledged&&action.attempted&&action.outcome==DML_SYNC_ACKNOWLEDGED&&!action.failure); ready=true;event.kind=DML_SYNC_EVENT_INTEGRATED;break;
      case DML_SYNC_ACTION_DONE:CHECK(ready&&action.acknowledged&&!action.failure);done=true;continue;
      default:CHECK(false);
    }
    SERVICE(dml_sync_accept_event(driver,&event,NULL));
  }
  CHECK(done&&p.cas==1&&p.attempts==p.puts+1&&p.metadata.len);
  dml_cas_snapshot *published=NULL; SERVICE(dml_cas_snapshot_open((dml_bytes){p.metadata.data,p.metadata.len},bytes("\"ack\""),bytes(TARGET),&published,NULL));
  CHECK(dml_cas_snapshot_pointer_count(published)==1); dml_cas_snapshot_close(published);
  dml_cas_publication_close(plan); dml_sync_destroy(driver); dml_buffer_free(&intent); dml_buffer_free(&p.metadata);
}
static void administration_contract(void) {
  const char raw[]=METADATA_PREFIX "\"heads\":{\"old\":" POINTER "},\"tags\":{\"tag\":{\"ref_kind\":\"tag\",\"root\":\"" ID "\",\"manifest_sha256\":\"" HASH "\",\"stream_sha256\":\"" HASH "\"}},\"receipts\":{\"receipt\":{\"created_at\":7,\"intent\":" INTENT "}}}";
  dml_cas_snapshot *s=NULL; SERVICE(open_raw(raw,&s,NULL));
  dml_buffer stored=canonical("{\"created_at\":7,\"intent\":" INTENT "}"), inspected={0}, detached={0}, listed={0}, normalized={0}, found={0};
  SERVICE(dml_cas_receipt_inspect_value(bytes("receipt"),(dml_bytes){stored.data,stored.len},&detached,NULL));
  SERVICE(dml_cas_receipt_inspect(s,bytes("receipt"),&inspected,NULL));
  CHECK(inspected.len==detached.len&&!memcmp(inspected.data,detached.data,detached.len));
  SERVICE(dml_cas_receipt_list(s,&listed,NULL)); CHECK(listed.len==inspected.len+2&&listed.data[0]=='[');
  SERVICE(dml_operation_canonicalize(DML_OPERATION_INTENT,bytes(INTENT),false,&normalized,NULL));
  SERVICE(dml_cas_receipt_lookup(s,(dml_bytes){normalized.data,normalized.len},&found,NULL));
  CHECK(found.len==detached.len&&!memcmp(found.data,detached.data,detached.len)); dml_buffer_free(&found);
  CHECK(dml_cas_receipt_inspect(s,bytes("absent"),&found,NULL)==DML_SERVICE_NOT_FOUND&&!found.data&&!found.len);
  char *token=malloc(stored.len*2+1); CHECK(token); hex(stored.data,stored.len,token);
  dml_cas_admin_request requests[]={
    {.kind=DML_CAS_ADMIN_PRUNE_RECEIPT,.name=bytes("receipt"),.token=bytes(token)},
    {.kind=DML_CAS_ADMIN_PRUNE_OLDER_THAN,.value=7},
    {.kind=DML_CAS_ADMIN_SET_TTL,.value=UINT64_MAX,.enabled=true},
    {.kind=DML_CAS_ADMIN_DELETE_REF,.name=bytes("old"),.ref_kind=DML_REF_HEAD},
    {.kind=DML_CAS_ADMIN_DELETE_REF,.name=bytes("tag"),.ref_kind=DML_REF_TAG}
  };
  for(size_t i=0;i<sizeof(requests)/sizeof(*requests);i++) {
    dml_cas_admin *plan=NULL; SERVICE(dml_cas_admin_open(s,&requests[i],&plan,NULL));
    publisher io={.etag="\"original\"",.cas_result=true};
    SERVICE(dml_cas_admin_apply(plan,pub_attempt,pub_cas,&io,NULL)); SERVICE(dml_cas_admin_finish(plan,true,NULL));
    dml_cas_admin_info info={0}; SERVICE(dml_cas_admin_inspect(plan,&info,NULL));
    CHECK(info.changed&&info.published&&info.closed&&!info.unknown&&io.cas==1&&io.attempts==1);
    CHECK(info.removed==(i==2?0:1));
    CHECK(dml_cas_admin_apply(plan,pub_attempt,pub_cas,&io,NULL)==DML_SERVICE_INVALID_ARGUMENT&&io.cas==1);
    dml_cas_admin_close(plan); dml_buffer_free(&io.metadata);
  }
  for(size_t mode=0;mode<3;mode++) {
    dml_cas_admin *plan=NULL; SERVICE(dml_cas_admin_open(s,&requests[3],&plan,NULL));
    publisher io={.etag="\"original\"",.cas_result=mode==2,.fail_cas=mode==1};
    CHECK(dml_cas_admin_apply(plan,pub_attempt,pub_cas,&io,NULL)==(mode==0?DML_SERVICE_CONFLICT:mode==1?DML_SERVICE_TRANSPORT_ERROR:DML_SERVICE_OK));
    CHECK(dml_cas_admin_finish(plan,mode!=2,NULL)==(mode==2?DML_SERVICE_TRANSPORT_ERROR:DML_SERVICE_OK));
    dml_cas_admin_info info={0}; SERVICE(dml_cas_admin_inspect(plan,&info,NULL)); CHECK(info.unknown==(mode!=0));
    if(mode==0) CHECK(dml_cas_admin_recheck(plan,s,NULL)==DML_SERVICE_CONFLICT);
    CHECK(dml_cas_admin_apply(plan,pub_attempt,pub_cas,&io,NULL)==DML_SERVICE_INVALID_ARGUMENT&&io.cas==1);
    dml_cas_admin_close(plan); dml_buffer_free(&io.metadata);
  }
  dml_cas_admin *copied=NULL; SERVICE(dml_cas_admin_open(s,&requests[0],&copied,NULL));
  dml_cas_snapshot_close(s); free(token); dml_buffer_free(&stored);
  publisher io={.etag="\"original\"",.cas_result=true};
  SERVICE(dml_cas_admin_apply(copied,pub_attempt,pub_cas,&io,NULL)); SERVICE(dml_cas_admin_finish(copied,true,NULL));
  dml_cas_admin_close(copied); dml_buffer_free(&io.metadata);
  CHECK(detached.len&&listed.len&&normalized.len);
  dml_buffer_free(&inspected); dml_buffer_free(&detached); dml_buffer_free(&listed); dml_buffer_free(&normalized);
  puts("Installed CAS administration: owned exact receipts, original-ETag prune/expiry/TTL/dangling typed deletion and sticky uncertainty passed.");
}
#include "cas_gc_cases.h"
int main(int argc,char **argv) {
  CHECK(argc==2); CHECK(mkdir_private(argv[1])==0); metadata_contract(); administration_contract();
  char repository[4096],data[4096]; path(repository,sizeof(repository),argv[1],"repo"); path(data,sizeof(data),argv[1],"data");
  dml_repo *repo=NULL; dml_txn *tx=NULL; dml_repo_options options={.create=true,.map_size=32u<<20};
  OK(dml_repo_open(repository,&options,&repo,NULL)); OK(dml_txn_begin(repo,DML_TXN_WRITE,&tx,NULL));
  dml_object_id tree=put(tx,(dml_object_input){.type=DML_REC_TREE});
  dml_object_input commit={.type=DML_REC_COMMIT}; commit.value.commit.tree=tree;
  dml_object_id base=put(tx,commit); commit.value.commit.parents=(dml_id_array){&base,1};
  dml_object_id left=put(tx,commit);
  dml_datum_input datum_input={.kind=DML_DATUM_BYTES,.value.bytes=bytes("right")};
  dml_buffer packed={0}; dml_object_id datum;
  OK(dml_datum_encode(&datum_input,&packed,NULL)); OK(dml_txn_put_datum(tx,packed.data,packed.len,&datum,NULL)); dml_buffer_free(&packed);
  dml_object_id node=put(tx,(dml_object_input){.type=DML_REC_NODE,.value.node={DML_NODE_LITERAL,datum}});
  dml_object_id dag=put(tx,(dml_object_input){.type=DML_REC_DAG,.value.dag={.root=node}});
  dml_tree_entry entry={bytes("right"),dag};
  dml_object_id right_tree=put(tx,(dml_object_input){.type=DML_REC_TREE,.value.tree={&entry,1}});
  commit.value.commit.tree=right_tree;
  dml_object_id right=put(tx,commit),parents[]={left,right};
  commit.value.commit.tree=tree; commit.value.commit.parents=(dml_id_array){parents,2}; dml_object_id merge=put(tx,commit),roots[]={merge,right,base};
  OK(dml_txn_commit(&tx,NULL)); OK(dml_txn_begin(repo,DML_TXN_READ,&tx,NULL));
  dml_export_options export={.roots=roots,.root_count=3}; dml_capture_result *captured=calloc(1,sizeof(*captured)); CHECK(captured);
  SERVICE(dml_manifest_capture(tx,data,argv[1],&export,true,captured,NULL));
  dml_txn_abort(&tx); OK(dml_repo_close(&repo,NULL));
  dml_manifest_info *infos[3]={0};
  for(size_t i=0;i<3;i++)for(size_t j=0;j<3;j++)if(!memcmp(captured->per_root[j].roots[0].bytes,roots[i].bytes,16))infos[i]=&captured->per_root[j];
  CHECK(infos[0]&&infos[1]&&infos[2]);
  char head[512],tag[512],receipt[512],root[33],stream[65],manifest[65],raw[8192];
  pointer_json(head,sizeof(head),"head",infos[0]); pointer_json(tag,sizeof(tag),"tag",infos[1]); pointer_json(receipt,sizeof(receipt),"head",infos[2]);
  hex(base.bytes,16,root); hex(infos[2]->stream_sha256,32,stream); hex(infos[2]->manifest_sha256,32,manifest);
  int n=snprintf(raw,sizeof(raw),METADATA_PREFIX "\"heads\":{\"main\":%s},\"tags\":{\"v1\":%s},\"receipts\":{\"receipt\":{\"created_at\":1,\"intent\":{\"profile\":\"dml-sync-operation-v1\",\"version\":1,\"action\":\"push\",\"target\":" TARGET ",\"operation_id\":\"receipt\",\"updates\":[{\"kind\":\"head\",\"name\":\"old\",\"op\":\"put\",\"expected\":null,\"target\":\"%s\"}],\"roots\":[\"%s\"],\"pointers\":[%s],\"stream_sha256\":\"%s\",\"manifest_sha256\":\"%s\",\"local\":null}}}}",head,tag,root,root,receipt,stream,manifest);
  CHECK(n>0&&(size_t)n<sizeof(raw));
  dml_cas_snapshot *s=NULL; SERVICE(open_raw(raw,&s,NULL)); CHECK(dml_cas_snapshot_pointer_count(s)==3);
  dml_buffer copied={0}; SERVICE(dml_cas_snapshot_etag(s,&copied,NULL)); CHECK(copied.len==10&&!memcmp(copied.data,"\"original\"",10)); dml_buffer_free(&copied);
  transport t={.data=data,.snapshot=s,.test_reentry=true}; dml_service_error error={0};
  SERVICE(dml_cas_snapshot_validate(s,fetch,probe,&t,argv[1],32u<<20,&error));
  CHECK(t.manifests==3&&t.pieces==9&&t.batch_max==9&&t.probes==4);
  t=(transport){.data=data,.snapshot=s,.fail_fetch=true};
  CHECK(dml_cas_snapshot_validate(s,fetch,probe,&t,argv[1],32u<<20,&error)==DML_SERVICE_TRANSPORT_ERROR); CHECK(!error.cleanup_native_code);
  t=(transport){.data=data,.snapshot=s,.fail_probe=true};
  CHECK(dml_cas_snapshot_validate(s,fetch,probe,&t,argv[1],32u<<20,&error)==DML_SERVICE_TRANSPORT_ERROR); CHECK(!error.cleanup_native_code);
  t=(transport){.data=data,.snapshot=s,.corrupt_piece=true};
  CHECK(dml_cas_snapshot_validate(s,fetch,probe,&t,argv[1],32u<<20,&error)==DML_SERVICE_INTEGRITY_ERROR); CHECK(!error.cleanup_native_code);
  t=(transport){.data=data,.snapshot=s};
  CHECK(dml_cas_snapshot_validate(s,fetch,NULL,&t,argv[1],1048575,&error)==DML_SERVICE_INVALID_BOUNDS);
  CHECK(dml_cas_snapshot_validate(s,fetch,NULL,&t,"/this/path/does/not/exist",32u<<20,&error)==DML_SERVICE_RESOURCE_ERROR);
  SERVICE(dml_cas_snapshot_validate(s,fetch,NULL,&t,argv[1],32u<<20,NULL));
  gc_contract(s,data,argv[1],captured);
#ifdef CAS_GC_FAULT_TESTS
  CAS_GC_FAULT_TESTS(s,data,argv[1],captured);
#endif
#ifdef CAS_EXTRA_TESTS
  CAS_EXTRA_TESTS(s,data,argv[1]);
#endif
  dml_cas_snapshot_close(s);
  publication_contract(data,argv[1],infos[0]);
  publication_variants(data,argv[1],infos[0]);
  publication_driver_contract(data,argv[1],infos[0]);
  free(captured);
  puts("Installed CAS canonical metadata/ETag, typed refs, receipt-only/all-parent planning, batched probes, native import and fault cleanup passed.");
  return 0;
}
