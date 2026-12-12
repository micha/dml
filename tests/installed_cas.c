/* External C-only CAS metadata/planning consumer. */
#include <dml/cas.h>
#include <dml/dml.h>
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
int main(int argc,char **argv) {
  CHECK(argc==2); CHECK(mkdir_private(argv[1])==0); metadata_contract();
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
#ifdef CAS_EXTRA_TESTS
  CAS_EXTRA_TESTS(s,data,argv[1]);
#endif
  dml_cas_snapshot_close(s); free(captured);
  puts("Installed CAS canonical metadata/ETag, typed refs, receipt-only/all-parent planning, batched probes, native import and fault cleanup passed.");
  return 0;
}
