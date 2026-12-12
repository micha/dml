/* Public installed consumer. Application execution holds no LMDB transaction. */
#include <dml/calls.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr,"installed_calls:%d: %s\n",__LINE__,#c); exit(1); } } while (0)
#define OK(c) CHECK((c)==DML_OK)
#define SERVICE(c) do { dml_service_code code_=(c); if (code_!=DML_SERVICE_OK) { fprintf(stderr,"service %s at %d\n",dml_service_code_name(code_),__LINE__); exit(1); } } while (0)
#define B(s) ((dml_bytes){(const uint8_t *)(s),sizeof(s)-1})
static const dml_calls_limits limits=DML_CALLS_LIMITS_DEFAULT;
static bool same(dml_object_id a,dml_object_id b) { return !memcmp(&a,&b,sizeof(a)); }
static bool bytes(dml_buffer a,dml_bytes b) { return a.len==b.len && (!a.len || !memcmp(a.data,b.data,a.len)); }
static dml_calls_recorder *recorder(void) {
  dml_calls_recorder *r=NULL; SERVICE(dml_calls_recorder_new(&limits,&r,NULL)); return r;
}
static dml_txn *begin(dml_repo *repo,dml_txn_mode mode) {
  dml_txn *t=NULL; OK(dml_txn_begin(repo,mode,&t,NULL)); return t;
}
static dml_calls_node literal(dml_repo *repo,dml_calls_recorder *r,int64_t value) {
  dml_buffer packed={0}; dml_calls_node out={0};
  OK(dml_datum_encode(&(dml_datum_input){.kind=DML_DATUM_I64,.value.i64=value},&packed,NULL));
  dml_txn *t=begin(repo,DML_TXN_WRITE);
  SERVICE(dml_calls_literal(r,t,(dml_bytes){packed.data,packed.len},&out,NULL));
  OK(dml_txn_commit(&t,NULL)); dml_buffer_free(&packed); return out;
}
static dml_object_id object(dml_txn *t,dml_object_input input) {
  dml_buffer b={0}; dml_object_id id;
  OK(dml_object_encode(&input,&b,NULL)); OK(dml_txn_put_object(t,input.type,b.data,b.len,&id,NULL));
  dml_buffer_free(&b); return id;
}
static dml_object_id ordinary(dml_txn *t,const dml_calls_node *n,const char *name) {
  dml_object_id node=object(t,(dml_object_input){.type=DML_REC_NODE,.value.node={DML_NODE_LITERAL,n->datum}});
  dml_dag_binding binding={{(const uint8_t *)name,strlen(name)},node};
  return object(t,(dml_object_input){.type=DML_REC_DAG,.value.dag={node,&binding,1}});
}
#ifdef DML_CALLS_NATIVE_TEST
static void native_checks(dml_repo *,dml_object_id,dml_object_id,dml_object_id,dml_object_id);
#endif
int main(int argc,char **argv) {
  CHECK(argc==2); dml_repo *repo=NULL;
  OK(dml_repo_open(argv[1],&(dml_repo_options){.create=true},&repo,NULL));
  dml_calls_recorder *r=recorder();
  dml_calls_node seven=literal(repo,r,7);
  /* Ordinary trusted application code runs after the preceding writer closed. */
  dml_datum_view value={0}; OK(dml_datum_decode(seven.packed.data,seven.packed.len,&value,NULL));
  CHECK(value.kind==DML_DATUM_I64 && value.payload_len==8 && value.payload[0]==7);
  int64_t computed=(int64_t)value.payload[0]*2;
  dml_calls_node fourteen=literal(repo,r,computed);
  dml_txn *t=begin(repo,DML_TXN_WRITE);
  dml_object_id origin=ordinary(t,&seven,"answer"),other_origin=ordinary(t,&seven,"other");
  CHECK(!same(origin,other_origin));
  dml_object_id binding={0};
  SERVICE(dml_calls_binding_put(t,B("dml://source/builtin/map/empty/v1"),&limits,&binding,NULL));
  OK(dml_txn_commit(&t,NULL));
  t=begin(repo,DML_TXN_READ);
  SERVICE(dml_calls_supports(r,t,B("dml://builtin/map/empty"),&binding,NULL)); dml_txn_abort(&t);
  dml_calls_node selected={0}; t=begin(repo,DML_TXN_WRITE);
  SERVICE(dml_calls_source(r,t,&origin,B("answer"),&selected,NULL)); OK(dml_txn_commit(&t,NULL));
  CHECK(same(selected.datum,seven.datum) && !same(selected.dag,seven.dag));
  dml_calls_node inputs={0},empty_args={0};
  dml_calls_argument entries[]={{B("z"),&seven},{B("a"),&selected}};
  t=begin(repo,DML_TXN_WRITE); SERVICE(dml_calls_arguments(r,t,entries,2,&inputs,NULL)); OK(dml_txn_commit(&t,NULL));
  t=begin(repo,DML_TXN_WRITE); SERVICE(dml_calls_arguments(r,t,NULL,0,&empty_args,NULL)); OK(dml_txn_commit(&t,NULL));
  dml_calls_node first={0},second={0};
  t=begin(repo,DML_TXN_WRITE);
  SERVICE(dml_calls_call(r,t,B("dml://builtin/map/empty"),&binding,&empty_args,&first,NULL));
  OK(dml_txn_commit(&t,NULL));
  t=begin(repo,DML_TXN_WRITE);
  SERVICE(dml_calls_call(r,t,B("dml://builtin/map/empty"),&binding,&empty_args,&second,NULL));
  OK(dml_txn_commit(&t,NULL)); CHECK(same(first.dag,second.dag));
  dml_object_id trace={0}; t=begin(repo,DML_TXN_WRITE);
  SERVICE(dml_calls_trace(r,t,&trace,NULL)); OK(dml_txn_commit(&t,NULL));
  dml_calls_node returned={0}; t=begin(repo,DML_TXN_WRITE);
  SERVICE(dml_calls_returned(r,t,&fourteen,&inputs,&returned,NULL)); OK(dml_txn_commit(&t,NULL));
  dml_calls_capture captures[]={{B("result"),returned.dag},{B("origin"),origin}};
  dml_object_id closure={0}; t=begin(repo,DML_TXN_WRITE);
  SERVICE(dml_calls_closure_put(t,B("urn:dml:test:intent"),B("urn:dml:test:implementation"),captures,2,&limits,&closure,NULL));
  OK(dml_txn_commit(&t,NULL));
  dml_bytes names[]={B("result"),B("origin")}; dml_calls_closure inspected={0};
  t=begin(repo,DML_TXN_READ);
  SERVICE(dml_calls_closure_inspect(t,&closure,names,2,&limits,&inspected,NULL));
  dml_builtin_graph g={0};
  SERVICE(dml_builtin_inspect(t,&returned.dag,&limits.builtin,NULL,0,&g,NULL));
  const dml_builtin_profile *ret=&g.profiles[0];
  CHECK(ret->role==DML_BUILTIN_RETURN && same(ret->returned,fourteen.dag) && same(ret->inputs,inputs.dag) && same(ret->trace,trace));
  bool checked_trace=false,checked_args=false,checked_source=false;
  for (size_t i=0;i<g.profile_count;i++) {
    dml_builtin_profile *p=&g.profiles[i];
    if (same(p->dag,trace)) {
      CHECK(p->position_count==2 && same(p->positions[0],first.dag) && same(p->positions[1],first.dag)); checked_trace=true;
    }
    if (same(p->dag,inputs.dag)) {
      CHECK(p->entry_count==2 && bytes(p->entries[0].key,B("a")) && same(p->entries[0].source,selected.dag));
      CHECK(bytes(p->entries[1].key,B("z")) && same(p->entries[1].source,seven.dag)); checked_args=true;
    }
    if (same(p->dag,selected.dag)) { CHECK(same(p->source_dag,origin) && bytes(p->name,B("answer"))); checked_source=true; }
  }
  CHECK(checked_trace && checked_args && checked_source); dml_builtin_graph_free(&g);
  dml_object_id exact={0}; SERVICE(dml_calls_dag(r,t,&returned,&exact,NULL)); CHECK(same(exact,returned.dag));
  dml_txn_abort(&t); SERVICE(dml_calls_recorder_finish(r,NULL));
  dml_calls_recorder *fresh=recorder(); dml_calls_node loaded={0}; t=begin(repo,DML_TXN_READ);
  SERVICE(dml_calls_load(fresh,t,&returned.dag,&loaded,NULL)); dml_txn_abort(&t);
  CHECK(same(loaded.dag,returned.dag) && loaded.scope!=returned.scope && same(loaded.datum,fourteen.datum));
  SERVICE(dml_calls_recorder_finish(fresh,NULL)); dml_calls_recorder_free(fresh);
#ifdef DML_CALLS_NATIVE_TEST
  native_checks(repo,binding,empty_args.dag,origin,other_origin);
#endif
  dml_calls_recorder_free(r); OK(dml_repo_close(&repo,NULL));
  CHECK(bytes(inspected.intent,B("urn:dml:test:intent")) && bytes(inspected.implementation,B("urn:dml:test:implementation")));
  CHECK(inspected.capture_count==2 && bytes(inspected.captures[0].name,B("origin")) && same(inspected.captures[0].dag,origin));
  CHECK(bytes(inspected.captures[1].name,B("result")) && same(inspected.captures[1].dag,returned.dag));
  OK(dml_datum_decode(loaded.packed.data,loaded.packed.len,&value,NULL)); CHECK(value.payload[0]==14);
  dml_calls_closure_free(&inspected); dml_calls_node_free(&seven); dml_calls_node_free(&fourteen);
  dml_calls_node_free(&selected); dml_calls_node_free(&inputs); dml_calls_node_free(&empty_args);
  dml_calls_node_free(&first); dml_calls_node_free(&second); dml_calls_node_free(&returned); dml_calls_node_free(&loaded);
  puts("installed calls: exact sources/arguments/positions/return/captures; detached short writers; PASS"); return 0;
}
