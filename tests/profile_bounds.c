#define main installed_profile_main
#include "installed_profile.c"
#undef main
int main(int argc, char **argv) {
  CHECK(argc == 2); dml_repo *repo=NULL; dml_txn *tx=NULL;
  OK(dml_repo_open(argv[1], &(dml_repo_options){.create=true,.map_size=64u*1024u*1024u}, &repo,NULL));
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&tx,NULL));
  dml_object_id value=data(tx,(dml_datum_input){.kind=DML_DATUM_NULL}), root=node(tx,DML_NODE_LITERAL,value);
#ifdef DML_PROFILE_TEST_PROVENANCE
  dml_object_id levels[41]; levels[0] = value;
  for(unsigned i=1;i<=40;i++) {
    levels[i] = data(tx,(dml_datum_input){.kind=DML_DATUM_LIST,.value.ids={&value,1}});
    dml_dag_binding edge={B("member.0"),root};
    root=node(tx,DML_NODE_SUBDAG,operation(tx,DML_PROFILE_LIST,node(tx,DML_NODE_LITERAL,levels[i]),&edge,1));
    value=levels[i];
  }
  dml_object_id index = node(tx,DML_NODE_LITERAL,data(tx,(dml_datum_input){.kind=DML_DATUM_I64}));
  for(unsigned i=40;i>1;i--) {
    dml_dag_binding edges[]={{B("container"),root},{B("index"),index}};
    root=node(tx,DML_NODE_SUBDAG,operation(tx,DML_PROFILE_LIST_GET,node(tx,DML_NODE_LITERAL,levels[i-1]),edges,2));
  }
#else
  for(unsigned i=0;i<100;i++) root=node(tx,DML_NODE_SUBDAG,dag(tx,root,NULL,0));
#endif
  OK(dml_txn_commit(&tx,NULL)); OK(dml_txn_begin(repo,DML_TXN_READ,&tx,NULL));
  dml_profile_result out={0}; dml_service_error e={0};
#ifdef DML_PROFILE_TEST_PROVENANCE
  dml_buffer selector={0}; OK(dml_datum_encode(&(dml_datum_input){.kind=DML_DATUM_I64},&selector,NULL));
  dml_service_code code=dml_profile_provenance(tx,DML_REC_NODE,&root,(dml_bytes){selector.data,selector.len},false,&out,&e);
  dml_buffer_free(&selector);
#else
  dml_service_code code=dml_profile_resolve(tx,DML_REC_NODE,&root,&out,&e);
#endif
#ifdef DML_PROFILE_TEST_MAP
  CHECK(code==DML_SERVICE_RESOURCE_ERROR && e.cause==DML_MAP_FULL);
#else
  CHECK(code==DML_SERVICE_INVALID_BOUNDS && e.cause==DML_INVALID_BOUNDS);
  CHECK(strcmp(e.stage,"profile.bounds")==0);
#endif
  CHECK(out.datum.data==NULL && out.bindings==NULL && out.node_kind==0);
  dml_txn_abort(&tx); OK(dml_repo_close(&repo,NULL)); puts("profile bound: PASS"); return 0;
}
