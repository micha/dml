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
static size_t allocations,fail_allocation,events,fail_event,environments;
static bool small_map;
uint64_t dml_cas_test_byte_limit=UINT64_C(1)<<40;
uint64_t dml_cas_test_count_limit=UINT64_C(16777216);
size_t dml_cas_test_list_limit=DML_CAS_RECEIPT_LIST_MAX_SIZE;
void *dml_cas_test_malloc(size_t n) { return ++allocations==fail_allocation?NULL:malloc(n); }
void *dml_cas_test_realloc(void *p,size_t n) { return ++allocations==fail_allocation?NULL:realloc(p,n); }
static bool fault(void) { return ++events==fail_event; }
int dml_cas_remove(const char *path) { return remove(path); }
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
static void no_scratch(const char *parent) {
#ifndef _WIN32
  DIR *d=opendir(parent); CHECK(d); struct dirent *entry;
  while((entry=readdir(d)))CHECK(strncmp(entry->d_name,".dml-",5));
  CHECK(closedir(d)==0);
#else
  (void)parent;
#endif
}
static dml_service_code admin_once(dml_cas_snapshot *snapshot,dml_service_error *error) {
  dml_cas_admin_request request={.kind=DML_CAS_ADMIN_PRUNE_OLDER_THAN,.value=101};
  dml_cas_admin *plan=NULL;publisher io={.cas_result=true};
  dml_service_code code=dml_cas_admin_open(snapshot,&request,&plan,error);
  if(!code)code=dml_cas_admin_apply(plan,pub_attempt,pub_cas,&io,error);
  if(!code)code=dml_cas_admin_finish(plan,true,error);
  dml_cas_admin_close(plan);dml_buffer_free(&io.metadata);return code;
}
static void native_extra(dml_cas_snapshot *snapshot,const char *data,const char *parent,dml_repo *repo) {
  dml_service_error error={0};
  for(unsigned deep=0;deep<2;deep++) {
    transport io={.data=data}; allocations=events=0;
    SERVICE(dml_cas_snapshot_validate(snapshot,deep!=0,fetch,&io,parent,32u<<20,&error));
    size_t allocation_total=allocations,event_total=events; CHECK(allocation_total&&event_total&&!environments); no_scratch(parent);
    for(size_t i=1;i<=allocation_total;i++) {
      io=(transport){.data=data}; allocations=0; fail_allocation=i;
      dml_service_code code=dml_cas_snapshot_validate(snapshot,deep!=0,fetch,&io,parent,32u<<20,&error);
      fail_allocation=0;
      if(code!=DML_SERVICE_RESOURCE_ERROR)fprintf(stderr,"packed validate alloc %u/%zu -> %d (%s)\n",deep,i,(int)code,error.detail);
      CHECK(code==DML_SERVICE_RESOURCE_ERROR&&error.cause==DML_OUT_OF_MEMORY&&!environments); no_scratch(parent);
    }
    for(size_t i=1;i<=event_total;i++) {
      io=(transport){.data=data}; events=0; fail_event=i;
      dml_service_code code=dml_cas_snapshot_validate(snapshot,deep!=0,fetch,&io,parent,32u<<20,&error);
      fail_event=0;
      CHECK(code==DML_SERVICE_RESOURCE_ERROR&&!environments); no_scratch(parent);
    }
    printf("Packed %s audit fault sweep: %zu allocations, %zu scratch operations.\n",deep?"deep":"index",allocation_total,event_total);
  }
  allocations=0;SERVICE(admin_once(snapshot,&error));size_t admin_allocations=allocations;CHECK(admin_allocations>0);
  for(size_t i=1;i<=admin_allocations;i++) {
    allocations=0;fail_allocation=i;dml_service_code code=admin_once(snapshot,&error);fail_allocation=0;
    CHECK(code==DML_SERVICE_RESOURCE_ERROR&&error.cause==DML_OUT_OF_MEMORY&&!environments);
  }
  printf("Packed receipt administration fault sweep: %zu allocations.\n",admin_allocations);
  transport io={.data=data}; small_map=true;
  CHECK(dml_cas_snapshot_validate(snapshot,false,fetch,&io,parent,32u<<20,&error)==DML_SERVICE_RESOURCE_ERROR&&error.cause==DML_MAP_FULL);
  small_map=false; CHECK(!environments); no_scratch(parent);
  dml_txn *txn=NULL; OK(dml_txn_begin(repo,DML_TXN_WRITE,&txn,NULL));
  CHECK(dml_cas_source_validate(txn,NULL,0,parent,&error)==DML_SERVICE_CORE_ERROR&&error.cause==DML_INVALID_STATE);
  dml_txn_abort(&txn);
  OK(dml_txn_begin(repo,DML_TXN_READ,&txn,NULL));
  CHECK(dml_cas_source_validate(txn,NULL,1,parent,&error)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_cas_source_validate(txn,NULL,257,parent,&error)==DML_SERVICE_INVALID_BOUNDS);
  SERVICE(dml_cas_source_validate(txn,NULL,0,parent,&error)); dml_txn_abort(&txn);
}
int main(int argc,char **argv) { return installed_contract(argc,argv); }
