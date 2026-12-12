#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#ifndef _WIN32
#include <unistd.h>
#endif
#include <string.h>
#include <dml/author.h>
#include "../src/repo_storage.h"
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"author:%d: %s\n",__LINE__,#x); exit(1); } } while(0)
#define OK(x) CHECK((x)==DML_OK)
#define SERVICE(x) do { dml_service_code c_=(x); if (c_!=DML_SERVICE_OK) fprintf(stderr,"service %s stage=%s detail=%s\n",dml_service_code_name(c_),e.stage,e.detail); CHECK(c_==DML_SERVICE_OK); } while(0)
#define B(s) ((dml_bytes){(const uint8_t *)(s),sizeof(s)-1})
static size_t allocations,fail_allocation,operations,fail_operation,writes,fail_write;
static dml_status write_status;
#ifndef _WIN32
static bool fail_cleanup;
int dml_author_rmdir(const char *path) {
  int result=rmdir(path);
  if (fail_cleanup) { fail_cleanup=false; errno=EIO; return -1; }
  return result;
}
#endif
void *dml_author_malloc(size_t n) { return ++allocations==fail_allocation?NULL:malloc(n); }
void *dml_author_calloc(size_t n,size_t m) { return ++allocations==fail_allocation?NULL:calloc(n,m); }
void *dml_author_realloc(void *p,size_t n) { return ++allocations==fail_allocation?NULL:realloc(p,n); }
static dml_status fault(dml_error *e) {
  if (++operations!=fail_operation) return DML_OK;
  if (e) *e=(dml_error){.code=DML_OUT_OF_MEMORY};
  return DML_OUT_OF_MEMORY;
}
dml_status dml_author_datum_encode(const dml_datum_input *in,dml_buffer *out,dml_error *e) { return fault(e)==DML_OK?dml_datum_encode(in,out,e):DML_OUT_OF_MEMORY; }
dml_status dml_author_object_encode(const dml_object_input *in,dml_buffer *out,dml_error *e) { return fault(e)==DML_OK?dml_object_encode(in,out,e):DML_OUT_OF_MEMORY; }
static dml_status write_fault(dml_error *e) {
  if (++writes==fail_write) {
    if (e) *e=(dml_error){.code=write_status,.native_code=write_status==DML_MAP_FULL?MDB_MAP_FULL:EIO};
    return write_status;
  }
  return fault(e);
}
dml_status dml_author_put_datum(dml_txn *t,const uint8_t *b,size_t n,dml_object_id *out,dml_error *e) { dml_status s=write_fault(e); return s==DML_OK?dml_txn_put_datum(t,b,n,out,e):s; }
dml_status dml_author_put_object(dml_txn *t,dml_record_type k,const uint8_t *b,size_t n,dml_object_id *out,dml_error *e) { dml_status s=write_fault(e); return s==DML_OK?dml_txn_put_object(t,k,b,n,out,e):s; }
static bool same(dml_object_id a,dml_object_id b) { return !memcmp(&a,&b,sizeof(a)); }
static dml_author_plan *make_plan(void) {
  size_t list[]={0,1,2}, map[]={0,3}, set[]={1,4}, root[]={3,5,6};
  dml_author_value v[]={
    {.kind=DML_AUTHOR_SCALAR,.value.scalar={.kind=DML_DATUM_STRING,.value.bytes=B("key")}},
    {.kind=DML_AUTHOR_SCALAR,.value.scalar={.kind=DML_DATUM_I64,.value.i64=42}},
    {.kind=DML_AUTHOR_SCALAR,.value.scalar={.kind=DML_DATUM_I64,.value.i64=42}},
    {.kind=DML_AUTHOR_LIST,.value.children={list,3}},
    {.kind=DML_AUTHOR_MAP,.value.children={map,2}},
    {.kind=DML_AUTHOR_SET,.value.children={set,2}},
    {.kind=DML_AUTHOR_ERROR,.value.error={B("builtins.ValueError"),B("bad"),B("trace"),DML_AUTHOR_ABSENT,DML_AUTHOR_ABSENT}},
    {.kind=DML_AUTHOR_LIST,.value.children={root,3}}
  };
  dml_author_plan *p=NULL; dml_service_error e={0}; SERVICE(dml_author_plan_create(v,8,7,&p,&e)); return p;
}
static dml_object_id node(dml_txn *t,unsigned kind,dml_object_id target) {
  dml_object_input in={.type=DML_REC_NODE,.value.node={kind,target}}; dml_buffer packed={0}; dml_object_id id;
  OK(dml_object_encode(&in,&packed,NULL)); OK(dml_txn_put_object(t,DML_REC_NODE,packed.data,packed.len,&id,NULL)); dml_buffer_free(&packed); return id;
}
static void pure_checks(void) {
  dml_service_error e={0}; dml_author_plan *p=make_plan();
  CHECK(same(*dml_author_plan_value_id(p,1),*dml_author_plan_value_id(p,2)));
  const dml_profile_datum_graph *g=dml_author_plan_datums(p);
  for (size_t i=0;i<g->count;i++) for (size_t j=i+1;j<g->count;j++) CHECK(!same(g->items[i].id,g->items[j].id));
  CHECK(!dml_author_plan_value_id(p,8)); CHECK(!dml_author_plan_value_packed(NULL,0).data);
  dml_author_error_result r={0}; SERVICE(dml_author_error_inspect(g,dml_author_plan_value_id(p,6),&r,&e));
  CHECK(r.canonical && r.type.len==19 && !memcmp(r.type.data,"builtins.ValueError",19) && r.message.len==3 && !r.has_cause);
  dml_author_error_result_free(&r);
  dml_profile_datum_graph broken={0};
  CHECK(dml_author_error_inspect(&broken,dml_author_plan_value_id(p,6),&r,&e)==DML_SERVICE_INTEGRITY_ERROR && !r.canonical && !r.type.data);
  dml_bytes error_bytes=dml_author_plan_value_packed(p,6); dml_datum_view view; dml_object_id payload_id;
  OK(dml_datum_decode(error_bytes.data,error_bytes.len,&view,NULL)); OK(dml_datum_view_id(&view,0,&payload_id,NULL));
  dml_profile_datum minimal[2]={{.id=*dml_author_plan_value_id(p,6),.packed={(uint8_t *)error_bytes.data,error_bytes.len}}};
  for (size_t i=0;i<g->count;i++) if (same(g->items[i].id,payload_id)) minimal[1]=g->items[i];
  broken=(dml_profile_datum_graph){minimal,2};
  CHECK(dml_author_error_inspect(&broken,dml_author_plan_value_id(p,6),&r,&e)==DML_SERVICE_INTEGRITY_ERROR && !r.type.data);
  uint8_t *damaged=malloc(error_bytes.len); CHECK(damaged); memcpy(damaged,error_bytes.data,error_bytes.len); damaged[error_bytes.len-1]^=1;
  minimal[0].packed=(dml_buffer){damaged,error_bytes.len};
  CHECK(dml_author_error_inspect(&broken,dml_author_plan_value_id(p,6),&r,&e)==DML_SERVICE_INTEGRITY_ERROR && !r.type.data); free(damaged);
  CHECK(dml_author_error_inspect(g,dml_author_plan_value_id(p,6),&r,(dml_service_error *)&r)==DML_SERVICE_INVALID_ARGUMENT && !r.type.data);
  CHECK(dml_author_error_inspect(g,dml_author_plan_value_id(p,6),(dml_author_error_result *)g->items,&e)==DML_SERVICE_INVALID_ARGUMENT);
  dml_profile_datum oversized_rows[16]={{0}},original_rows[16]; memcpy(original_rows,oversized_rows,sizeof(oversized_rows));
  broken=(dml_profile_datum_graph){oversized_rows,SIZE_MAX};
  CHECK(dml_author_error_inspect(&broken,dml_author_plan_value_id(p,6),&r,(dml_service_error *)&oversized_rows[1])==DML_SERVICE_INVALID_ARGUMENT && !memcmp(oversized_rows,original_rows,sizeof(oversized_rows)));
  dml_author_plan_free(p);
  dml_author_value scalar={.kind=DML_AUTHOR_SCALAR,.value.scalar={.kind=DML_DATUM_I64,.value.i64=42}};
  size_t repeat[]={0,0}; dml_author_value v[]={scalar,{.kind=DML_AUTHOR_SET,.value.children={repeat,2}}};
  p=NULL; CHECK(dml_author_plan_create(v,2,1,&p,&e)==DML_SERVICE_INVALID_ARGUMENT && !p);
  v[1].kind=DML_AUTHOR_MAP; size_t duplicates[]={0,0,0,0}; v[1].value.children.items=duplicates; v[1].value.children.count=4;
  CHECK(dml_author_plan_create(v,2,1,&p,&e)==DML_SERVICE_INVALID_ARGUMENT && !p);
  v[1].value.children.count=3; CHECK(dml_author_plan_create(v,2,1,&p,&e)==DML_SERVICE_INVALID_ARGUMENT && !p);
  size_t alias_children[64]={0},child_original[64]; memcpy(child_original,alias_children,sizeof(alias_children));
  v[1].value.children.items=alias_children;
  CHECK(dml_author_plan_create(v,2,1,&p,(dml_service_error *)&alias_children[1])==DML_SERVICE_INVALID_ARGUMENT && !p && !memcmp(alias_children,child_original,sizeof(alias_children)));
  size_t self[]={0}; v[0]=(dml_author_value){.kind=DML_AUTHOR_LIST,.value.children={self,1}};
  CHECK(dml_author_plan_create(v,1,0,&p,&e)==DML_SERVICE_INVALID_ARGUMENT && !p);
  v[0]=scalar; CHECK(dml_author_plan_create(v,2,0,&p,&e)==DML_SERVICE_INVALID_ARGUMENT && !p);
  CHECK(dml_author_plan_create(&scalar,1,0,&p,(dml_service_error *)&scalar)==DML_SERVICE_INVALID_ARGUMENT && !p);
  CHECK(dml_author_plan_create(&scalar,SIZE_MAX,0,&p,NULL)==DML_SERVICE_INVALID_BOUNDS && !p);
  dml_author_value aliases[6]={scalar},original[6]; memcpy(original,aliases,sizeof(aliases));
  CHECK(dml_author_plan_create(aliases,DML_AUTHOR_MAX_VALUES+1u,0,&p,(dml_service_error *)&aliases[1])==DML_SERVICE_INVALID_ARGUMENT && !p && !memcmp(aliases,original,sizeof(aliases)));
  CHECK(dml_author_plan_create(&scalar,SIZE_MAX,0,&p,(dml_service_error *)&p)==DML_SERVICE_INVALID_ARGUMENT && !p);
  CHECK(dml_author_plan_create(&scalar,SIZE_MAX,0,&p,(dml_service_error *)&scalar)==DML_SERVICE_INVALID_ARGUMENT && !p);
  /* Native schema inspection distinguishes canonical Error from generic ERROR. */
  v[0]=scalar; v[1]=(dml_author_value){.kind=DML_AUTHOR_RAW_ERROR,.value.raw_error=0};
  SERVICE(dml_author_plan_create(v,2,1,&p,&e)); SERVICE(dml_author_error_inspect(dml_author_plan_datums(p),dml_author_plan_root(p),&r,&e)); CHECK(!r.canonical); dml_author_plan_free(p); p=NULL;
  /* Forward references and shared acyclic Error chains survive. */
  dml_author_value chain[]={
    {.kind=DML_AUTHOR_ERROR,.value.error={B("outer"),B("message"),B(""),1,1}},
    {.kind=DML_AUTHOR_ERROR,.value.error={B("inner"),B("message"),B(""),DML_AUTHOR_ABSENT,DML_AUTHOR_ABSENT}}
  };
  SERVICE(dml_author_plan_create(chain,2,0,&p,&e)); SERVICE(dml_author_error_inspect(dml_author_plan_datums(p),dml_author_plan_root(p),&r,&e));
  CHECK(r.canonical && r.has_cause && r.has_context && same(r.cause,r.context)); dml_author_error_result_free(&r);
  /* Every native result allocation/encode call has a failure probe. */
  allocations=operations=0; dml_author_plan *copy=make_plan(); size_t na=allocations,no=operations; dml_author_plan_free(copy);
  for (unsigned mode=0;mode<2;mode++) for (size_t i=1;i<=(mode?no:na);i++) {
    allocations=operations=0; fail_allocation=mode?0:i; fail_operation=mode?i:0;
    size_t list[]={0,1,2},map[]={0,3},set[]={1,4},root[]={3,5,6};
    dml_author_value all[]={
      {.kind=DML_AUTHOR_SCALAR,.value.scalar={.kind=DML_DATUM_STRING,.value.bytes=B("key")}},scalar,scalar,
      {.kind=DML_AUTHOR_LIST,.value.children={list,3}}, {.kind=DML_AUTHOR_MAP,.value.children={map,2}},
      {.kind=DML_AUTHOR_SET,.value.children={set,2}},
      {.kind=DML_AUTHOR_ERROR,.value.error={B("builtins.ValueError"),B("bad"),B("trace"),DML_AUTHOR_ABSENT,DML_AUTHOR_ABSENT}},
      {.kind=DML_AUTHOR_LIST,.value.children={root,3}}
    };
    copy=NULL; dml_service_code code=dml_author_plan_create(all,8,7,&copy,&e);
    if (code!=DML_SERVICE_RESOURCE_ERROR || copy) fprintf(stderr,"pure fault mode=%u slot=%zu/%zu code=%s\n",mode,i,mode?no:na,dml_service_code_name(code));
    CHECK(code==DML_SERVICE_RESOURCE_ERROR && !copy);
  }
  fail_allocation=fail_operation=0;
  allocations=operations=0; SERVICE(dml_author_error_inspect(dml_author_plan_datums(p),dml_author_plan_root(p),&r,&e)); na=allocations; dml_author_error_result_free(&r);
  for (size_t i=1;i<=na;i++) { allocations=0; fail_allocation=i; CHECK(dml_author_error_inspect(dml_author_plan_datums(p),dml_author_plan_root(p),&r,&e)==DML_SERVICE_RESOURCE_ERROR && !r.canonical && !r.type.data && !r.message.data); }
  fail_allocation=0; dml_author_plan_free(p);
}
static void writer_checks(dml_repo *repo) {
  dml_service_error e={0}; dml_author_plan *p=make_plan(); dml_txn *t=NULL;
  dml_object_id id={{0}},sentinel={{0}};
  OK(dml_txn_begin(repo,DML_TXN_READ,&t,NULL)); CHECK(dml_author_plan_write(t,p,&id,&e)==DML_SERVICE_INVALID_ARGUMENT && !t->poisoned); dml_txn_abort(&t);
  /* Publish no baseline: each failure iteration must leave zero datum rows. */
  for (unsigned query=0;query<2;query++) {
    OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)); allocations=operations=writes=0;
    dml_author_profile_result r={0}; id=(dml_object_id){{0}}; SERVICE(dml_author_plan_write(t,p,&id,&e));
    dml_object_id source=node(t,DML_NODE_LITERAL,*dml_author_plan_value_id(p,1));
    /* Source fixture calls do not use subject hooks. */
    if (query) {
      dml_object_id list_id={{0}}; size_t members[]={0}; dml_author_value values[]={
        {.kind=DML_AUTHOR_ID,.value.id=*dml_author_plan_value_id(p,1)},
        {.kind=DML_AUTHOR_LIST,.value.children={members,1}}
      }; dml_author_plan *list=NULL; SERVICE(dml_author_plan_create(values,2,1,&list,&e)); SERVICE(dml_author_plan_write(t,list,&list_id,&e));
      SERVICE(dml_author_profile_build(t,DML_PROFILE_LIST,DML_NODE_LITERAL,&list_id,&source,1,&r,&e)); dml_author_plan_free(list);
    }
    size_t na=allocations,no=operations,nw=writes; dml_txn_abort(&t);
    for (unsigned mode=0;mode<4;mode++) for (size_t i=1;i<=(mode>=2?nw:mode?no:na);i++) {
      OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)); allocations=operations=writes=0;
      fail_allocation=mode==0?i:0; fail_operation=mode==1?i:0; fail_write=mode>=2?i:0;
      write_status=mode==2?DML_MAP_FULL:DML_STORAGE_ERROR;
      id=sentinel; r=(dml_author_profile_result){0}; dml_service_code code=dml_author_plan_write(t,p,&id,&e);
      if (query && code==DML_SERVICE_OK) {
        source=node(t,DML_NODE_LITERAL,*dml_author_plan_value_id(p,1));
        dml_object_id list_id={{0}}; size_t members[]={0}; dml_author_value values[]={
          {.kind=DML_AUTHOR_ID,.value.id=*dml_author_plan_value_id(p,1)},
          {.kind=DML_AUTHOR_LIST,.value.children={members,1}}
        }; dml_author_plan *list=NULL; code=dml_author_plan_create(values,2,1,&list,&e);
        if (code==DML_SERVICE_OK) code=dml_author_plan_write(t,list,&list_id,&e);
        if (code==DML_SERVICE_OK) code=dml_author_profile_build(t,DML_PROFILE_LIST,DML_NODE_LITERAL,&list_id,&source,1,&r,&e);
        dml_author_plan_free(list);
        /* A pure preparation failure itself does not poison: abort it. */
        if (code!=DML_SERVICE_OK && !t->poisoned) { dml_txn_abort(&t); }
      }
      dml_service_code expected=mode==3?DML_SERVICE_CORE_ERROR:DML_SERVICE_RESOURCE_ERROR;
      if (code!=expected || memcmp(&r,&(dml_author_profile_result){0},sizeof(r))) fprintf(stderr,"writer fault q=%u mode=%u slot=%zu/%zu code=%s stage=%s\n",query,mode,i,mode>=2?nw:mode?no:na,dml_service_code_name(code),e.stage);
      CHECK(code==expected && !memcmp(&r,&(dml_author_profile_result){0},sizeof(r)));
      if (mode>=2) CHECK(e.cause==write_status && e.native_code==(mode==2?MDB_MAP_FULL:EIO));
      if (t) { CHECK(t->poisoned); fail_allocation=fail_operation=fail_write=0; CHECK(dml_txn_commit(&t,NULL)==DML_INVALID_STATE && !t); }
      fail_allocation=fail_operation=fail_write=0;
      OK(dml_txn_begin(repo,DML_TXN_READ,&t,NULL)); dml_buffer b={0}; CHECK(dml_txn_get_datum(t,dml_author_plan_root(p),&b,NULL)==DML_NOT_FOUND && !b.data); dml_txn_abort(&t);
    }
  }
  /* Oversized arguments still honor error/output alias precedence. */
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)); dml_author_profile_result aliased={0};
  CHECK(dml_author_profile_build(t,DML_PROFILE_LIST,DML_NODE_LITERAL,dml_author_plan_root(p),NULL,SIZE_MAX,&aliased,(dml_service_error *)&aliased)==DML_SERVICE_INVALID_ARGUMENT && t->poisoned && !memcmp(&aliased,&(dml_author_profile_result){0},sizeof(aliased))); dml_txn_abort(&t);
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)); dml_object_id source_aliases[32]={{0}},source_original[32]; memcpy(source_original,source_aliases,sizeof(source_aliases));
  CHECK(dml_author_profile_build(t,DML_PROFILE_LIST,DML_NODE_LITERAL,dml_author_plan_root(p),source_aliases,DML_AUTHOR_MAX_MEMBERS+1u,&aliased,(dml_service_error *)&source_aliases[1])==DML_SERVICE_INVALID_ARGUMENT && t->poisoned && !memcmp(source_aliases,source_original,sizeof(source_aliases))); dml_txn_abort(&t);
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)); id=sentinel; id.bytes[0]=1;
  CHECK(dml_author_plan_write(t,p,&id,&e)==DML_SERVICE_INVALID_ARGUMENT && id.bytes[0]==1 && t->poisoned); dml_txn_abort(&t);
  /* Output alias rejection cannot overwrite owned plan data. */
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL));
  CHECK(dml_author_plan_write(t,p,(dml_object_id *)dml_author_plan_root(p),&e)==DML_SERVICE_INVALID_ARGUMENT && t->poisoned); dml_txn_abort(&t);
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)); id=(dml_object_id){{0}}; SERVICE(dml_author_plan_write(t,p,&id,&e)); OK(dml_txn_commit(&t,NULL));
#ifndef _WIN32
  dml_author_value retained={.kind=DML_AUTHOR_ID,.value.id=*dml_author_plan_root(p)};
  dml_author_plan *cleanup_plan=NULL; SERVICE(dml_author_plan_create(&retained,1,0,&cleanup_plan,&e));
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)); id=sentinel; fail_cleanup=true;
  CHECK(dml_author_plan_write(t,cleanup_plan,&id,&e)==DML_SERVICE_RESOURCE_ERROR && t->poisoned && same(id,sentinel));
  CHECK(e.cause==DML_STORAGE_ERROR && e.native_code==EIO && e.cleanup_native_code==EIO && strstr(e.cleanup_detail,"directory"));
  dml_txn_abort(&t); dml_author_plan_free(cleanup_plan);
#endif
  /* Missing external IDs and Error schema mismatches poison before publication. */
  dml_author_value ref={.kind=DML_AUTHOR_ID}; dml_author_plan *q=NULL; SERVICE(dml_author_plan_create(&ref,1,0,&q,&e));
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)); id=sentinel;
#ifndef _WIN32
  fail_cleanup=true;
#endif
  CHECK(dml_author_plan_write(t,q,&id,&e)==DML_SERVICE_NOT_FOUND && t->poisoned && same(id,sentinel));
#ifndef _WIN32
  CHECK(e.cause==DML_NOT_FOUND && e.cleanup_native_code==EIO && strstr(e.cleanup_detail,"directory"));
#endif
  dml_txn_abort(&t); dml_author_plan_free(q);
  dml_author_value chain[]={
    {.kind=DML_AUTHOR_ID,.value.id=*dml_author_plan_value_id(p,1)},
    {.kind=DML_AUTHOR_ERROR,.value.error={B("type"),B("message"),B(""),0,DML_AUTHOR_ABSENT}}
  }; q=NULL; SERVICE(dml_author_plan_create(chain,2,1,&q,&e));
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)); id=(dml_object_id){{0}}; CHECK(dml_author_plan_write(t,q,&id,&e)==DML_SERVICE_INVALID_ARGUMENT && t->poisoned); dml_txn_abort(&t); dml_author_plan_free(q);
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)); dml_object_id source=node(t,DML_NODE_LITERAL,*dml_author_plan_value_id(p,0)); dml_author_profile_result r={0};
  CHECK(dml_author_profile_build(t,DML_PROFILE_LIST,DML_NODE_LITERAL,dml_author_plan_value_id(p,3),&source,1,&r,&e)==DML_SERVICE_UNSUPPORTED_PROFILE && t->poisoned && !memcmp(&r,&(dml_author_profile_result){0},sizeof(r))); dml_txn_abort(&t);
  dml_author_plan_free(p);
}
int main(int argc,char **argv) {
  CHECK(argc==2); pure_checks();
  dml_repo *repo=NULL; dml_repo_options options={.map_size=16u*1024u*1024u,.create=true};
  OK(dml_repo_open(argv[1],&options,&repo,NULL)); writer_checks(repo); OK(dml_repo_close(&repo,NULL));
  puts("native author: plans, exact profiles, schema, allocation/write rollback passed"); return 0;
}
