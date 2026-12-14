#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <lmdb.h>
#ifdef _WIN32
#include <direct.h>
#include <io.h>
#include <windows.h>
#define seek_file _fseeki64
#define sync_file _commit
#define make_dir(p) _mkdir(p)
#else
#include <unistd.h>
#define seek_file fseeko
#define sync_file fsync
#define make_dir(p) mkdir(p, 0700)
#endif
#include "dml/cas.h"
#include "../src/cas_pack_internal.h"
#include "../src/sha256.h"
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"cas_pack:%d: %s\n",__LINE__,#x); exit(1); } } while (0)
#define OK(x) CHECK((x) == DML_OK)
#define SERVICE(x) CHECK((x) == DML_SERVICE_OK)
static const char *fault_name;
static size_t fault_n, fault_seen;
static bool cleanup_failure;
static bool fail(const char *name) {
  if (fault_name && strcmp(fault_name, name) == 0 && ++fault_seen == fault_n) { errno = EIO; return true; }
  return false;
}
void *dml_pack_test_malloc(size_t n) { return fail("malloc") ? NULL : malloc(n); }
void *dml_pack_test_calloc(size_t n,size_t s) { return fail("calloc") ? NULL : calloc(n,s); }
void *dml_pack_test_realloc(void *p,size_t n) { return fail("realloc") ? NULL : realloc(p,n); }
FILE *dml_pack_test_fopen(const char *p,const char *m) { return fail("fopen") ? NULL : fopen(p,m); }
size_t dml_pack_test_fread(void *p,size_t s,size_t n,FILE *f) { return fail("fread") ? 0 : fread(p,s,n,f); }
size_t dml_pack_test_fwrite(const void *p,size_t s,size_t n,FILE *f) { return fail("fwrite") ? 0 : fwrite(p,s,n,f); }
int dml_pack_test_fflush(FILE *f) { return fail("fflush") ? EOF : fflush(f); }
int dml_pack_test_fclose(FILE *f) { int result=fclose(f); return fail("fclose") ? EOF : result; }
int dml_pack_test_rename(const char *a,const char *b) { return fail("rename") ? -1 : rename(a,b); }
int dml_pack_test_install(const char *a,const char *b) {
  if(fail("install"))return -1;
#ifdef _WIN32
  if(MoveFileExA(a,b,MOVEFILE_WRITE_THROUGH))return 0;
  errno=EIO;return -1;
#else
  return link(a,b);
#endif
}
int dml_pack_test_remove(const char *p) {
  if(cleanup_failure) { errno=EACCES; return -1; }
  return fail("remove") ? -1 : remove(p);
}
#ifdef _WIN32
int dml_pack_test_seek(FILE *f,__int64 n,int w) { return fail("seek") ? -1 : seek_file(f,n,w); }
#else
int dml_pack_test_seek(FILE *f,off_t n,int w) { return fail("seek") ? -1 : seek_file(f,n,w); }
#endif
int dml_pack_test_fsync(int fd) { return fail("fsync") ? -1 : sync_file(fd); }
int dml_pack_test_mdb_put(MDB_txn *t,MDB_dbi d,MDB_val *k,MDB_val *v,unsigned flags) {
  return fail("mdb_put") ? MDB_MAP_FULL : mdb_put(t,d,k,v,flags);
}
static void le(uint8_t *p,uint64_t n,size_t count) { for(size_t i=0;i<count;i++) { p[i]=(uint8_t)n; n>>=8; } }
static uint64_t load(const uint8_t *p,size_t n) { uint64_t v=0; for(size_t i=0;i<n;i++) v|=(uint64_t)p[i]<<(8*i); return v; }
static void path(char *p,size_t n,const char *root,const char *name) { int k=snprintf(p,n,"%s/%s",root,name); CHECK(k>0&&(size_t)k<n); }
static void digest_file(const char *p,uint8_t out[32]) {
  FILE *f=fopen(p,"rb"); CHECK(f); uint8_t block[65536]; size_t n; dml_sha256_context hash; dml_sha256_init(&hash);
  while((n=fread(block,1,sizeof(block),f))) dml_sha256_update(&hash,block,n);
  CHECK(!ferror(f)&&fclose(f)==0); dml_sha256_final(&hash,out);
}
static void expected_read(const char *p,dml_cas_pack_info *out) {
  FILE *f=fopen(p,"rb"); CHECK(f); uint8_t b[88]; CHECK(fread(b,1,sizeof(b),f)==sizeof(b)&&fgetc(f)==EOF&&fclose(f)==0);
  memset(out,0,sizeof(*out)); memcpy(out->sha256,b,32); memcpy(out->index_sha256,b+32,32);
  out->size=load(b+64,8); out->index_offset=load(b+72,8); out->records=(uint32_t)load(b+80,4); out->chunks=(uint32_t)load(b+84,4);
}
static void hex(const uint8_t *p,size_t n) { for(size_t i=0;i<n;i++) printf("%02x",p[i]); }
static void result(dml_service_code code,const dml_service_error *error,const dml_cas_pack_info *info) {
  printf("{\"code\":\"%s\",\"cause\":%d,\"cleanup\":%d",dml_service_code_name(code),error->cause,error->cleanup_native_code);
  if(info) { printf(",\"size\":%llu,\"index_offset\":%llu,\"records\":%u,\"chunks\":%u,\"sha256\":\"",(unsigned long long)info->size,(unsigned long long)info->index_offset,info->records,info->chunks); hex(info->sha256,32); printf("\",\"index_sha256\":\""); hex(info->index_sha256,32); printf("\""); }
  puts("}");
}
static void frame(FILE *f,dml_record_type type,dml_buffer *record,dml_object_id *id) {
  OK(dml_object_id_compute(record->data,record->len,id,NULL)); uint8_t b[24]={0}; le(b,type,2); le(b+4,record->len,4); memcpy(b+8,id->bytes,16);
  CHECK(fwrite(b,1,24,f)==24&&fwrite(record->data,1,record->len,f)==record->len); dml_buffer_free(record);
}
static void datum(FILE *f,dml_datum_input input,dml_object_id *id) { dml_buffer b={0}; OK(dml_datum_encode(&input,&b,NULL)); frame(f,DML_REC_DATUM,&b,id); }
static void object(FILE *f,dml_object_input input,dml_object_id *id) { dml_buffer b={0}; OK(dml_object_encode(&input,&b,NULL)); frame(f,input.type,&b,id); }
static void emit(const char *p,size_t count,size_t packed,bool random) {
  CHECK(packed>=48); FILE *f=fopen(p,"wb"); CHECK(f); uint8_t header[16]={'D','M','L','F',1}; le(header+8,count,8); CHECK(fwrite(header,1,16,f)==16);
  uint8_t *data=malloc(packed-40); CHECK(data); uint32_t state=42; dml_object_id id;
  for(size_t row=0;row<count;row++) {
    for(size_t i=0;i<packed-40;i++) { state^=state<<13; state^=state>>17; state^=state<<5; data[i]=random?(uint8_t)state:(uint8_t)('a'+i%3); }
    le(data,row,8); datum(f,(dml_datum_input){.kind=DML_DATUM_BYTES,.value.bytes={data,packed-40}},&id);
  }
  free(data); CHECK(fclose(f)==0);
}
static void graph(const char *p,bool wrong_error) {
  FILE *f=fopen(p,"wb"); CHECK(f); uint8_t header[16]={'D','M','L','F',1}; le(header+8,14,8); CHECK(fwrite(header,1,16,f)==16);
  dml_object_id value,error_value,list,node,error_node,dag,tree,parent,parents[2],id;
  datum(f,(dml_datum_input){.kind=DML_DATUM_I64,.value.i64=1},&value);
  datum(f,(dml_datum_input){.kind=DML_DATUM_ERROR,.value.target=value},&error_value);
  dml_object_id items[2]={value,error_value};
  datum(f,(dml_datum_input){.kind=DML_DATUM_LIST,.value.ids={items,2}},&list);
  datum(f,(dml_datum_input){.kind=DML_DATUM_SET,.value.ids={items,2}},&id);
  dml_datum_map_entry map={value,list};
  datum(f,(dml_datum_input){.kind=DML_DATUM_MAP,.value.map={&map,1}},&id);
  object(f,(dml_object_input){.type=DML_REC_NODE,.value.node={DML_NODE_LITERAL,list}},&node);
  object(f,(dml_object_input){.type=DML_REC_NODE,.value.node={DML_NODE_ERROR,wrong_error?value:error_value}},&error_node);
  dml_dag_binding binding={{(const uint8_t *)"error",5},error_node};
  object(f,(dml_object_input){.type=DML_REC_DAG,.value.dag={node,&binding,1}},&dag);
  dml_tree_entry entry={{(const uint8_t *)"main",4},dag};
  object(f,(dml_object_input){.type=DML_REC_TREE,.value.tree={&entry,1}},&tree);
  object(f,(dml_object_input){.type=DML_REC_COMMIT,.value.commit={tree,{NULL,0}}},&parent);
  object(f,(dml_object_input){.type=DML_REC_COMMIT,.value.commit={tree,{&parent,1}}},&parents[0]);
  object(f,(dml_object_input){.type=DML_REC_COMMIT,.value.commit={tree,{&parents[0],1}}},&parents[1]);
  object(f,(dml_object_input){.type=DML_REC_COMMIT,.value.commit={tree,{parents,2}}},&id);
  object(f,(dml_object_input){.type=DML_REC_NODE,.value.node={DML_NODE_SUBDAG,dag}},&id);
  CHECK(fclose(f)==0);
}
static void operands(void) {
  dml_cas_pack_info info={0},zero_info={0}; dml_service_error error={0}; dml_cas_pack_index *index=NULL;
  CHECK(dml_cas_pack_build(NULL,"never-created",NULL,&info,&error)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(memcmp(&info,&zero_info,sizeof(info))==0);
  CHECK(dml_cas_pack_build("same","same",NULL,&info,&error)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_cas_pack_build("source","output",NULL,NULL,&error)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_cas_pack_validate("missing",NULL,NULL,&error)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_cas_pack_validate("missing",&info,NULL,&error)==DML_SERVICE_INVALID_BOUNDS);
  CHECK(dml_cas_pack_index_open(NULL,&info,NULL,&index,&error)==DML_SERVICE_INVALID_ARGUMENT&&index==NULL);
  CHECK(dml_cas_pack_index_open("missing",&info,NULL,(dml_cas_pack_index **)&info,&error)==DML_SERVICE_INVALID_ARGUMENT);
  uint64_t position=42; bool found=true; dml_cas_pack_entry row={0},saved=row;
  CHECK(dml_cas_pack_index_next(NULL,&position,&row,&found,&error)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(position==42&&found&&memcmp(&row,&saved,sizeof(row))==0);
  dml_cas_pack_index_close(NULL); puts("{\"operands\":10}");
}
static void rows(dml_cas_pack_index *index) {
  uint64_t position=0; bool found=false; dml_cas_pack_entry row={0},previous={0};
  for(;;) {
    dml_cas_pack_entry saved=row; SERVICE(dml_cas_pack_index_next(index,&position,&row,&found,NULL));
    if(!found) { CHECK(memcmp(&row,&saved,sizeof(row))==0); break; }
    if(position>1) CHECK(previous.type<row.type||(previous.type==row.type&&memcmp(previous.id.bytes,row.id.bytes,16)<0));
    previous=row;
  }
  uint64_t saved_position=position+1; position=saved_position; found=true;
  dml_cas_pack_entry saved=row;
  CHECK(dml_cas_pack_index_next(index,&position,&row,&found,NULL)==DML_SERVICE_INVALID_BOUNDS);
  CHECK(position==saved_position&&found&&memcmp(&row,&saved,sizeof(row))==0);
  printf("{\"rows\":%llu}\n",(unsigned long long)(position-1));
}
static void faults(const char *source,const char *pack,const char *tail,const char *expected,const char *root) {
  dml_cas_pack_info info={0}; expected_read(expected,&info); uint8_t before[32],after[32]; digest_file(source,before);
  const char *names[]={"malloc","calloc","realloc","fopen","fread","fwrite","seek","fflush","fsync","fclose","mdb_put"};
  size_t rejected=0,hit=0;
  for(size_t op=0;op<sizeof(names)/sizeof(*names);op++) {
    bool finished=false;
    for(size_t nth=1;nth<10000;nth++) {
      char output[4096]; path(output,sizeof(output),root,"fault.pack"); (void)remove(output);
      dml_cas_pack_info out={0},zero={0}; dml_service_error error={0}; fault_name=names[op]; fault_n=nth; fault_seen=0;
      dml_service_code code=dml_cas_pack_build(source,output,root,&out,&error); bool reached=fault_seen>=nth; fault_name=NULL;
      if(code!=DML_SERVICE_OK) { CHECK(memcmp(&out,&zero,sizeof(out))==0); FILE *f=fopen(output,"rb"); CHECK(f==NULL); rejected++; }
      else CHECK(remove(output)==0);
      if(reached) hit++;
      if(!reached) { CHECK(code==DML_SERVICE_OK); finished=true; break; }
    }
    CHECK(finished);
  }
  for(size_t mode=0;mode<2;mode++) for(size_t op=0;op<sizeof(names)/sizeof(*names);op++) {
    bool finished=false;
    for(size_t nth=1;nth<10000;nth++) {
      dml_service_error error={0}; dml_cas_pack_index *index=NULL; fault_name=names[op]; fault_n=nth; fault_seen=0;
      dml_service_code code=mode?dml_cas_pack_index_open(tail,&info,root,&index,&error):dml_cas_pack_validate(pack,&info,root,&error);
      bool reached=fault_seen>=nth; fault_name=NULL; dml_cas_pack_index_close(index);
      if(code!=DML_SERVICE_OK) { CHECK(index==NULL); rejected++; }
      if(reached) hit++;
      if(!reached) { CHECK(code==DML_SERVICE_OK); finished=true; break; }
    }
    CHECK(finished);
  }
  char cache[4096],cached[4096],name[69]; path(cache,sizeof(cache),root,"fault-cache"); CHECK(make_dir(cache)==0);
  static const char digits[]="0123456789abcdef";
  for(size_t i=0;i<32;i++) { name[2*i]=digits[info.sha256[i]>>4]; name[2*i+1]=digits[info.sha256[i]&15]; }
  memcpy(name+64,".idx",5); path(cached,sizeof(cached),cache,name);
  const char *cache_names[]={"malloc","calloc","fopen","fread","fwrite","seek","fflush","fsync","fclose","mdb_put","rename"};
  for(size_t op=0;op<sizeof(cache_names)/sizeof(*cache_names);op++) {
    bool finished=false;
    for(size_t nth=1;nth<10000;nth++) {
      FILE *f=fopen(cached,"wb"); CHECK(f); CHECK(fwrite("original",1,8,f)==8&&fclose(f)==0);
      dml_service_error error={0}; fault_name=cache_names[op]; fault_n=nth; fault_seen=0;
      dml_service_code code=dml_cas_pack_cache_store(root,cache,tail,&info,root,&error);
      bool reached=fault_seen>=nth; fault_name=NULL;
      if(code!=DML_SERVICE_OK) {
        rejected++;
        char bytes[9]={0}; f=fopen(cached,"rb"); CHECK(f); CHECK(fread(bytes,1,8,f)==8&&fclose(f)==0&&strcmp(bytes,"original")==0);
      }
      if(reached) hit++;
      if(!reached) { CHECK(code==DML_SERVICE_OK); finished=true; break; }
    }
    CHECK(finished);
  }
  char installed[4096]; path(installed,sizeof(installed),root,"install-fault.pack");
  const char *install_names[]={"malloc","fopen","fread","fwrite","seek","fflush","fsync","fclose","install","remove"};
  for(size_t op=0;op<sizeof(install_names)/sizeof(*install_names);op++) {
    bool finished=false;
    for(size_t nth=1;nth<10000;nth++) {
      if(remove(installed))CHECK(errno==ENOENT);
      dml_service_error error={0};fault_name=install_names[op];fault_n=nth;fault_seen=0;
      dml_service_code code=dml_cas_pack_install(pack,installed,&info,root,&error);
      bool reached=fault_seen>=nth;fault_name=NULL;
      FILE *f=fopen(installed,"rb");
      if(f) { CHECK(!fclose(f));digest_file(installed,after);CHECK(!memcmp(after,info.sha256,32)); }
      if(code)rejected++;
      if(reached)hit++;
      if(!reached) { CHECK(code==DML_SERVICE_OK);finished=true;break; }
    }
    CHECK(finished);
  }
  CHECK(!remove(installed));
#ifndef _WIN32
  /* A failed owned-temp unlink is visible evidence, not permission to adopt a
   * two-link saved file on retry. The fixture explicitly cleans its artifacts. */
  dml_service_error unlink_error={0};cleanup_failure=true;
  CHECK(dml_cas_pack_install(pack,installed,&info,root,&unlink_error)==DML_SERVICE_RESOURCE_ERROR);
  cleanup_failure=false;CHECK(unlink_error.cleanup_native_code==EACCES);
  struct stat linked;CHECK(!stat(installed,&linked)&&linked.st_nlink==2);
  CHECK(dml_cas_pack_install(pack,installed,&info,root,NULL)==DML_SERVICE_INTEGRITY_ERROR);
  uint8_t nonce[32];dml_sha256((const uint8_t *)pack,strlen(pack),nonce);
  char temporary[4200],suffix[65];
  for(size_t i=0;i<32;i++){suffix[2*i]=digits[nonce[i]>>4];suffix[2*i+1]=digits[nonce[i]&15];}suffix[64]=0;
  CHECK(snprintf(temporary,sizeof(temporary),"%s.tmp.%s",installed,suffix)>0);
  CHECK(!remove(temporary)&&!remove(installed));
#endif
  char output[4096]; path(output,sizeof(output),root,"cleanup-fault.pack");
  dml_cas_pack_info out={0}; dml_service_error error={0};
  fault_name="fwrite"; fault_n=2; fault_seen=0; cleanup_failure=true;
  CHECK(dml_cas_pack_build(source,output,root,&out,&error)==DML_SERVICE_RESOURCE_ERROR);
  fault_name=NULL; cleanup_failure=false;
  CHECK(error.cause==DML_STORAGE_ERROR&&error.cleanup_native_code==EACCES&&strcmp(error.stage,"cas.pack.io")==0);
  CHECK(remove(output)==0);
  digest_file(source,after); CHECK(memcmp(before,after,32)==0);
  CHECK(hit>0&&rejected>0); printf("{\"fault_hits\":%zu,\"rejected\":%zu}\n",hit,rejected);
}
int main(int argc,char **argv) {
  CHECK(argc>=2); dml_service_error error={0}; dml_cas_pack_info info={0};
  if(strcmp(argv[1],"operands")==0) { CHECK(argc==2); operands(); return 0; }
  if(strcmp(argv[1],"emit")==0) { CHECK(argc==6); emit(argv[2],(size_t)strtoull(argv[3],NULL,10),(size_t)strtoull(argv[4],NULL,10),atoi(argv[5])!=0); return 0; }
  if(strcmp(argv[1],"graph")==0||strcmp(argv[1],"bad-error")==0) { CHECK(argc==3); graph(argv[2],strcmp(argv[1],"bad-error")==0); return 0; }
  if(strcmp(argv[1],"build")==0) { CHECK(argc==5); dml_service_code c=dml_cas_pack_build(argv[2],argv[3],argv[4],&info,&error); result(c,&error,&info); return 0; }
  if(strcmp(argv[1],"install")==0) { CHECK(argc==6);expected_read(argv[4],&info);result(dml_cas_pack_install(argv[2],argv[3],&info,argv[5],&error),&error,NULL);return 0; }
  if(strcmp(argv[1],"validate")==0) { CHECK(argc==5); expected_read(argv[3],&info); result(dml_cas_pack_validate(argv[2],&info,argv[4],&error),&error,NULL); return 0; }
  if(strcmp(argv[1],"index")==0) { CHECK(argc==5); expected_read(argv[3],&info); dml_cas_pack_index *index=NULL; dml_service_code c=dml_cas_pack_index_open(argv[2],&info,argv[4],&index,&error); result(c,&error,NULL); if(index) rows(index); dml_cas_pack_index_close(index); return 0; }
  if(strcmp(argv[1],"cache")==0) {
    CHECK(argc==7); expected_read(argv[4],&info); dml_cas_pack_index *index=NULL; bool found=false;
    const char *override=strcmp(argv[3],"-")==0?NULL:argv[3];
    if(strcmp(argv[2],"store")==0) result(dml_cas_pack_cache_store(argv[5],override,argv[6],&info,argv[5],&error),&error,NULL);
    else { dml_service_code c=dml_cas_pack_cache_open(argv[5],override,&info,argv[5],&index,&found,&error); result(c,&error,NULL); printf("{\"found\":%s}\n",found?"true":"false"); if(index) rows(index); dml_cas_pack_index_close(index); }
    return 0;
  }
  if(strcmp(argv[1],"faults")==0) { CHECK(argc==7); faults(argv[2],argv[3],argv[4],argv[5],argv[6]); return 0; }
  CHECK(false); return 1;
}
