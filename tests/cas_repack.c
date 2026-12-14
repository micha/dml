#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lmdb.h>
#ifndef _WIN32
#include <dirent.h>
#endif
#include "dml/cas.h"
static size_t allocations,fail_allocation,events,fail_event,environments,disks,fail_disk;
static bool small_map,fail_put;
uint64_t dml_cas_test_byte_limit=UINT64_C(1)<<40;
uint64_t dml_cas_test_count_limit=UINT64_C(16777216);
size_t dml_cas_test_list_limit=DML_CAS_RECEIPT_LIST_MAX_SIZE;
void *dml_cas_test_malloc(size_t n) { return ++allocations==fail_allocation?NULL:malloc(n); }
void *dml_cas_test_realloc(void *p,size_t n) { return ++allocations==fail_allocation?NULL:realloc(p,n); }
void *dml_repack_malloc(size_t n) { return dml_cas_test_malloc(n); }
void *dml_repack_realloc(void *p,size_t n) { return dml_cas_test_realloc(p,n); }
static bool disk_fault(void) { if (++disks!=fail_disk) return false; errno=EIO; return true; }
FILE *dml_repack_fopen(const char *p,const char *m) { return disk_fault()?NULL:fopen(p,m); }
size_t dml_repack_fread(void *p,size_t a,size_t b,FILE *f) { return disk_fault()?0:fread(p,a,b,f); }
size_t dml_repack_fwrite(const void *p,size_t a,size_t b,FILE *f) { return disk_fault()?0:fwrite(p,a,b,f); }
int dml_repack_fseek(FILE *f,long n,int w) { return disk_fault()?-1:fseek(f,n,w); }
int dml_repack_fclose(FILE *f) { bool bad=disk_fault(); int result=fclose(f); return bad?EOF:result; }
static bool fault(void) { return ++events==fail_event; }
int dml_cas_remove(const char *p) { return remove(p); }
int dml_cas_env_create(MDB_env **e) { if(fault())return ENOMEM; int n=mdb_env_create(e); if(!n)environments++; return n; }
int dml_cas_mapsize(MDB_env *e,size_t n) { return fault()?EIO:mdb_env_set_mapsize(e,small_map?8192:n); }
int dml_cas_env_open(MDB_env *e,const char *p,unsigned f,mdb_mode_t m) { return fault()?EIO:mdb_env_open(e,p,f,m); }
void dml_cas_env_close(MDB_env *e) { if(!environments)abort(); environments--; mdb_env_close(e); }
int dml_cas_begin(MDB_env *e,MDB_txn *p,unsigned f,MDB_txn **t) { return fault()?EIO:mdb_txn_begin(e,p,f,t); }
int dml_cas_dbi(MDB_txn *t,const char *n,unsigned f,MDB_dbi *d) { return fault()?EIO:mdb_dbi_open(t,n,f,d); }
int dml_cas_get(MDB_txn *t,MDB_dbi d,MDB_val *k,MDB_val *v) { return fault()?EIO:mdb_get(t,d,k,v); }
int dml_cas_put(MDB_txn *t,MDB_dbi d,MDB_val *k,MDB_val *v,unsigned f) { return fault()?MDB_MAP_FULL:mdb_put(t,d,k,v,f); }
int dml_cas_commit(MDB_txn *t) { if(fault()) { mdb_txn_abort(t); return EIO; } return mdb_txn_commit(t); }
int dml_cas_cursor_open(MDB_txn *t,MDB_dbi d,MDB_cursor **c) { return fault()?EIO:mdb_cursor_open(t,d,c); }
int dml_cas_cursor_get(MDB_cursor *c,MDB_val *k,MDB_val *v,MDB_cursor_op op) { return fault()?EIO:mdb_cursor_get(c,k,v,op); }
static void native_extra(dml_cas_snapshot *,const char *,const char *,dml_repo *);
#define CAS_EXTRA_TESTS native_extra
#define main installed_contract
#include "installed_cas.c"
#undef main
#include "dml/transfer.h"
typedef struct { dml_record_type type; dml_object_id id; } record;
static record object(dml_txn *tx,dml_object_input input) { return (record){input.type,put(tx,input)}; }
static record datum(dml_txn *tx,const uint8_t *data,size_t n) {
  dml_datum_input input={.kind=DML_DATUM_BYTES,.value.bytes={data,n}}; dml_buffer b={0}; record r={.type=DML_REC_DATUM};
  OK(dml_datum_encode(&input,&b,NULL)); OK(dml_txn_put_datum(tx,b.data,b.len,&r.id,NULL)); dml_buffer_free(&b); return r;
}
static void le64(uint8_t *b,uint64_t n) { for(unsigned i=0;i<8;i++)b[i]=(uint8_t)(n>>(8*i)); }
static dml_cas_pack_info build(dml_repo *repo,const record *rows,size_t count,const char *remote,const char *parent) {
  char frames[8192],one[8192],temporary[8192],destination[8192],digest[65];
  path(frames,sizeof(frames),parent,"fixture.dmlf"); path(one,sizeof(one),parent,"fixture.record"); path(temporary,sizeof(temporary),parent,"fixture.pack");
  FILE *output=fopen(frames,"wbx"); CHECK(output); uint8_t header[16]={'D','M','L','F',1,0,0,0}; le64(header+8,count); CHECK(fwrite(header,1,16,output)==16);
  dml_txn *tx=NULL; OK(dml_txn_begin(repo,DML_TXN_READ,&tx,NULL));
  for(size_t i=0;i<count;i++) {
    OK(dml_txn_export_record_file(tx,rows[i].type,&rows[i].id,one,NULL)); FILE *input=fopen(one,"rb"); CHECK(input);
    uint8_t block[65536]; size_t n; while((n=fread(block,1,sizeof(block),input)))CHECK(fwrite(block,1,n,output)==n);
    CHECK(!ferror(input)&&fclose(input)==0&&remove(one)==0);
  }
  dml_txn_abort(&tx); CHECK(fclose(output)==0); dml_cas_pack_info pack={0}; SERVICE(dml_cas_pack_build(frames,temporary,parent,&pack,NULL));
  hex(pack.sha256,32,digest); CHECK(snprintf(destination,sizeof(destination),"%s/packs/%s",remote,digest)>0);
  FILE *old=fopen(destination,"rb"); if(old) { CHECK(fclose(old)==0&&remove(temporary)==0); } else CHECK(rename(temporary,destination)==0);
  CHECK(remove(frames)==0); return pack;
}
static dml_cas_snapshot *snapshot_for(const dml_cas_pack_info *packs,size_t count,const dml_object_id *root,dml_cas_snapshot *original) {
  char *raw=malloc(1024+count*320); CHECK(raw); char tip[33]; if(root)hex(root->bytes,16,tip);
  dml_buffer old={0}; if(original)SERVICE(dml_cas_snapshot_metadata(original,&old,NULL));
  char *oldtext=malloc(old.len+1); CHECK(oldtext); if(old.len)memcpy(oldtext,old.data,old.len); oldtext[old.len]=0;
  char *receipts=NULL; size_t receipt_len=2;
  if(old.len) { receipts=strstr(oldtext,"\"receipts\":"); CHECK(receipts); receipts+=11;
    char *end=strstr(receipts,",\"tags\":"); CHECK(end); receipt_len=(size_t)(end-receipts); }
  size_t capacity=1024+count*320+receipt_len; raw=realloc(raw,capacity); CHECK(raw);
  size_t used=(size_t)snprintf(raw,capacity,"{\"heads\":{},\"packs\":{");
  for(size_t i=0;i<count;i++) {
    char sha[65],index[65]; hex(packs[i].sha256,32,sha); hex(packs[i].index_sha256,32,index);
    int n=snprintf(raw+used,capacity-used,"%s\"%s\":{\"size\":%llu,\"index_offset\":%llu,\"index_sha256\":\"%s\",\"records\":%u}",i?",":"",sha,(unsigned long long)packs[i].size,(unsigned long long)packs[i].index_offset,index,packs[i].records);
    CHECK(n>0&&(size_t)n<capacity-used); used+=(size_t)n;
  }
  int n=snprintf(raw+used,capacity-used,"},\"profile\":\"dml-cas-packed-v1\",\"receipts\":%.*s,\"receipt_ttl_seconds\":300,\"tags\":{",(int)receipt_len,receipts?receipts:"{}");
  CHECK(n>0&&(size_t)n<capacity-used); used+=(size_t)n;
  if(root) { n=snprintf(raw+used,capacity-used,"\"release\":\"%s\"",tip); CHECK(n>0); used+=(size_t)n; }
  CHECK(snprintf(raw+used,capacity-used,"},\"version\":1}")>0);
  dml_cas_snapshot *s=NULL; SERVICE(open_raw(raw,&s,NULL)); free(raw); free(oldtext); dml_buffer_free(&old); return s;
}
static void no_scratch(const char *parent) {
#ifndef _WIN32
  DIR *d=opendir(parent); CHECK(d); struct dirent *entry;
  while((entry=readdir(d)))CHECK(strncmp(entry->d_name,".dml-",5));
  CHECK(closedir(d)==0);
#else
  (void)parent;
#endif
}
static dml_service_code repack_put(void *ctx,const dml_cas_pack_info *p,const char *source,bool *created,dml_service_error *e) {
  if(fail_put) { ((publisher *)ctx)->io.puts++; return transport_failure(e); }
  return pub_put(ctx,p,source,created,e);
}
static dml_service_code run(dml_cas_snapshot *s,const char *remote,const char *parent,publisher *p,dml_cas_repack_info *info,dml_service_error *e) {
  dml_cas_repack *plan=NULL;
  dml_service_code code=dml_cas_repack_open(s,NULL,parent,32u<<20,&plan,e);
  if(!code)code=dml_cas_repack_apply(plan,pub_fetch,pub_available,pub_attempt,repack_put,pub_cas,p,e);
  CHECK(!environments); /* No scratch txn/env survives into host transport close. */
  (void)remote;
  if(plan) {
    dml_service_error close_error={0}; dml_cas_repack_info state={0}; SERVICE(dml_cas_repack_inspect(plan,&state,NULL));
    if(state.terminal) { dml_service_code closed=dml_cas_repack_finish(plan,true,&close_error); if(!code) { code=closed; if(e)*e=close_error; } }
    if(info) { *info=(dml_cas_repack_info){0}; SERVICE(dml_cas_repack_inspect(plan,info,NULL)); }
  }
  dml_cas_repack_close(plan); return code;
}
static void native_extra(dml_cas_snapshot *original,const char *remote,const char *parent,dml_repo *repo) {
  dml_txn *tx=NULL; OK(dml_txn_begin(repo,DML_TXN_WRITE,&tx,NULL));
  record tree=object(tx,(dml_object_input){.type=DML_REC_TREE});
  record base=object(tx,(dml_object_input){.type=DML_REC_COMMIT,.value.commit={.tree=tree.id}});
  record value=datum(tx,(const uint8_t *)"repack-live",11);
  record node=object(tx,(dml_object_input){.type=DML_REC_NODE,.value.node={DML_NODE_LITERAL,value.id}});
  record dag=object(tx,(dml_object_input){.type=DML_REC_DAG,.value.dag={.root=node.id}});
  dml_tree_entry entry={bytes("repack"),dag.id}; record live_tree=object(tx,(dml_object_input){.type=DML_REC_TREE,.value.tree={&entry,1}});
  record left=object(tx,(dml_object_input){.type=DML_REC_COMMIT,.value.commit={.tree=live_tree.id,.parents={&base.id,1}}});
  record right=object(tx,(dml_object_input){.type=DML_REC_COMMIT,.value.commit={.tree=tree.id,.parents={&base.id,1}}});
  dml_object_id parents[]={left.id,right.id}; record merge=object(tx,(dml_object_input){.type=DML_REC_COMMIT,.value.commit={.tree=tree.id,.parents={parents,2}}});
  record dead1=datum(tx,(const uint8_t *)"dead-first",10),dead2=datum(tx,(const uint8_t *)"dead-second",11);
  OK(dml_txn_commit(&tx,NULL));
  record a[]={tree,base,value,node,dag,live_tree,left},b[]={tree,right,merge,dead1};
  dml_cas_pack_info packs[]={build(repo,a,7,remote,parent),build(repo,b,4,remote,parent),build(repo,&dead2,1,remote,parent)};
  dml_cas_snapshot *s=snapshot_for(packs,3,&merge.id,original); publisher p={.io={.data=remote},.cas_result=true};
  dml_cas_repack_info info={0}; dml_service_error error={0};
  SERVICE(run(s,remote,parent,&p,&info,&error));
  CHECK(info.kept_packs==0&&info.replaced_packs==3&&info.new_packs==1&&info.published&&!info.unknown&&info.closed);
  CHECK(p.cas==1&&p.io.puts==1&&p.attempts==2&&!p.io.heads&&p.io.bodies==2); CHECK(!environments); no_scratch(parent);
  dml_cas_snapshot *updated=NULL; SERVICE(dml_cas_snapshot_open((dml_bytes){p.metadata.data,p.metadata.len},bytes("\"original\""),bytes(TARGET),&updated,NULL));
  CHECK(dml_cas_snapshot_pack_count(updated)==1); transport reader={.data=remote}; SERVICE(dml_cas_snapshot_validate(s,true,fetch,&reader,parent,32u<<20,NULL)); CHECK(reader.bodies==3);
  reader=(transport){.data=remote}; SERVICE(dml_cas_snapshot_validate(updated,true,fetch,&reader,parent,32u<<20,NULL)); CHECK(reader.bodies==1);
  dml_buffer before={0},after={0}; SERVICE(dml_cas_receipt_list(s,&before,NULL)); SERVICE(dml_cas_receipt_list(updated,&after,NULL));
  CHECK(before.len==after.len&&!memcmp(before.data,after.data,before.len)); dml_buffer_free(&before); dml_buffer_free(&after);
  dml_buffer metadata={0}; SERVICE(dml_cas_snapshot_metadata(updated,&metadata,NULL));
  char *text=malloc(metadata.len+1); CHECK(text); memcpy(text,metadata.data,metadata.len); text[metadata.len]=0;
  CHECK(strstr(text,"\"receipt_ttl_seconds\":300")&&strstr(text,"\"release\"")); free(text); dml_buffer_free(&metadata);
  dml_buffer_free(&p.metadata); p=(publisher){.io={.data=remote},.cas_result=true}; SERVICE(run(updated,remote,parent,&p,&info,&error));
  CHECK(info.kept_packs==1&&!info.replaced_packs&&!info.new_packs&&!info.attempted&&!p.cas&&!p.io.puts); dml_cas_snapshot_close(updated);
  p=(publisher){.io={.data=remote},.cas_result=false}; CHECK(run(s,remote,parent,&p,&info,&error)==DML_SERVICE_CONFLICT); CHECK(p.cas==1&&info.closed&&!info.unknown&&!info.published&&p.io.heads==1); dml_buffer_free(&p.metadata);
  p=(publisher){.io={.data=remote},.cas_result=true,.fail_cas=true}; CHECK(run(s,remote,parent,&p,&info,&error)==DML_SERVICE_TRANSPORT_ERROR); CHECK(info.unknown&&info.closed&&p.cas==1); dml_buffer_free(&p.metadata);
  p=(publisher){.io={.data=remote,.fail_fetch=true},.cas_result=true}; CHECK(run(s,remote,parent,&p,&info,&error)==DML_SERVICE_TRANSPORT_ERROR); CHECK(!info.attempted&&!info.unknown&&!p.cas); dml_buffer_free(&p.metadata);
  p=(publisher){.io={.data=remote,.fail_available=true},.cas_result=true}; CHECK(run(s,remote,parent,&p,&info,&error)==DML_SERVICE_TRANSPORT_ERROR); CHECK(info.attempted&&info.unknown&&!p.cas); dml_buffer_free(&p.metadata);
  p=(publisher){.io={.data=remote},.cas_result=true}; fail_put=true; CHECK(run(s,remote,parent,&p,&info,&error)==DML_SERVICE_TRANSPORT_ERROR); fail_put=false; CHECK(info.unknown&&!p.cas);
  /* Sweep all instrumented native allocations, fixed scratch operations and
   * repack disk boundaries. Each failed one-shot plan releases owned scratch. */
  allocations=events=disks=0; p=(publisher){.io={.data=remote},.cas_result=true}; SERVICE(run(s,remote,parent,&p,NULL,&error)); dml_buffer_free(&p.metadata);
  size_t total_allocations=allocations,total_events=events,total_disks=disks; CHECK(total_allocations&&total_events&&total_disks);
  for(size_t i=1;i<=total_allocations;i++) {
    allocations=0; fail_allocation=i; p=(publisher){.io={.data=remote},.cas_result=true};
    dml_service_code c=run(s,remote,parent,&p,NULL,&error); fail_allocation=0;
    if(c!=DML_SERVICE_RESOURCE_ERROR)fprintf(stderr,"repack allocation %zu/%zu -> %d %s\n",i,total_allocations,c,error.detail);
    CHECK(c==DML_SERVICE_RESOURCE_ERROR&&error.cause==DML_OUT_OF_MEMORY&&!environments); dml_buffer_free(&p.metadata); no_scratch(parent);
  }
  for(size_t i=1;i<=total_events;i++) {
    events=0; fail_event=i; p=(publisher){.io={.data=remote},.cas_result=true};
    dml_service_code c=run(s,remote,parent,&p,NULL,&error); fail_event=0;
    if(c!=DML_SERVICE_RESOURCE_ERROR)fprintf(stderr,"repack scratch %zu/%zu -> %d %s\n",i,total_events,c,error.detail);
    CHECK(c==DML_SERVICE_RESOURCE_ERROR&&!environments); dml_buffer_free(&p.metadata); no_scratch(parent);
  }
  for(size_t i=1;i<=total_disks;i++) {
    disks=0; fail_disk=i; p=(publisher){.io={.data=remote},.cas_result=true};
    dml_service_code c=run(s,remote,parent,&p,NULL,&error); fail_disk=0;
    if(c!=DML_SERVICE_RESOURCE_ERROR)fprintf(stderr,"repack disk %zu/%zu -> %d %s\n",i,total_disks,c,error.detail);
    CHECK(c==DML_SERVICE_RESOURCE_ERROR&&error.cause==DML_STORAGE_ERROR&&!environments); dml_buffer_free(&p.metadata); no_scratch(parent);
  }
  small_map=true; p=(publisher){.io={.data=remote},.cas_result=true}; CHECK(run(s,remote,parent,&p,NULL,&error)==DML_SERVICE_RESOURCE_ERROR&&error.cause==DML_MAP_FULL); small_map=false; CHECK(!environments); no_scratch(parent);
  printf("Online repack: exact tag/all-parent closure, duplicate reuse, dead removal, coalescing/no-op, old reader, original-ETag conflict, upload/CAS failures; %zu allocation, %zu scratch and %zu disk faults passed.\n",total_allocations,total_events,total_disks);
  dml_cas_snapshot_close(s);
  /* A clean large singleton is retained byte-for-byte, even though its small
   * referencing pack is eligible for canonical reconstruction. */
  uint8_t *large=malloc(2u<<20); CHECK(large); memset(large,0x5a,2u<<20);
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&tx,NULL)); record big=datum(tx,large,2u<<20); free(large);
  record big_node=object(tx,(dml_object_input){.type=DML_REC_NODE,.value.node={DML_NODE_LITERAL,big.id}});
  record big_dag=object(tx,(dml_object_input){.type=DML_REC_DAG,.value.dag={.root=big_node.id}});
  entry=(dml_tree_entry){bytes("large"),big_dag.id}; record big_tree=object(tx,(dml_object_input){.type=DML_REC_TREE,.value.tree={&entry,1}});
  record big_commit=object(tx,(dml_object_input){.type=DML_REC_COMMIT,.value.commit={.tree=big_tree.id}}); OK(dml_txn_commit(&tx,NULL));
  record small[]={big_node,big_dag,big_tree,big_commit}; dml_cas_pack_info big_packs[]={build(repo,&big,1,remote,parent),build(repo,small,4,remote,parent)};
  s=snapshot_for(big_packs,2,&big_commit.id,NULL); p=(publisher){.io={.data=remote},.cas_result=true}; SERVICE(run(s,remote,parent,&p,&info,&error));
  CHECK(info.kept_packs==2&&!info.new_packs&&!info.replaced_packs&&!p.cas&&!p.io.puts);
  dml_cas_repack *tiny=NULL; SERVICE(dml_cas_repack_open(s,NULL,parent,1u<<20,&tiny,NULL));
  p=(publisher){.io={.data=remote},.cas_result=true}; CHECK(dml_cas_repack_apply(tiny,pub_fetch,pub_available,pub_attempt,pub_put,pub_cas,&p,&error)==DML_SERVICE_RESOURCE_ERROR&&error.cause==DML_MAP_FULL); CHECK(!p.cas&&!p.io.puts); dml_cas_repack_close(tiny); dml_cas_snapshot_close(s); no_scratch(parent);
  /* All-live multi-record packs use decoded frame bytes, not compressed size,
   * for the 8 MiB keep threshold. All nine DAGs belong to the tag closure. */
  uint8_t *payload=malloc(950u<<10); CHECK(payload); memset(payload,0x61,950u<<10);
  record broad[29]; dml_tree_entry entries[9]; char names[9][8];
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&tx,NULL));
  for(size_t i=0;i<9;i++) {
    payload[0]=(uint8_t)i; broad[i*3]=datum(tx,payload,950u<<10);
    broad[i*3+1]=object(tx,(dml_object_input){.type=DML_REC_NODE,.value.node={DML_NODE_LITERAL,broad[i*3].id}});
    broad[i*3+2]=object(tx,(dml_object_input){.type=DML_REC_DAG,.value.dag={.root=broad[i*3+1].id}});
    CHECK(snprintf(names[i],sizeof(names[i]),"item%u",(unsigned)i)>0); entries[i]=(dml_tree_entry){bytes(names[i]),broad[i*3+2].id};
  }
  free(payload); broad[27]=object(tx,(dml_object_input){.type=DML_REC_TREE,.value.tree={entries,9}});
  broad[28]=object(tx,(dml_object_input){.type=DML_REC_COMMIT,.value.commit={.tree=broad[27].id}}); OK(dml_txn_commit(&tx,NULL));
  dml_cas_pack_info broad_pack=build(repo,broad,29,remote,parent); CHECK(broad_pack.size<(8u<<20));
  s=snapshot_for(&broad_pack,1,&broad[28].id,NULL); p=(publisher){.io={.data=remote},.cas_result=true}; SERVICE(run(s,remote,parent,&p,&info,&error));
  CHECK(info.kept_packs==1&&!info.replaced_packs&&!info.new_packs&&!p.io.puts&&!p.cas); dml_cas_snapshot_close(s);
  /* Catalog-sized pagination uses disk accounting even when no pack body is
   * reachable. Receipts, including the original historical root, retain none. */
  record many[128]; dml_cas_pack_info many_packs[128]; OK(dml_txn_begin(repo,DML_TXN_WRITE,&tx,NULL));
  for(size_t i=0;i<128;i++) { char value_text[32]; int n=snprintf(value_text,sizeof(value_text),"many-dead-%u",(unsigned)i); CHECK(n>0); many[i]=datum(tx,(const uint8_t *)value_text,(size_t)n); }
  OK(dml_txn_commit(&tx,NULL));
  for(size_t i=0;i<128;i++)many_packs[i]=build(repo,&many[i],1,remote,parent);
  s=snapshot_for(many_packs,128,NULL,original); p=(publisher){.io={.data=remote},.cas_result=true}; SERVICE(run(s,remote,parent,&p,&info,&error));
  CHECK(!info.kept_packs&&info.replaced_packs==128&&!info.new_packs&&p.io.indexes==128&&!p.io.bodies&&!p.io.puts&&p.cas==1);
  dml_buffer_free(&p.metadata); dml_cas_snapshot_close(s); CHECK(!environments); no_scratch(parent);
  puts("Online repack resource vectors: retained raw large singleton, retained compressed >=8 MiB all-live pack, explicit 1 MiB import map-full, 128 dead-pack indexes without body fetch passed.");
}
int main(int argc,char **argv) { return installed_contract(argc,argv); }
