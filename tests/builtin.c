#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#ifndef _WIN32
#include <unistd.h>
#endif
#include <lmdb.h>
#define DML_BUILTIN_NATIVE_TEST
#include "installed_builtin.c"
#include "../src/repo_storage.h"
#include "../src/repo_internal.h"

static size_t allocations,fail_allocation,encodes,fail_encode,scratch,fail_scratch,writes,fail_write;
static MDB_txn *writer;
static int write_error;
static bool fail_cleanup;
void *dml_builtin_malloc(size_t n) { return ++allocations==fail_allocation?NULL:malloc(n); }
void *dml_builtin_calloc(size_t n,size_t m) { return ++allocations==fail_allocation?NULL:calloc(n,m); }
static bool encode_fault(dml_error *e) {
  if (++encodes!=fail_encode) return false;
  if (e) *e=(dml_error){.code=DML_OUT_OF_MEMORY};
  return true;
}
dml_status dml_builtin_datum_encode(const dml_datum_input *in,dml_buffer *out,dml_error *e) {
  return encode_fault(e)?DML_OUT_OF_MEMORY:dml_datum_encode(in,out,e);
}
dml_status dml_builtin_object_encode(const dml_object_input *in,dml_buffer *out,dml_error *e) {
  return encode_fault(e)?DML_OUT_OF_MEMORY:dml_object_encode(in,out,e);
}
int dml_builtin_get(MDB_txn *t,MDB_dbi d,MDB_val *k,MDB_val *v) {
  return ++scratch==fail_scratch?EIO:mdb_get(t,d,k,v);
}
int dml_builtin_put(MDB_txn *t,MDB_dbi d,MDB_val *k,MDB_val *v,unsigned f) {
  if (t==writer) { if (++writes==fail_write) return write_error; }
  else if (++scratch==fail_scratch) return EIO;
  return mdb_put(t,d,k,v,f);
}
int dml_builtin_commit(MDB_txn *t) {
  if (++scratch==fail_scratch) { mdb_txn_abort(t); return EIO; }
  return mdb_txn_commit(t);
}
#ifndef _WIN32
int dml_builtin_rmdir(const char *p) {
  int result=rmdir(p);
  if (fail_cleanup) { fail_cleanup=false; errno=EIO; return -1; }
  return result;
}
#endif
static void reset(void) {
  allocations=encodes=scratch=writes=0;
  fail_allocation=fail_encode=fail_scratch=fail_write=0; writer=NULL;
}
static bool zero_value(const dml_builtin_value *v) { dml_builtin_value z={0}; return !memcmp(v,&z,sizeof(z)); }
static bool zero_graph(const dml_builtin_graph *g) { dml_builtin_graph z={0}; return !memcmp(g,&z,sizeof(z)); }
static size_t entries(dml_repo *repo) {
  dml_txn *t=NULL; dml_repo_stats s={0}; OK(dml_txn_begin(repo,DML_TXN_READ,&t,NULL));
  OK(dml_txn_stats(t,&s,NULL)); dml_txn_abort(&t); return s.entries;
}
static void expect_inspect(dml_txn *t,dml_object_id dag,dml_builtin_limits l,
    dml_service_code expected,const char *stage) {
  dml_builtin_graph g={0}; dml_service_error e={0};
  dml_service_code code=dml_builtin_inspect(t,&dag,&l,NULL,0,&g,&e);
  if (code!=expected || strcmp(e.stage,stage)) fprintf(stderr,"inspect expected %s/%s actual %s/%s %s\n",dml_service_code_name(expected),stage,dml_service_code_name(code),e.stage,e.detail);
  CHECK(code==expected && !strcmp(e.stage,stage) && zero_graph(&g));
}
static void native_checks(dml_repo *repo,dml_object_id returned,const dml_object_id *bindings,
    value no_args,value get_args,value insert_args,dml_object_id failed) {
  (void)get_args; (void)insert_args;
  dml_txn *t=NULL; dml_service_error e={0}; dml_builtin_graph g={0}; dml_builtin_value v={0};
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL));
  value key=literal(t,datum(t,(dml_datum_input){.kind=DML_DATUM_STRING,.value.bytes=B("novel")}));
  value val=literal(t,datum(t,(dml_datum_input){.kind=DML_DATUM_I64,.value.i64=19}));
  value empty_map=literal(t,datum(t,(dml_datum_input){.kind=DML_DATUM_MAP}));
  dml_bytes names[]={B("key"),B("map"),B("value")}; value sources[]={key,empty_map,val};
  value novel_args=arguments(t,names,sources,3);
  /* Wrong MAP key shape and wrong LIST shape remain profile failures. */
  dml_datum_map_entry bad_pair={val.datum,val.datum};
  value bad_map=literal(t,datum(t,(dml_datum_input){.kind=DML_DATUM_MAP,.value.map={&bad_pair,1}}));
  value bad_sources[]={key,bad_map}; value bad_args=arguments(t,names,bad_sources,2);
  value missing_sources[]={key,empty_map}; value missing_args=arguments(t,names,missing_sources,2);
  value duplicate_map=literal(t,datum(t,(dml_datum_input){.kind=DML_DATUM_MAP,
      .value.map={&(dml_datum_map_entry){key.datum,empty_map.datum},1}}));
  value duplicate_sources[]={key,duplicate_map,val}; value duplicate_args=arguments(t,names,duplicate_sources,3);
  value negative=literal(t,datum(t,(dml_datum_input){.kind=DML_DATUM_I64,.value.i64=-1}));
  value list=literal(t,datum(t,(dml_datum_input){.kind=DML_DATUM_LIST,.value.ids={&val.datum,1}}));
  dml_bytes list_names[]={B("index"),B("list")}; value list_sources[]={negative,list};
  value negative_args=arguments(t,list_names,list_sources,2);
  value wrong_list_sources[]={negative,empty_map}; value wrong_list_args=arguments(t,list_names,wrong_list_sources,2);
  /* A value-consistent, wrong-root profile and an unknown role are strict failures. */
  dml_dag_binding fields[]={{B("value"),val.node}};
  dml_object_id wrong_root=profile(t,B("builtin-literal-v1"),fields,1,NULL);
  dml_object_id unknown=profile(t,B("user-role"),fields,1,&val.node);
  OK(dml_txn_commit(&t,NULL));
  OK(dml_txn_begin(repo,DML_TXN_READ,&t,NULL));
  dml_builtin_limits l=limits; l.profiles=1; expect_inspect(t,returned,l,DML_SERVICE_INVALID_BOUNDS,"builtin.profiles");
  l=limits; l.arguments=2; expect_inspect(t,novel_args.dag,l,DML_SERVICE_INVALID_BOUNDS,"builtin.arguments.limit");
  l=limits; l.positions=0; expect_inspect(t,returned,l,DML_SERVICE_INVALID_BOUNDS,"builtin.positions");
  l=limits; l.visits=1; expect_inspect(t,returned,l,DML_SERVICE_INVALID_BOUNDS,"builtin.visits");
  expect_inspect(t,failed,limits,DML_SERVICE_UNSUPPORTED_PROFILE,"builtin.computation");
  expect_inspect(t,wrong_root,limits,DML_SERVICE_UNSUPPORTED_PROFILE,"builtin.profile");
  expect_inspect(t,unknown,limits,DML_SERVICE_UNSUPPORTED_PROFILE,"builtin.profile");
  /* Prior IDs are union-counted, never charged twice; caller outputs stay empty. */
  dml_object_id prior[]={novel_args.dag,novel_args.dag};
  SERVICE(dml_builtin_inspect(t,&novel_args.dag,&limits,prior,2,&g,&e));
  size_t reached=g.reached_count; dml_builtin_graph_free(&g);
  SERVICE(dml_builtin_inspect(t,&novel_args.dag,&limits,NULL,0,&g,&e)); CHECK(g.reached_count==reached); dml_builtin_graph_free(&g);
  CHECK(dml_builtin_inspect(NULL,&returned,&limits,NULL,0,&g,&e)==DML_SERVICE_INVALID_ARGUMENT && zero_graph(&g));
  CHECK(dml_builtin_inspect(t,NULL,&limits,NULL,0,&g,&e)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_builtin_inspect(t,&returned,NULL,NULL,0,&g,&e)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_builtin_inspect(t,&returned,&limits,NULL,0,NULL,&e)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_builtin_inspect(t,&returned,&limits,NULL,0,&g,(dml_service_error *)&g)==DML_SERVICE_INVALID_ARGUMENT && zero_graph(&g));
  CHECK(dml_builtin_inspect(t,&returned,&limits,NULL,0,(dml_builtin_graph *)&returned,&e)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_builtin_inspect(t,&returned,&limits,NULL,0,(dml_builtin_graph *)t,&e)==DML_SERVICE_INVALID_ARGUMENT);
  dml_object_id original=returned;
  CHECK(dml_builtin_inspect(t,&returned,&limits,NULL,SIZE_MAX,&g,(dml_service_error *)&returned)==DML_SERVICE_INVALID_ARGUMENT && same(original,returned));
  g.profile_count=1; CHECK(dml_builtin_inspect(t,&returned,&limits,NULL,0,&g,&e)==DML_SERVICE_INVALID_ARGUMENT && g.profile_count==1); g=(dml_builtin_graph){0};
  CHECK(dml_builtin_recompute(t,&returned,&limits,&v,&e)==DML_SERVICE_INVALID_ARGUMENT && zero_value(&v));
  /* Exhaust every copied-result allocation for a mixed graph. */
  reset(); SERVICE(dml_builtin_inspect(t,&returned,&limits,NULL,0,&g,&e));
  size_t na=allocations; dml_builtin_graph_free(&g);
  for (size_t i=1;i<=na;i++) {
    reset(); fail_allocation=i;
    CHECK(dml_builtin_inspect(t,&returned,&limits,NULL,0,&g,&e)==DML_SERVICE_RESOURCE_ERROR && zero_graph(&g));
  }
  reset(); SERVICE(dml_builtin_inspect(t,&no_args.dag,&limits,NULL,0,&g,&e)); size_t ns=scratch; dml_builtin_graph_free(&g);
  for (size_t i=1;i<=ns;i++) {
    reset(); fail_scratch=i;
    dml_service_code code=dml_builtin_inspect(t,&no_args.dag,&limits,NULL,0,&g,&e);
    if (code!=DML_SERVICE_RESOURCE_ERROR) fprintf(stderr,"scratch fault %zu/%zu: %s %s %s\n",i,ns,dml_service_code_name(code),e.stage,e.detail);
    CHECK(code==DML_SERVICE_RESOURCE_ERROR && zero_graph(&g));
  }
  reset(); dml_txn_abort(&t);
  const dml_bytes insert=B("dml://builtin/map/insert"),get=B("dml://builtin/map/get"),list_get=B("dml://builtin/list/get");
  /* Domain computation errors are not structural corruption. Each failed writer rolls back. */
  struct { dml_bytes func; dml_object_id bound,args; dml_service_code code; const char *stage; } cases[]={
    {get,bindings[2],bad_args.dag,DML_SERVICE_UNSUPPORTED_PROFILE,"builtin.profile"},
    {get,bindings[2],missing_args.dag,DML_SERVICE_NOT_FOUND,"builtin.computation"},
    {insert,bindings[1],duplicate_args.dag,DML_SERVICE_CONFLICT,"builtin.computation"},
    {list_get,bindings[3],negative_args.dag,DML_SERVICE_INVALID_BOUNDS,"builtin.computation"},
    {list_get,bindings[3],wrong_list_args.dag,DML_SERVICE_UNSUPPORTED_PROFILE,"builtin.profile"}
  };
  size_t before=entries(repo);
  for (size_t i=0;i<sizeof(cases)/sizeof(*cases);i++) {
    OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL));
    CHECK(dml_builtin_evaluate(t,cases[i].func,&cases[i].bound,&cases[i].args,&limits,&v,&e)==cases[i].code && zero_value(&v));
    CHECK(!strcmp(e.stage,cases[i].stage)); CHECK(dml_txn_commit(&t,NULL)==DML_INVALID_STATE && !t); CHECK(entries(repo)==before);
  }
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)); l=limits; l.map_entries=0;
  CHECK(dml_builtin_evaluate(t,insert,&bindings[1],&novel_args.dag,&l,&v,&e)==DML_SERVICE_INVALID_BOUNDS && !strcmp(e.stage,"builtin.map") && zero_value(&v));
  CHECK(dml_txn_commit(&t,NULL)==DML_INVALID_STATE);
  /* Null, dirty and aliased mutation outputs never become partially visible. */
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL));
  CHECK(dml_builtin_evaluate(NULL,insert,&bindings[1],&novel_args.dag,&limits,&v,&e)==DML_SERVICE_INVALID_ARGUMENT && zero_value(&v));
  CHECK(dml_builtin_evaluate(t,insert,&bindings[1],&novel_args.dag,&limits,&v,(dml_service_error *)&v)==DML_SERVICE_INVALID_ARGUMENT && zero_value(&v));
  CHECK(dml_builtin_evaluate(t,insert,&bindings[1],&novel_args.dag,&limits,(dml_builtin_value *)&novel_args.dag,&e)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_builtin_evaluate(t,insert,&bindings[1],&novel_args.dag,&limits,NULL,&e)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_builtin_recompute(t,&returned,&limits,&v,(dml_service_error *)&v)==DML_SERVICE_INVALID_ARGUMENT && zero_value(&v));
  CHECK(dml_builtin_recompute(t,&returned,&limits,(dml_builtin_value *)&returned,&e)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_builtin_recompute(t,&returned,&limits,NULL,&e)==DML_SERVICE_INVALID_ARGUMENT);
  v.node_kind=1;
  CHECK(dml_builtin_evaluate(t,insert,&bindings[1],&novel_args.dag,&limits,&v,&e)==DML_SERVICE_INVALID_ARGUMENT && v.node_kind==1);
  CHECK(dml_builtin_recompute(t,&returned,&limits,&v,&e)==DML_SERVICE_INVALID_ARGUMENT && v.node_kind==1);
  v=(dml_builtin_value){0}; CHECK(dml_txn_commit(&t,NULL)==DML_INVALID_STATE && entries(repo)==before);
  /* Every evaluation and recomputation allocation/codec failure poisons writer.
   * Novel MAP evaluation exercises real first/second LMDB publication writes. */
  size_t total_probes=0;
  for (unsigned query=0;query<2;query++) {
    OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)); reset(); writer=t->native;
    SERVICE(query?dml_builtin_recompute(t,&returned,&limits,&v,&e):dml_builtin_evaluate(t,insert,&bindings[1],&novel_args.dag,&limits,&v,&e));
    na=allocations; size_t ne=encodes,nw=writes; dml_builtin_value_free(&v); writer=NULL; dml_txn_abort(&t);
    CHECK(query || nw==2);
    for (unsigned mode=0;mode<4;mode++) {
      size_t n=mode==0?na:mode==1?ne:nw;
      for (size_t i=1;i<=n;i++) {
        OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)); reset(); writer=t->native;
        if (mode==0) fail_allocation=i;
        if (mode==1) fail_encode=i;
        if (mode>=2) { fail_write=i; write_error=mode==2?MDB_MAP_FULL:EIO; }
        dml_service_code code=query?dml_builtin_recompute(t,&returned,&limits,&v,&e):dml_builtin_evaluate(t,insert,&bindings[1],&novel_args.dag,&limits,&v,&e);
        dml_service_code expected=mode==3?DML_SERVICE_CORE_ERROR:DML_SERVICE_RESOURCE_ERROR;
        if (code!=expected) fprintf(stderr,"fault query=%u mode=%u %zu/%zu: %s %s %s\n",query,mode,i,n,dml_service_code_name(code),e.stage,e.detail);
        CHECK(code==expected && zero_value(&v)); reset();
        CHECK(dml_txn_commit(&t,NULL)==DML_INVALID_STATE && !t); CHECK(entries(repo)==before); total_probes++;
      }
    }
  }
#ifndef _WIN32
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)); reset(); fail_cleanup=true;
  CHECK(dml_builtin_evaluate(t,insert,&bindings[1],&novel_args.dag,&limits,&v,&e)==DML_SERVICE_RESOURCE_ERROR && zero_value(&v));
  CHECK(e.cleanup_native_code==EIO && !strcmp(e.stage,"builtin.cleanup")); CHECK(dml_txn_commit(&t,NULL)==DML_INVALID_STATE);
  OK(dml_txn_begin(repo,DML_TXN_READ,&t,NULL)); reset(); fail_allocation=5; fail_cleanup=true;
  CHECK(dml_builtin_inspect(t,&returned,&limits,NULL,0,&g,&e)==DML_SERVICE_RESOURCE_ERROR && zero_graph(&g));
  CHECK(e.cause==DML_OUT_OF_MEMORY && e.cleanup_native_code==EIO); reset(); dml_txn_abort(&t);
#endif
  /* Remove and damage required datum records, including an ERROR dependency. */
  OK(dml_txn_begin(repo,DML_TXN_READ,&t,NULL));
  dml_object_id failed_node; dml_buffer failed_packed={0}; dml_object_view failed_view;
  OK(dml_txn_lookup_node(t,&failed,B("value"),&failed_node,NULL));
  OK(dml_txn_get_object(t,DML_REC_NODE,&failed_node,&failed_packed,NULL));
  OK(dml_object_decode(failed_packed.data,failed_packed.len,&failed_view,NULL));
  dml_object_id targets[]={val.datum,failed_view.reference};
  dml_buffer_free(&failed_packed); dml_txn_abort(&t);
  for (unsigned mode=0;mode<4;mode++) {
    size_t target=mode/2; bool damaged=(mode%2)!=0;
    OK(dml_txn_begin(repo,DML_TXN_READ,&t,NULL)); dml_buffer original={0};
    OK(dml_txn_get_datum(t,&targets[target],&original,NULL)); dml_txn_abort(&t);
    char hex[33],key_text[48]; OK(dml_object_id_format(&targets[target],hex,NULL));
    int len=snprintf(key_text,sizeof(key_text),"objects/datums/%s",hex); MDB_val k={(size_t)len,key_text},bad={1,"x"};
    OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL));
    if (!damaged) OK(dml_txn_delete_scanned_object(t,DML_REC_DATUM,&targets[target],NULL));
    else CHECK(mdb_put(t->native,t->repo->dbi,&k,&bad,0)==0);
    OK(dml_txn_commit(&t,NULL)); OK(dml_txn_begin(repo,DML_TXN_READ,&t,NULL));
    dml_object_id root=target?failed:novel_args.dag;
    CHECK(dml_builtin_inspect(t,&root,&limits,NULL,0,&g,&e)==DML_SERVICE_INTEGRITY_ERROR && zero_graph(&g));
    dml_txn_abort(&t); OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL));
    dml_service_code code=target?dml_builtin_recompute(t,&failed,&limits,&v,&e):
      dml_builtin_evaluate(t,insert,&bindings[1],&novel_args.dag,&limits,&v,&e);
    CHECK(code==DML_SERVICE_INTEGRITY_ERROR && zero_value(&v));
    CHECK(dml_txn_commit(&t,NULL)==DML_INVALID_STATE && !t);
    OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL));
    if (damaged) CHECK(mdb_del(t->native,t->repo->dbi,&k,NULL)==0);
    dml_object_id restored; OK(dml_txn_put_datum(t,original.data,original.len,&restored,NULL));
    CHECK(same(restored,targets[target])); OK(dml_txn_commit(&t,NULL)); dml_buffer_free(&original);
  }
  printf("native builtin: allocation/scratch/write probes=%zu/%zu/%zu; budgets=5; PASS\n",na,ns,total_probes);
}
