/* External C-only packed CAS service consumer. */
#include <dml/cas.h>
#include <dml/dml.h>
#include <dml/operation.h>
#include <dml/sync.h>
#include <errno.h>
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
#define SERVICE(x) do { dml_service_code c_=(x); if(c_)fprintf(stderr,"service %d at %d\n",(int)c_,__LINE__); CHECK(c_==DML_SERVICE_OK); } while(0)
#define HASH "0000000000000000000000000000000000000000000000000000000000000000"
#define ID "00000000000000000000000000000000"
#define TARGET "{\"backend\":\"plugin\",\"label\":\"x\"}"
#define EMPTY "{\"heads\":{},\"packs\":{},\"profile\":\"dml-cas-packed-v1\",\"receipts\":{},\"tags\":{},\"version\":1}"
static dml_bytes bytes(const char *s) { return (dml_bytes){(const uint8_t *)s,strlen(s)}; }
static void path(char *out,size_t size,const char *parent,const char *name) {
  int n=snprintf(out,size,"%s/%s",parent,name); CHECK(n>0&&(size_t)n<size);
}
static void hex(const uint8_t *in,size_t n,char *out) {
  const char *digits="0123456789abcdef";
  for(size_t i=0;i<n;i++) { out[i*2]=digits[in[i]>>4]; out[i*2+1]=digits[in[i]&15]; }
  out[n*2]=0;
}
static dml_buffer owned(dml_bytes b) { dml_buffer out={0}; if(b.len) { out.data=malloc(b.len); CHECK(out.data); memcpy(out.data,b.data,b.len); out.len=b.len; } return out; }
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
  OK(dml_object_encode(&input,&packed,NULL)); OK(dml_txn_put_object(tx,input.type,packed.data,packed.len,&id,NULL));
  dml_buffer_free(&packed); return id;
}
typedef struct {
  const char *data;
  unsigned indexes,bodies,heads,puts,created;
  dml_buffer metadata,etag;
  bool fail_fetch,corrupt_body,fail_available,missing_index,missing_body;
} transport;
static dml_service_code transport_failure(dml_service_error *e) {
  if(e) { dml_service_error_clear(e); e->code=DML_SERVICE_TRANSPORT_ERROR; strcpy(e->detail,"injected read failure"); }
  return DML_SERVICE_TRANSPORT_ERROR;
}
static dml_service_code fetch(void *ctx,const uint8_t digest[32],uint64_t size,bool ranged,
    uint64_t start,uint64_t end,const char *destination,dml_service_error *e) {
  transport *t=ctx; char hash[65],source[8192]; hex(digest,32,hash);
  if ((ranged&&t->missing_index)||(!ranged&&t->missing_body)) {
    if(ranged)t->indexes++; else t->bodies++;
    if(e) { dml_service_error_clear(e); e->code=DML_SERVICE_NOT_FOUND; }
    return DML_SERVICE_NOT_FOUND;
  }
  CHECK(snprintf(source,sizeof(source),"%s/packs/%s",t->data,hash)>0);
  FILE *input=fopen(source,"rb"),*output=fopen(destination,"wbx"); CHECK(input&&output);
  CHECK(fseek(input,0,SEEK_END)==0); CHECK((uint64_t)ftell(input)==size);
  CHECK(!ranged || (start<=end&&end<size)); CHECK(ranged || (!start&&!end));
  CHECK(fseek(input,(long)(ranged?start:0),SEEK_SET)==0);
  uint64_t remaining=ranged?end-start+1:size; uint8_t block[65536];
  while(remaining) {
    size_t count=remaining>sizeof(block)?sizeof(block):(size_t)remaining;
    CHECK(fread(block,1,count,input)==count);
    if(t->corrupt_body&&!ranged)block[count-1]^=1;
    CHECK(fwrite(block,1,count,output)==count); remaining-=count;
    if(t->fail_fetch)break;
  }
  CHECK(fclose(input)==0&&fclose(output)==0);
  if(ranged)t->indexes++; else t->bodies++;
  return t->fail_fetch?transport_failure(e):DML_SERVICE_OK;
}
static dml_service_code available(void *ctx,const dml_cas_pack_info *packs,size_t count,bool *flags,dml_service_error *e) {
  transport *t=ctx; CHECK(count&&count<=256); t->heads+=(unsigned)count;
  if(t->fail_available)return transport_failure(e);
  for(size_t i=0;i<count;i++) {
    char hash[65],source[8192]; hex(packs[i].sha256,32,hash); CHECK(snprintf(source,sizeof(source),"%s/packs/%s",t->data,hash)>0);
    FILE *input=fopen(source,"rb"); flags[i]=input!=NULL;
    if(input) { CHECK(fseek(input,0,SEEK_END)==0); flags[i]=(uint64_t)ftell(input)==packs[i].size; CHECK(fclose(input)==0); }
  }
  return DML_SERVICE_OK;
}
static dml_service_code never_fetch(void *ctx,const uint8_t digest[32],uint64_t size,bool ranged,uint64_t start,uint64_t end,const char *destination,dml_service_error *e) {
  (void)digest; (void)size; (void)ranged; (void)start; (void)end; (void)destination;
  ++*(size_t *)ctx; return transport_failure(e);
}
typedef struct { transport io; unsigned attempts,cas; bool cas_result,fail_cas; dml_buffer metadata; } publisher;
static dml_service_code pub_fetch(void *ctx,const uint8_t digest[32],uint64_t size,bool ranged,uint64_t start,uint64_t end,const char *destination,dml_service_error *e) { return fetch(&((publisher *)ctx)->io,digest,size,ranged,start,end,destination,e); }
static dml_service_code pub_available(void *ctx,const dml_cas_pack_info *packs,size_t count,bool *flags,dml_service_error *e) { return available(&((publisher *)ctx)->io,packs,count,flags,e); }
static dml_service_code pub_attempt(void *ctx,dml_service_error *e) { (void)e; ((publisher *)ctx)->attempts++; return DML_SERVICE_OK; }
static dml_service_code pub_put(void *ctx,const dml_cas_pack_info *pack,const char *source,bool *created,dml_service_error *e) {
  (void)e; publisher *p=ctx; p->io.puts++;
  char hash[65],destination[8192]; hex(pack->sha256,32,hash); CHECK(snprintf(destination,sizeof(destination),"%s/packs/%s",p->io.data,hash)>0);
  FILE *old=fopen(destination,"rb"); if(old) { CHECK(fclose(old)==0); *created=false; return DML_SERVICE_OK; }
  CHECK(errno==ENOENT); FILE *input=fopen(source,"rb"),*output=fopen(destination,"wbx"); CHECK(input&&output);
  uint8_t block[65536]; uint64_t total=0; size_t n;
  while((n=fread(block,1,sizeof(block),input))) { CHECK(fwrite(block,1,n,output)==n); total+=n; }
  CHECK(!ferror(input)&&fclose(input)==0&&fclose(output)==0&&total==pack->size);
  p->io.created++; *created=true; return DML_SERVICE_OK;
}
static dml_service_code pub_cas(void *ctx,dml_bytes etag,dml_bytes metadata,bool *published,dml_service_error *e) {
  publisher *p=ctx; p->cas++; CHECK(!etag.len || (etag.len==10&&!memcmp(etag.data,"\"original\"",10)));
  if(p->fail_cas)return transport_failure(e);
  *published=p->cas_result; if(*published) { dml_buffer_free(&p->metadata); p->metadata=owned(metadata); } return DML_SERVICE_OK;
}
static dml_buffer intent_for(const char *id,const char *name,const dml_object_id *expected,const dml_object_id *target,const char *op) {
  char wanted[35]="null",root[35]="null",roots[40]="",raw[8192];
  if(expected) { wanted[0]='"'; hex(expected->bytes,16,wanted+1); wanted[33]='"'; wanted[34]=0; }
  if(target) { root[0]='"'; hex(target->bytes,16,root+1); root[33]='"'; root[34]=0; strcpy(roots,root); }
  CHECK(snprintf(raw,sizeof(raw),"{\"profile\":\"dml-sync-operation-v1\",\"version\":1,\"action\":\"push\",\"target\":" TARGET ",\"operation_id\":\"%s\",\"updates\":[{\"kind\":\"head\",\"name\":\"%s\",\"op\":\"%s\",\"expected\":%s,\"target\":%s}],\"roots\":[%s],\"pointers\":[],\"stream_sha256\":null,\"manifest_sha256\":null,\"local\":null}",id,name,op,wanted,root,roots)>0);
  dml_buffer result={0}; SERVICE(dml_operation_canonicalize(DML_OPERATION_INTENT,bytes(raw),false,&result,NULL)); return result;
}
static void metadata_contract(void) {
  dml_cas_snapshot *s=NULL; SERVICE(dml_cas_snapshot_open((dml_bytes){0},(dml_bytes){0},bytes(TARGET),&s,NULL));
  dml_buffer copied={0}; SERVICE(dml_cas_snapshot_metadata(s,&copied,NULL)); CHECK(copied.len==strlen(EMPTY)&&!memcmp(copied.data,EMPTY,copied.len)); dml_buffer_free(&copied);
  CHECK(!dml_cas_snapshot_pack_count(s)&&!dml_cas_snapshot_pack_count(NULL)); dml_cas_pack_info pack={0};
  CHECK(dml_cas_snapshot_pack(s,0,&pack,NULL)==DML_SERVICE_INVALID_BOUNDS);
  CHECK(dml_cas_snapshot_pack(NULL,0,&pack,NULL)==DML_SERVICE_INVALID_ARGUMENT);
  dml_cas_snapshot_close(s);
  rejected("{\"heads\":{},\"inventory_scope\":\"typed-sha256\",\"profile\":\"dml-cas-typed-refs-v1\",\"receipts\":{},\"tags\":{},\"version\":1}",DML_SERVICE_UNSUPPORTED_PROFILE);
  rejected("{\"heads\":{\"main\":{}},\"packs\":{},\"profile\":\"dml-cas-packed-v1\",\"receipts\":{},\"tags\":{},\"version\":1}",DML_SERVICE_INTEGRITY_ERROR);
  rejected("{\"heads\":{},\"packs\":{},\"profile\":\"dml-cas-packed-v1\",\"receipts\":{},\"tags\":{},\"version\":1,\"receipt_ttl_seconds\":true}",DML_SERVICE_INTEGRITY_ERROR);
}
static void repack_contract(dml_cas_snapshot *snapshot,const dml_cas_pack_info *pack,const char *remote,const char *scratch) {
  dml_cas_repack *plan=NULL; dml_cas_repack_info info={0};
  CHECK(dml_cas_repack_open(NULL,NULL,scratch,32u<<20,&plan,NULL)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_cas_repack_open(snapshot,NULL,scratch,1,&plan,NULL)==DML_SERVICE_INVALID_BOUNDS);
  SERVICE(dml_cas_repack_open(snapshot,NULL,scratch,32u<<20,&plan,NULL));
  publisher p={.io={.data=remote},.cas_result=true};
  SERVICE(dml_cas_repack_apply(plan,pub_fetch,pub_available,pub_attempt,pub_put,pub_cas,&p,NULL));
  SERVICE(dml_cas_repack_finish(plan,true,NULL)); SERVICE(dml_cas_repack_inspect(plan,&info,NULL));
  CHECK(info.kept_packs==1&&!info.replaced_packs&&!info.new_packs&&!info.attempted&&!info.published&&!info.unknown&&info.terminal&&info.closed);
  CHECK(!p.cas&&!p.io.puts&&!p.attempts); dml_cas_repack_close(plan); plan=NULL;
  char hash[65],index[65],raw[1024]; hex(pack->sha256,32,hash); hex(pack->index_sha256,32,index);
  CHECK(snprintf(raw,sizeof(raw),"{\"heads\":{},\"packs\":{\"%s\":{\"index_offset\":%llu,\"index_sha256\":\"%s\",\"records\":%u,\"size\":%llu}},\"profile\":\"dml-cas-packed-v1\",\"receipts\":{},\"tags\":{},\"version\":1}",hash,(unsigned long long)pack->index_offset,index,pack->records,(unsigned long long)pack->size)>0);
  dml_cas_snapshot *dead=NULL; SERVICE(open_raw(raw,&dead,NULL));
  for(unsigned mode=0;mode<3;mode++) {
    p=(publisher){.io={.data=remote},.cas_result=mode!=1};
    SERVICE(dml_cas_repack_open(dead,NULL,scratch,32u<<20,&plan,NULL));
    dml_service_code code=dml_cas_repack_apply(plan,pub_fetch,pub_available,pub_attempt,pub_put,pub_cas,&p,NULL);
    CHECK(code==(mode==1?DML_SERVICE_CONFLICT:DML_SERVICE_OK));
    CHECK(p.cas==1&&p.attempts==1&&!p.io.puts&&!p.io.heads);
    code=dml_cas_repack_finish(plan,mode!=2,NULL);
    CHECK(code==(mode==2?DML_SERVICE_TRANSPORT_ERROR:DML_SERVICE_OK));
    info=(dml_cas_repack_info){0}; SERVICE(dml_cas_repack_inspect(plan,&info,NULL));
    CHECK(!info.kept_packs&&info.replaced_packs==1&&!info.new_packs&&info.attempted&&info.terminal&&info.closed);
    CHECK(info.unknown==(mode==2));
    if(mode==2)CHECK(dml_cas_repack_finish(plan,true,NULL)==DML_SERVICE_TRANSPORT_ERROR);
    if(mode!=1) { dml_cas_snapshot *updated=NULL; SERVICE(dml_cas_snapshot_open((dml_bytes){p.metadata.data,p.metadata.len},bytes("\"new\""),bytes(TARGET),&updated,NULL)); CHECK(!dml_cas_snapshot_pack_count(updated)); dml_cas_snapshot_close(updated); }
    dml_cas_repack_close(plan); plan=NULL; dml_buffer_free(&p.metadata);
  }
  dml_cas_snapshot_close(dead);
  /* Metadata captured by an older reader still has every physical body. */
  transport old_reader={.data=remote}; SERVICE(dml_cas_snapshot_validate(snapshot,true,fetch,&old_reader,scratch,32u<<20,NULL));
  CHECK(old_reader.bodies==1);
  dml_cas_repack_close(NULL);
}
#include "cas_gc_cases.h"
#include "cas_admin_cases.h"
int main(int argc,char **argv) {
  CHECK(argc==2); CHECK(mkdir_private(argv[1])==0); metadata_contract();
  char repository[4096],data[4096],remote[4096],packs[4096],retry[4096];
  path(repository,sizeof(repository),argv[1],"repo"); path(data,sizeof(data),argv[1],"data"); path(remote,sizeof(remote),argv[1],"remote");
  CHECK(mkdir_private(data)==0&&mkdir_private(remote)==0); path(packs,sizeof(packs),remote,"packs"); CHECK(mkdir_private(packs)==0);
  dml_repo *repo=NULL; dml_txn *tx=NULL; dml_repo_options options={.create=true,.map_size=32u<<20};
  OK(dml_repo_open(repository,&options,&repo,NULL)); OK(dml_txn_begin(repo,DML_TXN_WRITE,&tx,NULL));
  dml_object_id tree=put(tx,(dml_object_input){.type=DML_REC_TREE});
  dml_object_input commit={.type=DML_REC_COMMIT}; commit.value.commit.tree=tree;
  dml_object_id base=put(tx,commit); commit.value.commit.parents=(dml_id_array){&base,1}; dml_object_id left=put(tx,commit);
  dml_datum_input datum_input={.kind=DML_DATUM_BYTES,.value.bytes=bytes("right")}; dml_buffer packed={0}; dml_object_id datum;
  OK(dml_datum_encode(&datum_input,&packed,NULL)); OK(dml_txn_put_datum(tx,packed.data,packed.len,&datum,NULL)); dml_buffer_free(&packed);
  dml_object_id node=put(tx,(dml_object_input){.type=DML_REC_NODE,.value.node={DML_NODE_LITERAL,datum}});
  dml_object_id dag=put(tx,(dml_object_input){.type=DML_REC_DAG,.value.dag={.root=node}});
  dml_tree_entry entry={bytes("right"),dag}; dml_object_id right_tree=put(tx,(dml_object_input){.type=DML_REC_TREE,.value.tree={&entry,1}});
  commit.value.commit.tree=right_tree; dml_object_id right=put(tx,commit),parents[]={left,right};
  commit.value.commit.tree=tree; commit.value.commit.parents=(dml_id_array){parents,2}; dml_object_id merge=put(tx,commit);
  OK(dml_txn_commit(&tx,NULL));
  CHECK(dml_cas_source_validate(NULL,&merge,1,NULL,NULL)==DML_SERVICE_CORE_ERROR);
  OK(dml_txn_begin(repo,DML_TXN_READ,&tx,NULL)); SERVICE(dml_cas_source_validate(tx,NULL,0,argv[1],NULL)); SERVICE(dml_cas_source_validate(tx,&merge,1,argv[1],NULL));
  dml_object_id duplicate[]={merge,merge}; CHECK(dml_cas_source_validate(tx,duplicate,2,argv[1],NULL)==DML_SERVICE_INVALID_ARGUMENT);
  dml_txn_abort(&tx);
  dml_cas_snapshot *empty=NULL; SERVICE(dml_cas_snapshot_open((dml_bytes){0},(dml_bytes){0},bytes(TARGET),&empty,NULL));
  dml_buffer intent=intent_for("first","main",NULL,&merge,"put");
  dml_cas_publication_options publication_options={.repository=repo,.directory=data,.scratch_parent=argv[1],.import_map_size=32u<<20,.now_epoch_s=100};
  dml_cas_publication *plan=NULL; SERVICE(dml_cas_publication_open(empty,(dml_bytes){intent.data,intent.len},&publication_options,&plan,NULL));
  publisher p={.io={.data=remote},.cas_result=true}; SERVICE(dml_cas_publication_prepare(plan,pub_fetch,&p,NULL)); CHECK(dml_cas_publication_pack_count(plan)==1);
  {
    dml_cas_pack_info first={0}; dml_buffer first_path={0}; SERVICE(dml_cas_publication_pack(plan,0,&first,&first_path,NULL));
    char *name=malloc(first_path.len+1); CHECK(name); memcpy(name,first_path.data,first_path.len); name[first_path.len]=0;
    SERVICE(dml_cas_publication_stage(plan,&first,name,pub_available,pub_attempt,pub_put,&p,NULL));
    CHECK(p.io.puts==1&&p.io.created==1&&!p.io.heads&&!p.io.bodies&&!p.io.indexes);
    free(name); dml_buffer_free(&first_path);
  }
  dml_cas_publication_close(plan); plan=NULL;
  publication_options.repository=NULL; /* Complete verified plan survives source loss. */
  SERVICE(dml_cas_publication_open(empty,(dml_bytes){intent.data,intent.len},&publication_options,&plan,NULL));
  SERVICE(dml_cas_publication_prepare(plan,pub_fetch,&p,NULL)); CHECK(dml_cas_publication_pack_count(plan)==1&&!p.io.bodies&&!p.io.indexes);
  dml_cas_pack_info pack={0}; dml_buffer stage_path={0}; SERVICE(dml_cas_publication_pack(plan,0,&pack,&stage_path,NULL)); CHECK(pack.records==9&&pack.chunks>0);
  char *stage=malloc(stage_path.len+1); CHECK(stage); memcpy(stage,stage_path.data,stage_path.len); stage[stage_path.len]=0;
  SERVICE(dml_cas_publication_stage(plan,&pack,stage,pub_available,pub_attempt,pub_put,&p,NULL)); CHECK(p.io.puts==1&&p.io.created==1&&p.io.heads==1&&!p.io.bodies&&!p.io.indexes);
  SERVICE(dml_cas_publication_publish(plan,pub_attempt,pub_cas,&p,101,NULL)); CHECK(p.cas==1&&p.attempts==2);
  dml_cas_publication_info info={0}; SERVICE(dml_cas_publication_inspect(plan,&info,NULL)); CHECK(info.published&&info.terminal&&!info.unknown);
  dml_cas_publication_close(plan); plan=NULL; free(stage); dml_buffer_free(&stage_path); dml_cas_snapshot_close(empty);
  dml_cas_snapshot *snapshot=NULL; SERVICE(dml_cas_snapshot_open((dml_bytes){p.metadata.data,p.metadata.len},bytes("\"original\""),bytes(TARGET),&snapshot,NULL)); CHECK(dml_cas_snapshot_pack_count(snapshot)==1);
  dml_cas_pack_info copied={0}; SERVICE(dml_cas_snapshot_pack(snapshot,0,&copied,NULL)); CHECK(!copied.chunks&&copied.size==pack.size);
  transport t={.data=remote}; SERVICE(dml_cas_snapshot_validate(snapshot,false,fetch,&t,argv[1],32u<<20,NULL)); CHECK(t.indexes==1&&!t.bodies);
  t=(transport){.data=remote}; SERVICE(dml_cas_snapshot_validate(snapshot,true,fetch,&t,argv[1],32u<<20,NULL)); CHECK(t.indexes==1&&t.bodies==1);
  t=(transport){.data=remote,.corrupt_body=true}; CHECK(dml_cas_snapshot_validate(snapshot,true,fetch,&t,argv[1],32u<<20,NULL)==DML_SERVICE_INTEGRITY_ERROR);
  t=(transport){.data=remote,.missing_index=true}; CHECK(dml_cas_snapshot_validate(snapshot,false,fetch,&t,argv[1],32u<<20,NULL)==DML_SERVICE_INTEGRITY_ERROR); CHECK(t.indexes==1&&!t.bodies);
  t=(transport){.data=remote,.missing_body=true}; CHECK(dml_cas_snapshot_validate(snapshot,true,fetch,&t,argv[1],32u<<20,NULL)==DML_SERVICE_INTEGRITY_ERROR); CHECK(t.indexes==1&&t.bodies==1);
  t=(transport){.data=remote,.fail_fetch=true}; CHECK(dml_cas_snapshot_validate(snapshot,false,fetch,&t,argv[1],32u<<20,NULL)==DML_SERVICE_TRANSPORT_ERROR);
  dml_buffer receipt={0}; SERVICE(dml_cas_receipt_lookup(snapshot,(dml_bytes){intent.data,intent.len},&receipt,NULL));
  char *receipt_text=malloc(receipt.len+1); CHECK(receipt_text); memcpy(receipt_text,receipt.data,receipt.len); receipt_text[receipt.len]=0; CHECK(strstr(receipt_text,"\"stream_sha256\":null")); free(receipt_text); dml_buffer_free(&receipt);
  /* Historical recovery opens no source/data/cache, even with absent source. */
  publication_options=(dml_cas_publication_options){.import_map_size=32u<<20,.now_epoch_s=102};
  SERVICE(dml_cas_publication_open(snapshot,(dml_bytes){intent.data,intent.len},&publication_options,&plan,NULL)); size_t fetched=0;
  SERVICE(dml_cas_publication_prepare(plan,never_fetch,&fetched,NULL)); SERVICE(dml_cas_publication_publish(plan,pub_attempt,pub_cas,&p,102,NULL)); CHECK(!fetched&&p.cas==1&&!dml_cas_publication_pack_count(plan)); dml_cas_publication_close(plan); plan=NULL;
  admin_contract(snapshot,&intent,&merge);
  repack_contract(snapshot,&pack,remote,argv[1]);
  gc_contract(snapshot,remote,argv[1]);
  /* Same-tip validates source, reuses membership, and needs no body GET/PUT. */
  path(retry,sizeof(retry),argv[1],"retry"); CHECK(mkdir_private(retry)==0); dml_buffer same_tip=intent_for("same","main",&merge,&merge,"put");
  publication_options=(dml_cas_publication_options){.repository=repo,.directory=retry,.scratch_parent=argv[1],.import_map_size=32u<<20,.now_epoch_s=103};
  SERVICE(dml_cas_publication_open(snapshot,(dml_bytes){same_tip.data,same_tip.len},&publication_options,&plan,NULL));
  SERVICE(dml_cas_publication_prepare(plan,pub_fetch,&p,NULL)); CHECK(!dml_cas_publication_pack_count(plan)&&!p.io.bodies);
  SERVICE(dml_cas_publication_publish(plan,pub_attempt,pub_cas,&p,104,NULL)); CHECK(p.cas==2&&p.io.puts==1);
  dml_cas_publication_close(plan);
#ifdef CAS_EXTRA_TESTS
  CAS_EXTRA_TESTS(snapshot,remote,argv[1],repo);
#endif
  dml_cas_snapshot_close(snapshot); dml_buffer_free(&same_tip); dml_buffer_free(&intent); dml_buffer_free(&p.metadata);
  OK(dml_repo_close(&repo,NULL));
  puts("Installed packed CAS: source READ validation, pack enumeration/staging, zero fresh readbacks, deep audit, historical receipts, no-delta publication and online repack open/apply/finish/inspect/close with old-reader survival passed.");
  return 0;
}
