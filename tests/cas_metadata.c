#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lmdb.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <dirent.h>
#include <unistd.h>
#endif
#include "dml/cas.h"
#include "../src/sha256.h"
static size_t allocations, fail_allocation, events, fail_event, environments;
static bool small_map;
static size_t requested_map;
#ifndef _WIN32
static bool remove_fault;
static char leftover[32768];
#endif
int dml_cas_remove(const char *path) {
#ifndef _WIN32
  if(remove_fault&&strstr(path,"/.dml-cas-")&&strlen(path)>=6&&!strcmp(path+strlen(path)-6,"/index")) {
    remove_fault=false; snprintf(leftover,sizeof(leftover),"%s",path); errno=EACCES; return -1;
  }
#endif
  return remove(path);
}
uint64_t dml_cas_test_byte_limit = UINT64_C(1) << 40;
uint64_t dml_cas_test_count_limit = UINT64_C(16777216);
size_t dml_cas_test_list_limit = DML_CAS_RECEIPT_LIST_MAX_SIZE;
void *dml_cas_test_malloc(size_t n) {
  if (++allocations == fail_allocation) return NULL;
  return malloc(n);
}
void *dml_cas_test_realloc(void *p,size_t n) {
  if (++allocations == fail_allocation) return NULL;
  return realloc(p,n);
}
static bool fault(void) { return ++events == fail_event; }
int dml_cas_env_create(MDB_env **e) {
  if(fault())return ENOMEM;
  int code=mdb_env_create(e); if(!code)environments++; return code;
}
int dml_cas_mapsize(MDB_env *e,size_t size) {
  requested_map=size;
  return fault()?EIO:mdb_env_set_mapsize(e,small_map?8192:size);
}
int dml_cas_env_open(MDB_env *e,const char *p,unsigned f,mdb_mode_t m) { return fault()?EIO:mdb_env_open(e,p,f,m); }
void dml_cas_env_close(MDB_env *e) {
  if(!environments)abort();
  environments--; mdb_env_close(e);
}
int dml_cas_begin(MDB_env *e,MDB_txn *p,unsigned f,MDB_txn **t) { return fault()?EIO:mdb_txn_begin(e,p,f,t); }
int dml_cas_dbi(MDB_txn *t,const char *n,unsigned f,MDB_dbi *d) { return fault()?EIO:mdb_dbi_open(t,n,f,d); }
int dml_cas_get(MDB_txn *t,MDB_dbi d,MDB_val *k,MDB_val *v) { return fault()?EIO:mdb_get(t,d,k,v); }
int dml_cas_put(MDB_txn *t,MDB_dbi d,MDB_val *k,MDB_val *v,unsigned f) { return fault()?MDB_MAP_FULL:mdb_put(t,d,k,v,f); }
int dml_cas_commit(MDB_txn *t) {
  if(fault()) { mdb_txn_abort(t); return EIO; }
  return mdb_txn_commit(t);
}
int dml_cas_cursor_open(MDB_txn *t,MDB_dbi d,MDB_cursor **c) { return fault()?EIO:mdb_cursor_open(t,d,c); }
int dml_cas_cursor_get(MDB_cursor *c,MDB_val *k,MDB_val *v,MDB_cursor_op op) { return fault()?EIO:mdb_cursor_get(c,k,v,op); }
static void native_extra(dml_cas_snapshot *,const char *,const char *);
static void gc_faults(dml_cas_snapshot *,const char *,const char *,const dml_capture_result *);
#define CAS_EXTRA_TESTS native_extra
#define CAS_GC_FAULT_TESTS gc_faults
#define main installed_contract
#include "installed_cas.c"
#undef main

static void resource_fault(const char *sweep,size_t index,dml_service_code code,
    const dml_service_error *error) {
  if(getenv("DML_CAS_TRACE_FAULTS")||code!=DML_SERVICE_RESOURCE_ERROR)
    fprintf(stderr,"CAS %s fault #%zu: code=%d cause=%d stage=%s detail=%s\n",
        sweep,index,(int)code,(int)error->cause,error->stage,error->detail);
  CHECK(code==DML_SERVICE_RESOURCE_ERROR);
  if(strstr(sweep,"allocation"))CHECK(allocations>=index&&error->cause==DML_OUT_OF_MEMORY);
}
#include "cas_admin_cases.h"
static void no_scratch(const char *parent) {
#ifndef _WIN32
  DIR *d=opendir(parent); CHECK(d); struct dirent *entry;
  while((entry=readdir(d)))CHECK(strncmp(entry->d_name,".dml-",5));
  CHECK(closedir(d)==0);
#else
  char pattern[32768]; path(pattern,sizeof(pattern),parent,".dml-*");
  WIN32_FIND_DATAA entry; HANDLE h=FindFirstFileA(pattern,&entry); CHECK(h==INVALID_HANDLE_VALUE);
#endif
}
static dml_service_code gc_once(dml_cas_snapshot *snapshot,gc_transport *g,const char *parent,
    const char *token,dml_service_error *error) {
  dml_cas_gc *plan=NULL; dml_buffer out={0};
  dml_service_code code=dml_cas_gc_open(snapshot,parent,32u<<20,&plan,error);
  if(!code)code=token?gc_run(plan,g,token,1,&out,error):dml_cas_gc_inspect(plan,gc_list,gc_fetch,gc_read,g,&out,error);
  dml_buffer_free(&out); dml_cas_gc_close(plan); return code;
}
static void gc_arguments(dml_cas_snapshot *snapshot,const char *parent) {
  dml_service_error error={0}; dml_cas_gc *plan=NULL,*dirty=(dml_cas_gc *)(uintptr_t)1;
  CHECK(dml_cas_gc_open(NULL,parent,32u<<20,&plan,&error)==DML_SERVICE_INVALID_ARGUMENT&&!plan);
  CHECK(dml_cas_gc_open(snapshot,parent,32u<<20,NULL,&error)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_cas_gc_open(snapshot,parent,32u<<20,&dirty,&error)==DML_SERVICE_INVALID_ARGUMENT&&dirty==(dml_cas_gc *)(uintptr_t)1);
  CHECK(dml_cas_gc_open(snapshot,parent,1048575,&plan,&error)==DML_SERVICE_INVALID_BOUNDS&&!plan);
  CHECK(dml_cas_gc_open(snapshot,"",32u<<20,&plan,&error)==DML_SERVICE_INVALID_ARGUMENT&&!plan);
  CHECK(dml_cas_gc_open(snapshot,parent,32u<<20,(dml_cas_gc **)snapshot,&error)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_cas_gc_open(snapshot,parent,32u<<20,&plan,(dml_service_error *)snapshot)==DML_SERVICE_INVALID_ARGUMENT&&!plan);
  union { dml_cas_gc *plan; dml_service_error error; } aliased={0};
  CHECK(dml_cas_gc_open(snapshot,parent,32u<<20,&aliased.plan,&aliased.error)==DML_SERVICE_INVALID_ARGUMENT&&!aliased.plan);
  SERVICE(dml_cas_gc_open(snapshot,parent,32u<<20,&plan,NULL));
  dml_buffer out={0},bad={(uint8_t *)(uintptr_t)1,0}; dml_service_error unchanged={0}; unchanged.code=DML_SERVICE_CANCELLED;
  error=unchanged;
  CHECK(dml_cas_gc_inspect(plan,gc_list,gc_fetch,gc_read,NULL,(dml_buffer *)&error,&error)==DML_SERVICE_INVALID_ARGUMENT&&!memcmp(&error,&unchanged,sizeof(error)));
  CHECK(dml_cas_gc_inspect(plan,gc_list,gc_fetch,gc_read,NULL,&out,(dml_service_error *)plan)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_cas_gc_inspect(plan,gc_list,gc_fetch,gc_read,NULL,(dml_buffer *)plan,&error)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_cas_gc_inspect(NULL,gc_list,gc_fetch,gc_read,NULL,&out,&error)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_cas_gc_inspect(plan,gc_list,gc_fetch,gc_read,NULL,NULL,&error)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_cas_gc_inspect(plan,gc_list,gc_fetch,gc_read,NULL,&bad,&error)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_cas_gc_inspect(plan,NULL,gc_fetch,gc_read,NULL,&out,&error)==DML_SERVICE_INVALID_ARGUMENT);
  error=unchanged;
  CHECK(dml_cas_gc_collect(plan,bytes(HASH),true,1,gc_list,gc_fetch,gc_read,gc_attempt,gc_cas,gc_delete,NULL,(dml_buffer *)&error,&error)==DML_SERVICE_INVALID_ARGUMENT&&!memcmp(&error,&unchanged,sizeof(error)));
  CHECK(dml_cas_gc_collect(plan,bytes(HASH),true,1,gc_list,gc_fetch,gc_read,gc_attempt,gc_cas,gc_delete,NULL,NULL,&error)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_cas_gc_collect(plan,bytes(HASH),true,1,gc_list,gc_fetch,gc_read,gc_attempt,gc_cas,gc_delete,NULL,&bad,&error)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_cas_gc_collect(NULL,bytes(HASH),true,1,gc_list,gc_fetch,gc_read,gc_attempt,gc_cas,gc_delete,NULL,&out,&error)==DML_SERVICE_INVALID_ARGUMENT);
  dml_cas_gc_info info={.removed=1};
  CHECK(dml_cas_gc_get_info(plan,&info,&error)==DML_SERVICE_INVALID_ARGUMENT&&info.removed==1);
  CHECK(dml_cas_gc_get_info(plan,NULL,&error)==DML_SERVICE_INVALID_ARGUMENT);
  info=(dml_cas_gc_info){0}; CHECK(dml_cas_gc_get_info(NULL,&info,&error)==DML_SERVICE_INVALID_ARGUMENT);
  memset(&info,0xa5,sizeof(info)); info.removed=info.removed_bytes=0;
  info.attempted=info.unknown=info.terminal=info.closed=false;
  SERVICE(dml_cas_gc_get_info(plan,&info,&error)); CHECK(!info.removed&&!info.attempted);
  error=unchanged;
  CHECK(dml_cas_gc_get_info(plan,(dml_cas_gc_info *)&error,&error)==DML_SERVICE_INVALID_ARGUMENT&&!memcmp(&error,&unchanged,sizeof(error)));
  CHECK(dml_cas_gc_get_info(plan,&info,(dml_service_error *)plan)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_cas_gc_report(NULL,&out,&error)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_cas_gc_report(plan,NULL,&error)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_cas_gc_report(plan,&bad,&error)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_cas_gc_report(plan,&out,&error)==DML_SERVICE_NOT_FOUND&&!out.data);
  error=unchanged;
  CHECK(dml_cas_gc_report(plan,(dml_buffer *)&error,&error)==DML_SERVICE_INVALID_ARGUMENT&&!memcmp(&error,&unchanged,sizeof(error)));
  CHECK(dml_cas_gc_removed_key(NULL,0,&out,&error)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_cas_gc_removed_key(plan,0,NULL,&error)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_cas_gc_removed_key(plan,0,&bad,&error)==DML_SERVICE_INVALID_ARGUMENT);
  error=unchanged;
  CHECK(dml_cas_gc_removed_key(plan,0,(dml_buffer *)&error,&error)==DML_SERVICE_INVALID_ARGUMENT&&!memcmp(&error,&unchanged,sizeof(error)));
  CHECK(dml_cas_gc_request_validate((dml_bytes){(const uint8_t *)&error,64},true,&error)==DML_SERVICE_INVALID_ARGUMENT&&!memcmp(&error,&unchanged,sizeof(error)));
  CHECK(dml_cas_gc_request_validate(bytes(HASH),false,&error)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_cas_gc_request_validate(bytes("bad"),true,&error)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_cas_gc_finish(plan,true,(dml_service_error *)plan)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_cas_gc_finish(NULL,true,&error)==DML_SERVICE_INVALID_ARGUMENT);
  dml_cas_gc_close(plan); dml_cas_gc_close(NULL);
}
static void gc_faults(dml_cas_snapshot *snapshot,const char *data,const char *parent,const dml_capture_result *capture) {
  gc_arguments(snapshot,parent);
  gc_transport g; gc_setup(&g,snapshot,data,capture); dml_cas_gc *plan=gc_open_plan(&g,snapshot,parent); dml_buffer report={0};
  SERVICE(dml_cas_gc_inspect(plan,gc_list,gc_fetch,gc_read,&g,&report,NULL)); char token[65]; gc_token(&report,token);
  dml_buffer_free(&report); gc_done(&g,plan); no_scratch(parent);
  dml_service_error error={0};
  for(unsigned operation=0;operation<2;operation++) {
    gc_setup(&g,snapshot,data,capture); allocations=0; events=0;
    SERVICE(gc_once(snapshot,&g,parent,operation?token:NULL,&error));
    size_t allocation_total=allocations,event_total=events; CHECK(allocation_total&&event_total&&!environments); dml_buffer_free(&g.metadata); no_scratch(parent);
    for(size_t i=1;i<=allocation_total;i++) {
      gc_setup(&g,snapshot,data,capture); allocations=0; fail_allocation=i;
      resource_fault(operation?"GC collect allocation":"GC inspect allocation",i,
          gc_once(snapshot,&g,parent,operation?token:NULL,&error),&error);
      fail_allocation=0; CHECK(!environments&&!error.cleanup_native_code); dml_buffer_free(&g.metadata); no_scratch(parent);
    }
    for(size_t i=1;i<=event_total;i++) {
      gc_setup(&g,snapshot,data,capture); events=0; fail_event=i;
      resource_fault(operation?"GC collect LMDB":"GC inspect LMDB",i,
          gc_once(snapshot,&g,parent,operation?token:NULL,&error),&error);
      fail_event=0; CHECK(!environments&&!error.cleanup_native_code); dml_buffer_free(&g.metadata); no_scratch(parent);
    }
    printf("CAS GC %s fault sweep: %zu allocations, %zu LMDB operations.\n",operation?"collect":"inspect",allocation_total,event_total);
  }
  gc_setup(&g,snapshot,data,capture); small_map=true;
  CHECK(gc_once(snapshot,&g,parent,NULL,&error)==DML_SERVICE_RESOURCE_ERROR&&error.cause==DML_MAP_FULL);
  small_map=false; CHECK(!environments); dml_buffer_free(&g.metadata); no_scratch(parent);
  gc_setup(&g,snapshot,data,capture); dml_cas_test_byte_limit=1;
  CHECK(gc_once(snapshot,&g,parent,NULL,&error)==DML_SERVICE_INVALID_BOUNDS&&!g.attempts);
  dml_cas_test_byte_limit=UINT64_C(1)<<40; CHECK(!environments); dml_buffer_free(&g.metadata); no_scratch(parent);
  gc_setup(&g,snapshot,data,capture); dml_cas_test_count_limit=2;
  CHECK(gc_once(snapshot,&g,parent,NULL,&error)==DML_SERVICE_INVALID_BOUNDS&&!g.attempts);
  dml_cas_test_count_limit=UINT64_C(16777216); CHECK(!environments); dml_buffer_free(&g.metadata); no_scratch(parent);
  gc_setup(&g,snapshot,data,capture);
  CHECK(gc_once(snapshot,&g,"/this/path/does/not/exist",NULL,&error)==DML_SERVICE_RESOURCE_ERROR&&!g.attempts);
  CHECK(!environments); dml_buffer_free(&g.metadata); no_scratch(parent);
#ifndef _WIN32
  gc_setup(&g,snapshot,data,capture); g.fail_list=true; remove_fault=true;
  CHECK(gc_once(snapshot,&g,parent,NULL,&error)==DML_SERVICE_TRANSPORT_ERROR);
  CHECK(!remove_fault&&error.cleanup_native_code==EACCES&&!strcmp(error.detail,"injected read failure"));
  CHECK(remove(leftover)==0); char *slash=strrchr(leftover,'/'); CHECK(slash); *slash=0; CHECK(rmdir(leftover)==0);
  dml_buffer_free(&g.metadata); no_scratch(parent);
#endif
}
static dml_service_code publication_once(dml_cas_snapshot *snapshot,dml_bytes intent,
    const char *source,const dml_manifest_row *row,const char *data,const char *parent,dml_service_error *error) {
  dml_cas_publication *plan=NULL;
  publisher p={.io={.data=data},.cas_result=true};
  dml_service_code code=dml_cas_publication_open(snapshot,intent,100,parent,32u<<20,&plan,error);
  if(!code)code=dml_cas_publication_prepare(plan,pub_fetch,pub_probe,&p,error);
  if(!code)code=dml_cas_publication_stage(plan,DML_CAS_MANIFEST,row,source,source,pub_available,pub_attempt,pub_put,&p,error);
  if(!code)code=dml_cas_publication_publish(plan,pub_fetch,pub_probe,pub_attempt,pub_cas,&p,101,error);
  dml_cas_publication_close(plan); dml_buffer_free(&p.metadata); return code;
}
static void publication_faults(dml_cas_snapshot *existing,const char *data,const char *parent) {
  dml_cas_pointer pointer={0}; SERVICE(dml_cas_snapshot_pointer(existing,0,&pointer,NULL));
  char root[33],manifest[65],stream[65],source[32768],raw[8192],typed[512];
  hex(pointer.root.bytes,16,root); hex(pointer.manifest_sha256,32,manifest); hex(pointer.stream_sha256,32,stream);
  CHECK(snprintf(source,sizeof(source),"%s/manifests/%s",data,manifest)>0);
  dml_manifest *opened=NULL; dml_manifest_info info={0}; SERVICE(dml_manifest_open(source,pointer.manifest_sha256,&opened,NULL)); SERVICE(dml_manifest_get_info(opened,&info,NULL)); dml_manifest_close(opened);
  pointer_json(typed,sizeof(typed),"head",&info);
  CHECK(snprintf(raw,sizeof(raw),"{\"profile\":\"dml-sync-operation-v1\",\"version\":1,\"action\":\"push\",\"target\":" TARGET ",\"operation_id\":\"fault\",\"updates\":[{\"kind\":\"head\",\"name\":\"fresh\",\"op\":\"put\",\"expected\":null,\"target\":\"%s\"}],\"roots\":[\"%s\"],\"pointers\":[%s],\"stream_sha256\":\"%s\",\"manifest_sha256\":\"%s\",\"local\":null}",root,root,typed,stream,manifest)>0);
  dml_buffer normalized={0}; SERVICE(dml_operation_canonicalize(DML_OPERATION_INTENT,bytes(raw),false,&normalized,NULL));
  dml_cas_snapshot *snapshot=NULL; SERVICE(dml_cas_snapshot_open((dml_bytes){0},(dml_bytes){0},bytes(TARGET),&snapshot,NULL));
  dml_manifest_row row={.size=info.manifest_bytes}; memcpy(row.sha256,info.manifest_sha256,32);
  dml_service_error error={0}; allocations=0; events=0;
  SERVICE(publication_once(snapshot,(dml_bytes){normalized.data,normalized.len},source,&row,data,parent,&error));
  size_t allocation_total=allocations,event_total=events; CHECK(allocation_total&&event_total); no_scratch(parent);
  for(size_t i=1;i<=allocation_total;i++) {
    allocations=0; fail_allocation=i;
    resource_fault("publication allocation",i,
        publication_once(snapshot,(dml_bytes){normalized.data,normalized.len},source,&row,data,parent,&error),&error);
    CHECK(!environments&&!error.cleanup_native_code); no_scratch(parent);
  }
  fail_allocation=0;
  for(size_t i=1;i<=event_total;i++) {
    events=0; fail_event=i;
    resource_fault("publication LMDB",i,
        publication_once(snapshot,(dml_bytes){normalized.data,normalized.len},source,&row,data,parent,&error),&error);
    CHECK(!environments&&!error.cleanup_native_code); no_scratch(parent);
  }
  fail_event=0; small_map=true;
  CHECK(publication_once(snapshot,(dml_bytes){normalized.data,normalized.len},source,&row,data,parent,&error)==DML_SERVICE_RESOURCE_ERROR);
  CHECK(error.cause==DML_MAP_FULL&&!environments); no_scratch(parent); small_map=false;
  union { dml_cas_publication *plan; dml_service_error error; } aliased={0};
  CHECK(dml_cas_publication_open(snapshot,(dml_bytes){normalized.data,normalized.len},100,parent,32u<<20,&aliased.plan,&aliased.error)==DML_SERVICE_INVALID_ARGUMENT); CHECK(!aliased.plan);
  dml_cas_publication *plan=NULL;
  CHECK(dml_cas_publication_open(snapshot,(dml_bytes){normalized.data,normalized.len},100,parent,32u<<20,&plan,(dml_service_error *)snapshot)==DML_SERVICE_INVALID_ARGUMENT); CHECK(!plan);
  CHECK(dml_cas_publication_open(snapshot,(dml_bytes){normalized.data,normalized.len},100,parent,32u<<20,(dml_cas_publication **)snapshot,&error)==DML_SERVICE_INVALID_ARGUMENT);
  SERVICE(dml_cas_publication_open(snapshot,(dml_bytes){normalized.data,normalized.len},100,parent,32u<<20,&plan,NULL));
  dml_service_error unchanged={0}; unchanged.code=DML_SERVICE_CANCELLED; error=unchanged;
  CHECK(dml_cas_publication_inspect(plan,(dml_cas_publication_info *)&error,&error)==DML_SERVICE_INVALID_ARGUMENT); CHECK(!memcmp(&error,&unchanged,sizeof(error)));
  publisher p={.io={.data=data}};
  CHECK(dml_cas_publication_prepare(plan,pub_fetch,NULL,&p,NULL)==DML_SERVICE_INVALID_ARGUMENT); CHECK(!p.io.manifests&&!p.io.pieces&&!p.attempts); no_scratch(parent);
  SERVICE(dml_cas_publication_prepare(plan,pub_fetch,pub_probe,&p,NULL));
  CHECK(dml_cas_publication_publish(plan,pub_fetch,NULL,pub_attempt,pub_cas,&p,101,NULL)==DML_SERVICE_INVALID_ARGUMENT); CHECK(!p.io.manifests&&!p.io.pieces&&!p.attempts); no_scratch(parent);
  CHECK(dml_cas_publication_stage(plan,DML_CAS_MANIFEST,(const dml_manifest_row *)plan,source,source,pub_available,pub_attempt,pub_put,&p,NULL)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_cas_publication_stage(plan,DML_CAS_MANIFEST,(const dml_manifest_row *)&error,source,source,pub_available,pub_attempt,pub_put,&p,&error)==DML_SERVICE_INVALID_ARGUMENT); CHECK(!memcmp(&error,&unchanged,sizeof(error))&&!p.attempts);
  dml_cas_publication_close(plan); dml_cas_snapshot_close(snapshot); dml_buffer_free(&normalized); no_scratch(parent);
  printf("CAS publication fault sweeps: %zu allocations, %zu LMDB operations; alias outputs and cleanup.\n",allocation_total,event_total);
}
static void native_extra(dml_cas_snapshot *s,const char *data,const char *parent) {
  dml_service_error error={0}; transport t={.data=data,.snapshot=s};
  allocations=0; events=0;
  SERVICE(dml_cas_snapshot_validate(s,fetch,probe,&t,parent,32u<<20,&error));
  size_t allocation_total=allocations,event_total=events;
  CHECK(allocation_total&&event_total&&environments==0); no_scratch(parent);
#if defined(_WIN32) || SIZE_MAX <= UINT32_MAX
  CHECK(requested_map==UINT64_C(268435456));
#else
  CHECK(requested_map==UINT64_C(8589934592));
#endif
  for(size_t i=1;i<=allocation_total;i++) {
    allocations=0; fail_allocation=i;
    resource_fault("snapshot allocation",i,
        dml_cas_snapshot_validate(s,fetch,probe,&t,parent,32u<<20,&error),&error);
    CHECK(!environments&&!error.cleanup_native_code); no_scratch(parent);
  }
  fail_allocation=0;
  for(size_t i=1;i<=event_total;i++) {
    events=0; fail_event=i;
    resource_fault("snapshot LMDB",i,
        dml_cas_snapshot_validate(s,fetch,probe,&t,parent,32u<<20,&error),&error);
    CHECK(!environments&&!error.cleanup_native_code); no_scratch(parent);
  }
  fail_event=0; small_map=true;
  CHECK(dml_cas_snapshot_validate(s,fetch,probe,&t,parent,32u<<20,&error)==DML_SERVICE_RESOURCE_ERROR);
  CHECK(error.cause==DML_MAP_FULL&&!environments&&!error.cleanup_native_code); no_scratch(parent);
  small_map=false;
  dml_cas_test_byte_limit=100;
  CHECK(dml_cas_snapshot_validate(s,fetch,probe,&t,parent,32u<<20,&error)==DML_SERVICE_INVALID_BOUNDS);
  CHECK(!environments&&!error.cleanup_native_code); no_scratch(parent);
  dml_cas_test_byte_limit=UINT64_C(1)<<40;
  SERVICE(dml_cas_snapshot_validate(s,fetch,probe,&t,parent,32u<<20,&error));
#ifndef _WIN32
  for(unsigned i=0;i<2;i++) {
    remove_fault=true; t.fail_fetch=i!=0;
    CHECK(dml_cas_snapshot_validate(s,fetch,probe,&t,parent,32u<<20,&error)==
        (i?DML_SERVICE_TRANSPORT_ERROR:DML_SERVICE_RESOURCE_ERROR));
    CHECK(!remove_fault&&error.cleanup_native_code==EACCES&&*error.cleanup_detail);
    if(i)CHECK(!strcmp(error.detail,"injected read failure")); else CHECK(error.cause==DML_STORAGE_ERROR);
    CHECK(remove(leftover)==0); char *slash=strrchr(leftover,'/'); CHECK(slash); *slash=0; CHECK(rmdir(leftover)==0);
    no_scratch(parent);
  }
  t.fail_fetch=false;
#endif
  printf("CAS fault sweeps: %zu allocations, %zu LMDB operations, reduced-map exhaustion.\n",allocation_total,event_total);
  publication_faults(s,data,parent);
}
static void parser_allocations(const char *raw) {
  dml_buffer canonical_input=canonical(raw);
  dml_bytes input={canonical_input.data,canonical_input.len};
  dml_cas_snapshot *s=NULL; dml_service_error error={0};
  allocations=0;
  SERVICE(dml_cas_snapshot_open(input,bytes("\"original\""),bytes(TARGET),&s,&error));
  size_t count=allocations; CHECK(count>0); dml_cas_snapshot_close(s); s=NULL;
  for(size_t i=1;i<=count;i++) {
    allocations=0; fail_allocation=i;
    resource_fault("parser allocation",i,
        dml_cas_snapshot_open(input,bytes("\"original\""),bytes(TARGET),&s,&error),&error);
    CHECK(!s&&error.cause==DML_OUT_OF_MEMORY);
  }
  fail_allocation=0; dml_buffer_free(&canonical_input);
}
static void unicode_receipt(void) {
  char raw[8192];
  snprintf(raw,sizeof(raw),METADATA_PREFIX "\"heads\":{},\"tags\":{},\"receipts\":{\"receipt\":{\"intent\":%s,\"created_at\":1}}}",INTENT);
  const char *old="\"label\":\"x\""; char *position=strstr(raw,old); CHECK(position);
  const char *replacement="\"label\":\"\\u00e9\\ud83d\\ude80\"";
  size_t old_size=strlen(old),new_size=strlen(replacement),tail=strlen(position+old_size)+1;
  memmove(position+new_size,position+old_size,tail); memcpy(position,replacement,new_size);
  dml_buffer input=canonical(raw); dml_cas_snapshot *s=NULL;
  SERVICE(dml_cas_snapshot_open((dml_bytes){input.data,input.len},bytes("\"original\""),
      bytes("{\"backend\":\"plugin\",\"label\":\"\\u00e9\\ud83d\\ude80\"}"),&s,NULL));
  CHECK(dml_cas_snapshot_pointer_count(s)==1); dml_cas_snapshot_close(s); dml_buffer_free(&input);
}
static void target_boundaries(void) {
  size_t value_size=DML_STRUCTURED_TARGET_MAX_SIZE-strlen("{\"label\":\"\"}");
  char value[4097]; memset(value,'x',value_size+1); value[value_size]=0;
  char selector[4352];
  CHECK(snprintf(selector,sizeof(selector),"{\"backend\":\"plugin\",\"label\":\"%s\"}",value)>0);
  dml_cas_snapshot *s=NULL;
  SERVICE(dml_cas_snapshot_open((dml_bytes){0},(dml_bytes){0},bytes(selector),&s,NULL));
  dml_cas_snapshot_close(s); s=NULL;
  value[value_size]='x'; value[value_size+1]=0;
  CHECK(snprintf(selector,sizeof(selector),"{\"backend\":\"plugin\",\"label\":\"%s\"}",value)>0);
  CHECK(dml_cas_snapshot_open((dml_bytes){0},(dml_bytes){0},bytes(selector),&s,NULL)==DML_SERVICE_INVALID_BOUNDS);
  CHECK(!s);
}
int main(void) {
  char base[32768];
#ifdef _WIN32
  char temp[32768]; CHECK(GetTempPathA(sizeof(temp),temp));
  CHECK(snprintf(base,sizeof(base),"%sdml-cas-native-%lu-%lu",temp,(unsigned long)GetCurrentProcessId(),(unsigned long)GetTickCount())>0);
  CHECK(mkdir_private(base)==0);
#else
  const char *tmp=getenv("TMPDIR"); if(!tmp||!*tmp)tmp="/tmp";
  CHECK(snprintf(base,sizeof(base),"%s/dml-cas-native-XXXXXX",tmp)>0); CHECK(mkdtemp(base));
  /* Darwin's /tmp and common TMPDIR parents are aliases. Give no-follow
   * services the physical spelling of this newly created private fixture. */
  char *physical=realpath(base,NULL); CHECK(physical&&strlen(physical)<sizeof(base));
  strcpy(base,physical); free(physical);
#endif
  char work[32768]; path(work,sizeof(work),base,"contract");
  char *argv[]={"cas_metadata",work,NULL}; CHECK(installed_contract(2,argv)==0);
  parser_allocations(EMPTY);
  parser_allocations(METADATA_PREFIX "\"heads\":{\"main\":" POINTER "},\"tags\":{},\"receipts\":{}}");
  parser_allocations(METADATA_PREFIX "\"heads\":{},\"tags\":{},\"receipts\":{\"receipt\":{\"intent\":" INTENT ",\"created_at\":1}}}");
  unicode_receipt(); target_boundaries(); admin_cases();
  dml_service_error error={0},saved; dml_cas_snapshot *s=NULL;
  CHECK(dml_cas_snapshot_open(bytes(EMPTY),bytes("\"a\""),bytes(TARGET),NULL,&error)==DML_SERVICE_INVALID_ARGUMENT);
  saved=error;
  CHECK(dml_cas_snapshot_open((dml_bytes){(uint8_t *)&error,sizeof(error)},bytes("\"a\""),bytes(TARGET),&s,&error)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(!memcmp(&error,&saved,sizeof(error))&&!s);
  union { dml_cas_snapshot *snapshot; dml_service_error error; } shared={0};
  CHECK(dml_cas_snapshot_open(bytes(EMPTY),bytes("\"a\""),bytes(TARGET),&shared.snapshot,&shared.error)==DML_SERVICE_INVALID_ARGUMENT);
  SERVICE(open_raw(EMPTY,&s,NULL));
  dml_buffer occupied={(uint8_t *)(uintptr_t)1,1};
  CHECK(dml_cas_snapshot_metadata(s,&occupied,&error)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(occupied.data==(uint8_t *)(uintptr_t)1&&occupied.len==1);
  dml_cas_pointer pointer={0}; CHECK(dml_cas_snapshot_pointer(s,0,&pointer,&error)==DML_SERVICE_INVALID_BOUNDS);
  CHECK(!memcmp(&pointer,&(dml_cas_pointer){0},sizeof(pointer)));
  dml_cas_snapshot_close(s); dml_cas_snapshot_close(NULL); CHECK(!environments);
  puts("CAS metadata parser allocation, alias/output, Unicode receipt and resource tests passed.");
  return 0;
}
