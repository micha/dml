/* Test-only reduced ceilings against real stored graphs. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dml/dml.h>
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "merge_bounds:%d: %s\n", __LINE__, #c); exit(1); } } while (0)
#define OK(c) CHECK((c) == DML_OK)
#define B(s) ((dml_bytes){(uint8_t *)(s), sizeof(s)-1})
static dml_object_id put(dml_txn *tx, dml_object_input in) {
  dml_buffer b = {0}; dml_object_id id;
  OK(dml_object_encode(&in, &b, NULL)); OK(dml_txn_put_object(tx, in.type, b.data, b.len, &id, NULL));
  dml_buffer_free(&b); return id;
}
int main(int argc, char **argv) {
  CHECK(argc == 2); dml_repo *repo = NULL; dml_txn *tx = NULL;
  OK(dml_repo_open(argv[1], &(dml_repo_options){.create=true}, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  dml_object_id tree = put(tx, (dml_object_input){.type=DML_REC_TREE});
  dml_object_id root = put(tx, (dml_object_input){.type=DML_REC_COMMIT, .value.commit={.tree=tree}}), tip=root;
#ifdef DML_MERGE_TEST_TREES
  dml_buffer bytes={0}; dml_object_id datum;
  OK(dml_datum_encode(&(dml_datum_input){.kind=DML_DATUM_NULL},&bytes,NULL));
  OK(dml_txn_put_datum(tx,bytes.data,bytes.len,&datum,NULL)); dml_buffer_free(&bytes);
  dml_object_id node=put(tx,(dml_object_input){.type=DML_REC_NODE,.value.node={DML_NODE_LITERAL,datum}});
  dml_object_id dag=put(tx,(dml_object_input){.type=DML_REC_DAG,.value.dag={.root=node}});
  dml_tree_entry left[]={{B("a"),dag},{B("b"),dag},{B("c"),dag}};
  dml_tree_entry right[]={{B("d"),dag},{B("e"),dag},{B("f"),dag}};
  dml_object_id lt=put(tx,(dml_object_input){.type=DML_REC_TREE,.value.tree={left,3}});
  dml_object_id rt=put(tx,(dml_object_input){.type=DML_REC_TREE,.value.tree={right,3}});
  tip=put(tx,(dml_object_input){.type=DML_REC_COMMIT,.value.commit={rt,{&root,1}}});
  root=put(tx,(dml_object_input){.type=DML_REC_COMMIT,.value.commit={lt,{&root,1}}});
#else
  for (unsigned i=0; i<140; i++)
    tip=put(tx, (dml_object_input){.type=DML_REC_COMMIT, .value.commit={tree,{&tip,1}}});
#endif
  OK(dml_txn_ref_update_expected(tx,DML_REF_HEAD,B("main"),&root,&(dml_ref_expected){0},NULL));
  OK(dml_txn_commit(&tx,NULL)); OK(dml_txn_begin(repo,DML_TXN_WRITE,&tx,NULL));
  dml_merge_plan *p=NULL; dml_service_error error={0};
  dml_service_code status=dml_merge_plan_create(tx,DML_REF_HEAD,B("main"),&(dml_ref_expected){true,root},
      &tip,&(dml_merge_options){0},&p,&error);
#ifdef DML_MERGE_TEST_MAP
  CHECK(status==DML_SERVICE_RESOURCE_ERROR && error.cause==DML_MAP_FULL);
#else
  CHECK(status==DML_SERVICE_INVALID_BOUNDS && error.cause==DML_INVALID_BOUNDS);
#endif
  CHECK(p==NULL); /* Analysis failure never poisons the caller. */
  OK(dml_txn_commit(&tx,NULL)); OK(dml_repo_close(&repo,NULL));
  puts("Reduced merge resource ceiling rejected without mutation."); return 0;
}
