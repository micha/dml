#include <errno.h>
#ifndef _WIN32
#include <unistd.h>
#endif
#include <lmdb.h>
#define DML_CALLS_NATIVE_TEST
#include "installed_calls.c"
#include "../src/repo_storage.h"

static size_t allocations,fail_allocation,encodes,fail_encode,writes,fail_write,scratch,fail_scratch;
static int write_error;
static bool fail_commit,fail_cleanup;
static MDB_txn *writer;
void *dml_calls_malloc(size_t n) { return ++allocations==fail_allocation?NULL:malloc(n); }
void *dml_calls_calloc(size_t n,size_t m) { return ++allocations==fail_allocation?NULL:calloc(n,m); }
static bool encode_fault(dml_error *e) {
  if (++encodes!=fail_encode) return false;
  if (e) *e=(dml_error){.code=DML_OUT_OF_MEMORY};
  return true;
}
dml_status dml_calls_datum_encode(const dml_datum_input *in,dml_buffer *out,dml_error *e) {
  return encode_fault(e)?DML_OUT_OF_MEMORY:dml_datum_encode(in,out,e);
}
dml_status dml_calls_object_encode(const dml_object_input *in,dml_buffer *out,dml_error *e) {
  return encode_fault(e)?DML_OUT_OF_MEMORY:dml_object_encode(in,out,e);
}
int dml_calls_get(MDB_txn *t,MDB_dbi d,MDB_val *k,MDB_val *v) {
  return ++scratch==fail_scratch ? EIO : mdb_get(t,d,k,v);
}
int dml_calls_put(MDB_txn *t,MDB_dbi d,MDB_val *k,MDB_val *v,unsigned f) {
  if (t==writer) { if (++writes==fail_write) return write_error; }
  else if (++scratch==fail_scratch) return EIO;
  return mdb_put(t,d,k,v,f);
}
int dml_calls_commit(MDB_txn *t) {
  if ((t==writer && fail_commit) || (t!=writer && ++scratch==fail_scratch)) {
    fail_commit=false; mdb_txn_abort(t); return EIO;
  }
  return mdb_txn_commit(t);
}
#ifndef _WIN32
int dml_calls_rmdir(const char *path) {
  int result=rmdir(path);
  if (fail_cleanup) { fail_cleanup=false; errno=EIO; return -1; }
  return result;
}
#endif
static void reset(void) {
  allocations=encodes=writes=scratch=fail_allocation=fail_encode=fail_write=fail_scratch=0;
  writer=NULL; fail_commit=fail_cleanup=false;
}
static size_t entry_count(dml_repo *repo) {
  dml_txn *t=begin(repo,DML_TXN_READ); dml_repo_stats s={0}; OK(dml_txn_stats(t,&s,NULL)); dml_txn_abort(&t); return s.entries;
}
static void rejected(dml_repo *repo,dml_txn **t,dml_calls_recorder *r,size_t before) {
  reset(); CHECK(dml_calls_recorder_finish(r,NULL)!=DML_SERVICE_OK);
  CHECK(dml_txn_commit(t,NULL)==DML_INVALID_STATE && !*t); CHECK(entry_count(repo)==before);
  dml_calls_recorder_free(r);
}
static bool zero_node(const dml_calls_node *n) { dml_calls_node z={0}; return !memcmp(n,&z,sizeof(z)); }
static dml_calls_node load(dml_calls_recorder *r,dml_txn *t,dml_object_id id) {
  dml_calls_node n={0}; SERVICE(dml_calls_load(r,t,&id,&n,NULL)); return n;
}
static void boundary_checks(dml_repo *repo,dml_object_id binding,dml_object_id args,dml_object_id origin,dml_object_id other) {
  size_t before=entry_count(repo); dml_service_error e={0};
  dml_calls_limits reduced=limits; dml_calls_recorder *r=NULL;
  reduced.builtin.profiles=0; CHECK(dml_calls_recorder_new(&reduced,&r,&e)==DML_SERVICE_INVALID_BOUNDS && !r);
  CHECK(dml_calls_recorder_new(&limits,&r,(dml_service_error *)&r)==DML_SERVICE_INVALID_ARGUMENT && !r);
  CHECK(dml_calls_recorder_new(&limits,NULL,&e)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_calls_recorder_new(NULL,&r,&e)==DML_SERVICE_INVALID_ARGUMENT && !r);
  CHECK(dml_calls_recorder_finish(NULL,&e)==DML_SERVICE_INVALID_ARGUMENT);
  fail_allocation=allocations+1; CHECK(dml_calls_recorder_new(&limits,&r,&e)==DML_SERVICE_RESOURCE_ERROR && !r); reset();
  dml_txn *t=begin(repo,DML_TXN_WRITE); r=recorder(); dml_calls_recorder *foreign=recorder();
  dml_calls_node n=load(r,t,args),out={0}; dml_calls_argument pair={B("a"),&n}; dml_object_id id={0};
  CHECK(dml_calls_arguments(foreign,t,&pair,1,&out,&e)==DML_SERVICE_INVALID_ARGUMENT && zero_node(&out));
  CHECK(dml_calls_recorder_finish(foreign,NULL)!=DML_SERVICE_OK); dml_calls_recorder_free(foreign);
  CHECK(dml_txn_commit(&t,NULL)==DML_INVALID_STATE); dml_calls_node_free(&n); dml_calls_recorder_free(r);
  CHECK(entry_count(repo)==before);
  /* Null outputs and null state/operands are ordinary failed operations, not
   * permission to publish partially constructed records. */
  dml_buffer valid_literal={0};
  OK(dml_datum_encode(&(dml_datum_input){.kind=DML_DATUM_I64,.value.i64=555},&valid_literal,NULL));
  for (unsigned mode=0;mode<7;mode++) {
    t=begin(repo,DML_TXN_WRITE); r=recorder(); dml_service_code code;
    if (mode==0) code=dml_calls_literal(r,t,(dml_bytes){valid_literal.data,valid_literal.len},NULL,&e);
    else if (mode==1) code=dml_calls_trace(r,t,NULL,&e);
    else if (mode==2) code=dml_calls_load(NULL,t,&args,&out,&e);
    else if (mode==3) code=dml_calls_load(r,t,NULL,&out,&e);
    else if (mode==4) code=dml_calls_source(r,t,NULL,B("answer"),&out,&e);
    else if (mode==5) code=dml_calls_arguments(r,t,NULL,1,&out,&e);
    else code=dml_calls_dag(r,t,NULL,&id,&e);
    CHECK(code==DML_SERVICE_INVALID_ARGUMENT && zero_node(&out));
    if (mode==2) { dml_calls_recorder_free(r); CHECK(dml_txn_commit(&t,NULL)==DML_INVALID_STATE); }
    else rejected(repo,&t,r,before);
    CHECK(entry_count(repo)==before);
  }
  dml_buffer_free(&valid_literal);
  /* A copied value is not authority: exact packed value and IDs are checked. */
  t=begin(repo,DML_TXN_WRITE); r=recorder(); n=load(r,t,args); n.packed.data[n.packed.len-1]^=1;
  CHECK(dml_calls_dag(r,t,&n,&id,&e)==DML_SERVICE_INVALID_ARGUMENT);
  dml_calls_node_free(&n); rejected(repo,&t,r,before);
  /* Unsafe aliases preserve the live writer and recorder, and dirty outputs
   * stay unchanged on ordinary rejection. */
  t=begin(repo,DML_TXN_WRITE); r=recorder(); n=load(r,t,args);
  CHECK(dml_calls_dag(r,t,&n,&id,(dml_service_error *)&id)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_calls_dag(r,t,&n,&n.dag,&e)==DML_SERVICE_INVALID_ARGUMENT);
  SERVICE(dml_calls_dag(r,t,&n,&id,&e)); CHECK(same(id,args));
  out.scope=99; CHECK(dml_calls_load(r,t,&args,&out,&e)==DML_SERVICE_INVALID_ARGUMENT && out.scope==99);
  out=(dml_calls_node){0}; dml_calls_node_free(&n); rejected(repo,&t,r,before);
  /* NFC-equivalent argument names cannot occupy two slots. */
  t=begin(repo,DML_TXN_WRITE); r=recorder(); n=load(r,t,args);
  dml_calls_argument duplicate[]={{B("\xc3\xa9"),&n},{B("e\xcc\x81"),&n}};
  CHECK(dml_calls_arguments(r,t,duplicate,2,&out,&e)==DML_SERVICE_INVALID_ARGUMENT && zero_node(&out));
  dml_calls_node_free(&n); rejected(repo,&t,r,before);
  /* All native recorder budgets are exercised directly. */
  for (unsigned mode=0;mode<4;mode++) {
    reduced=limits;
    if (mode==0) reduced.builtin.arguments=0;
    if (mode==1) reduced.builtin.positions=0;
    if (mode==2) reduced.builtin.profiles=1;
    if (mode==3) reduced.builtin.visits=1;
    r=NULL; SERVICE(dml_calls_recorder_new(&reduced,&r,NULL)); t=begin(repo,DML_TXN_WRITE);
    dml_service_code code;
    if (mode==0) { n=load(r,t,args); pair.source=&n; code=dml_calls_arguments(r,t,&pair,1,&out,&e); dml_calls_node_free(&n); }
    else if (mode==1) { n=load(r,t,args); code=dml_calls_call(r,t,B("dml://builtin/map/empty"),&binding,&n,&out,&e); dml_calls_node_free(&n); }
    else code=dml_calls_source(r,t,&origin,B("answer"),&out,&e);
    CHECK(code==DML_SERVICE_INVALID_BOUNDS && zero_node(&out)); rejected(repo,&t,r,before);
  }
  /* A terminal or poisoned recorder rejects append independently of txn. */
  for (unsigned mode=0;mode<2;mode++) {
    r=recorder(); if (mode) dml_calls_recorder_poison(r); else SERVICE(dml_calls_recorder_finish(r,NULL));
    t=begin(repo,DML_TXN_WRITE); CHECK(dml_calls_load(r,t,&args,&out,&e)==DML_SERVICE_INVALID_ARGUMENT);
    rejected(repo,&t,r,before);
  }
  /* Exact named origins remain distinguishable even when values are equal. */
  r=recorder(); t=begin(repo,DML_TXN_WRITE); dml_calls_node a={0},b={0};
  SERVICE(dml_calls_source(r,t,&origin,B("answer"),&a,NULL));
  SERVICE(dml_calls_source(r,t,&other,B("other"),&b,NULL)); CHECK(same(a.datum,b.datum) && !same(a.dag,b.dag));
  dml_calls_node_free(&a); dml_calls_node_free(&b); dml_txn_abort(&t); dml_calls_recorder_free(r);
  CHECK(entry_count(repo)==before);
  /* Missing names and mismatched named-source provenance poison the writer. */
  r=recorder(); t=begin(repo,DML_TXN_WRITE);
  CHECK(dml_calls_source(r,t,&origin,B("absent"),&out,&e)==DML_SERVICE_NOT_FOUND); rejected(repo,&t,r,before);
  r=recorder(); t=begin(repo,DML_TXN_WRITE); a=(dml_calls_node){0};
  SERVICE(dml_calls_source(r,t,&origin,B("answer"),&a,NULL));
  dml_buffer wrong_value={0},source_packed={0}; dml_object_id wrong_datum;
  OK(dml_datum_encode(&(dml_datum_input){.kind=DML_DATUM_I64,.value.i64=123},&wrong_value,NULL));
  OK(dml_txn_put_datum(t,wrong_value.data,wrong_value.len,&wrong_datum,NULL)); dml_buffer_free(&wrong_value);
  dml_object_id wrong_node=object(t,(dml_object_input){.type=DML_REC_NODE,.value.node={DML_NODE_LITERAL,wrong_datum}});
  dml_object_view source_view={0}; OK(dml_txn_get_object(t,DML_REC_DAG,&a.dag,&source_packed,NULL));
  OK(dml_object_decode(source_packed.data,source_packed.len,&source_view,NULL)); dml_dag_binding wrong_fields[4];
  for (size_t i=0;i<4;i++) {
    OK(dml_object_view_binding(&source_view,i,&wrong_fields[i],NULL));
    if (wrong_fields[i].name.len==5 && !memcmp(wrong_fields[i].name.data,"value",5)) wrong_fields[i].node=wrong_node;
  }
  dml_object_id wrong_source=object(t,(dml_object_input){.type=DML_REC_DAG,.value.dag={wrong_node,wrong_fields,4}});
  dml_buffer_free(&source_packed); dml_calls_node_free(&a);
  CHECK(dml_calls_load(r,t,&wrong_source,&out,&e)==DML_SERVICE_UNSUPPORTED_PROFILE && zero_node(&out));
  rejected(repo,&t,r,before);
  /* Distinct read-only supported bindings consume reached slots even when no
   * operation has been appended. */
  reduced=limits; reduced.builtin.profiles=1; r=NULL;
  SERVICE(dml_calls_recorder_new(&reduced,&r,NULL)); t=begin(repo,DML_TXN_WRITE);
  SERVICE(dml_calls_supports(r,t,B("dml://builtin/map/empty"),&binding,NULL));
  dml_object_id another={0}; SERVICE(dml_calls_binding_put(t,B("dml://source/builtin/map/get/v1"),&limits,&another,NULL));
  CHECK(dml_calls_supports(r,t,B("dml://builtin/map/get"),&another,&e)==DML_SERVICE_INVALID_BOUNDS);
  rejected(repo,&t,r,before);
  /* Expected capture names are exact, reserved/duplicate slots and reduced
   * captures are rejected; a malformed root is not accepted as a closure. */
  t=begin(repo,DML_TXN_WRITE); dml_calls_capture cap={B("origin"),origin}; dml_object_id closure={0};
  CHECK(dml_calls_closure_put(t,B("urn:test:i"),B("urn:test:m"),&cap,1,&limits,NULL,&e)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_txn_commit(&t,NULL)==DML_INVALID_STATE && entry_count(repo)==before);
  t=begin(repo,DML_TXN_WRITE); dml_calls_capture duplicate_captures[]={cap,cap};
  CHECK(dml_calls_closure_put(t,B("urn:test:i"),B("urn:test:m"),duplicate_captures,2,&limits,&closure,&e)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_txn_commit(&t,NULL)==DML_INVALID_STATE && entry_count(repo)==before);
  t=begin(repo,DML_TXN_WRITE);
  reduced=limits; reduced.captures=0;
  CHECK(dml_calls_closure_put(t,B("urn:test:i"),B("urn:test:m"),&cap,1,&reduced,&closure,&e)==DML_SERVICE_INVALID_BOUNDS);
  CHECK(dml_txn_commit(&t,NULL)==DML_INVALID_STATE && entry_count(repo)==before);
  const dml_bytes bad_names[]={B("role"),B("intent"),B("implementation"),B("bad/name")};
  for (size_t i=0;i<4;i++) {
    cap.name=bad_names[i]; t=begin(repo,DML_TXN_WRITE);
    CHECK(dml_calls_closure_put(t,B("urn:test:i"),B("urn:test:m"),&cap,1,&limits,&closure,&e)==DML_SERVICE_INVALID_ARGUMENT);
    CHECK(dml_txn_commit(&t,NULL)==DML_INVALID_STATE && entry_count(repo)==before);
  }
  cap.name=B("origin"); t=begin(repo,DML_TXN_WRITE);
  SERVICE(dml_calls_closure_put(t,B("urn:test:i"),B("urn:test:m"),&cap,1,&limits,&closure,NULL));
  OK(dml_txn_commit(&t,NULL)); before=entry_count(repo);
  t=begin(repo,DML_TXN_READ); dml_calls_closure inspected={0}; dml_bytes wrong=B("other"),right=B("origin");
  CHECK(dml_calls_closure_inspect(t,&closure,&right,1,&limits,NULL,&e)==DML_SERVICE_INVALID_ARGUMENT);
  inspected.capture_count=1;
  CHECK(dml_calls_closure_inspect(t,&closure,&right,1,&limits,&inspected,&e)==DML_SERVICE_INVALID_ARGUMENT && inspected.capture_count==1 && !inspected.captures);
  inspected=(dml_calls_closure){0}; inspected.intent.len=1;
  CHECK(dml_calls_closure_inspect(t,&closure,&right,1,&limits,&inspected,&e)==DML_SERVICE_INVALID_ARGUMENT && inspected.intent.len==1 && !inspected.intent.data);
  inspected=(dml_calls_closure){0}; dml_bytes duplicate_names[]={right,right};
  CHECK(dml_calls_closure_inspect(t,&closure,duplicate_names,2,&limits,&inspected,&e)==DML_SERVICE_INVALID_ARGUMENT && !inspected.captures);
  CHECK(dml_calls_closure_inspect(t,NULL,&right,1,&limits,&inspected,&e)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_calls_closure_inspect(t,&closure,NULL,1,&limits,&inspected,&e)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_calls_closure_inspect(t,&closure,&wrong,1,&limits,&inspected,&e)==DML_SERVICE_UNSUPPORTED_PROFILE && !inspected.captures);
  SERVICE(dml_calls_closure_inspect(t,&closure,&right,1,&limits,&inspected,NULL)); dml_calls_closure_free(&inspected);
  CHECK(dml_calls_closure_inspect(t,&args,NULL,0,&limits,&inspected,&e)==DML_SERVICE_UNSUPPORTED_PROFILE);
  dml_txn_abort(&t);
  /* Independently damage the role root while retaining valid typed records. */
  t=begin(repo,DML_TXN_WRITE); dml_buffer packed={0}; dml_object_view view={0};
  OK(dml_txn_get_object(t,DML_REC_DAG,&closure,&packed,NULL)); OK(dml_object_decode(packed.data,packed.len,&view,NULL));
  dml_dag_binding fields[4]; for (size_t i=0;i<view.count;i++) OK(dml_object_view_binding(&view,i,&fields[i],NULL));
  dml_object_id malformed=object(t,(dml_object_input){.type=DML_REC_DAG,.value.dag={fields[0].node,fields,view.count}});
  dml_buffer_free(&packed);
  CHECK(dml_calls_closure_inspect(t,&malformed,&right,1,&limits,&inspected,&e)==DML_SERVICE_UNSUPPORTED_PROFILE && !t->poisoned);
  dml_txn_abort(&t); CHECK(entry_count(repo)==before);
  puts("native calls: provenance, ownership, poison, terminal state, aliases, malformed closure, budgets; PASS");
}
static dml_service_code probe(unsigned op,dml_calls_recorder *r,dml_txn *t,dml_object_id binding,
    dml_object_id origin,dml_object_id other,dml_object_id closure,const dml_calls_node *args,
    const dml_calls_node *source,dml_bytes packed,dml_calls_node *out,dml_object_id *id,
    dml_calls_closure *inspected,dml_service_error *e) {
  dml_calls_argument pair={B("novel"),source}; dml_calls_capture cap={B("new-origin"),origin}; dml_bytes name=B("origin");
  switch (op) {
    case 0: return dml_calls_literal(r,t,packed,out,e);
    case 1: return dml_calls_source(r,t,&other,B("other"),out,e);
    case 2: return dml_calls_arguments(r,t,&pair,1,out,e);
    case 3: return dml_calls_call(r,t,B("dml://builtin/map/empty"),&binding,args,out,e);
    case 4: return dml_calls_trace(r,t,id,e);
    case 5: return dml_calls_returned(r,t,source,args,out,e);
    case 6: return dml_calls_binding_put(t,B("urn:test:unknown-source"),&limits,id,e);
    case 7: return dml_calls_closure_put(t,B("urn:test:new-i"),B("urn:test:new-m"),&cap,1,&limits,id,e);
    case 8: return dml_calls_closure_inspect(t,&closure,&name,1,&limits,inspected,e);
    case 9: return dml_calls_load(r,t,&source->dag,out,e);
    case 10: return dml_calls_dag(r,t,source,id,e);
    default: return dml_calls_supports(r,t,B("dml://builtin/map/empty"),&binding,e);
  }
}
static void native_checks(dml_repo *repo,dml_object_id binding,dml_object_id args_id,dml_object_id origin,dml_object_id other) {
  boundary_checks(repo,binding,args_id,origin,other);
  dml_txn *t=begin(repo,DML_TXN_WRITE); dml_object_id closure={0}; dml_calls_capture cap={B("origin"),origin};
  SERVICE(dml_calls_closure_put(t,B("urn:test:i"),B("urn:test:m"),&cap,1,&limits,&closure,NULL)); OK(dml_txn_commit(&t,NULL));
  dml_buffer packed={0}; OK(dml_datum_encode(&(dml_datum_input){.kind=DML_DATUM_I64,.value.i64=991},&packed,NULL));
  size_t before=entry_count(repo),total=0;
  for (unsigned op=0;op<12;op++) {
    size_t counts[4]={0};
    /* mode 0 establishes every actual allocation/codec/write position. */
    for (unsigned mode=0;mode<5;mode++) {
      size_t maximum=mode?counts[mode-1]:1;
      for (size_t fault=1;fault<=maximum;fault++) {
        reset(); t=begin(repo,DML_TXN_WRITE); dml_calls_recorder *r=recorder();
        dml_calls_node args=load(r,t,args_id),source={0},out={0}; dml_object_id id={0};
        SERVICE(dml_calls_source(r,t,&origin,B("answer"),&source,NULL));
        dml_calls_closure inspected={0}; dml_service_error e={0};
        reset(); writer=t->native;
        if (mode==1) fail_allocation=fault;
        if (mode==2) fail_encode=fault;
        if (mode==3) { fail_write=fault; write_error=MDB_MAP_FULL; }
        if (mode==4) fail_scratch=fault;
        dml_service_code code=probe(op,r,t,binding,origin,other,closure,&args,&source,
            (dml_bytes){packed.data,packed.len},&out,&id,&inspected,&e);
        if (!mode) { SERVICE(code); counts[0]=allocations; counts[1]=encodes; counts[2]=writes; counts[3]=scratch; }
        else {
          if (code!=DML_SERVICE_RESOURCE_ERROR) fprintf(stderr,"op=%u mode=%u fault=%zu/%zu code=%s %s\n",op,mode,fault,maximum,dml_service_code_name(code),e.detail);
          CHECK(code==DML_SERVICE_RESOURCE_ERROR && zero_node(&out) && !inspected.captures && !inspected.intent.data);
          CHECK(same(id,(dml_object_id){0}));
          if (op!=8) CHECK(dml_calls_recorder_finish(r,NULL)!=DML_SERVICE_OK || op==6 || op==7);
          if (op!=8) CHECK(t->poisoned); else CHECK(!t->poisoned);
          total++;
        }
        reset(); dml_calls_node_free(&out); dml_calls_closure_free(&inspected);
        dml_calls_node_free(&args); dml_calls_node_free(&source); dml_calls_recorder_free(r);
        if (mode && op!=8) CHECK(dml_txn_commit(&t,NULL)==DML_INVALID_STATE); else dml_txn_abort(&t);
        CHECK(entry_count(repo)==before);
      }
    }
  }
#ifndef _WIN32
  /* Cleanup errors remain secondary when scratch already failed. Inspection
   * leaves a caller writer usable; authoring poisons and rolls back. */
  for (unsigned mode=0;mode<4;mode++) {
    unsigned op=mode==0?2:mode==1?7:8;
    reset(); t=begin(repo,DML_TXN_WRITE); dml_calls_recorder *state=recorder();
    dml_calls_node args=load(state,t,args_id),source={0},result={0}; dml_object_id id={0};
    SERVICE(dml_calls_source(state,t,&origin,B("answer"),&source,NULL));
    dml_calls_closure inspected={0}; dml_service_error error={0};
    reset(); writer=t->native; fail_cleanup=true; if (mode==3) fail_scratch=1;
    CHECK(probe(op,state,t,binding,origin,other,closure,&args,&source,
        (dml_bytes){packed.data,packed.len},&result,&id,&inspected,&error)==DML_SERVICE_RESOURCE_ERROR);
    CHECK(error.cleanup_native_code==EIO && zero_node(&result) && !inspected.captures);
    CHECK((op==8)==!t->poisoned); reset(); dml_txn_abort(&t);
    dml_calls_node_free(&args); dml_calls_node_free(&source); dml_calls_recorder_free(state);
    CHECK(entry_count(repo)==before);
  }
#endif
  /* A real storage error differs from map exhaustion, and commit failure leaves
   * immutable object writes absent just as caller abort does. */
  t=begin(repo,DML_TXN_WRITE); dml_calls_recorder *r=recorder(); dml_calls_node out={0}; dml_service_error e={0};
  reset(); writer=t->native; fail_write=1; write_error=EIO;
  CHECK(dml_calls_literal(r,t,(dml_bytes){packed.data,packed.len},&out,&e)==DML_SERVICE_CORE_ERROR && zero_node(&out));
  rejected(repo,&t,r,before);
  t=begin(repo,DML_TXN_WRITE); r=recorder();
  SERVICE(dml_calls_literal(r,t,(dml_bytes){packed.data,packed.len},&out,NULL)); SERVICE(dml_calls_recorder_finish(r,NULL));
  writer=t->native; fail_commit=true; CHECK(dml_txn_commit(&t,NULL)==DML_STORAGE_ERROR && !t); reset();
  CHECK(entry_count(repo)==before); dml_calls_node_free(&out); dml_calls_recorder_free(r); dml_buffer_free(&packed);
  printf("native calls: allocation/codec/map-full/scratch probes=%zu, storage/commit rollback; PASS\n",total);
}
