/* Reduced ceilings affect only this subject. Private fixture state avoids
 * requiring WIP start itself to fit a deliberately impossible terminal budget. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../src/author_internal.h"
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"author_finalize_bounds:%d: %s\n",__LINE__,#x); exit(1); } } while (0)
#define B(s) ((dml_bytes){(const uint8_t *)(s),sizeof(s)-1})
static dml_object_id object(dml_txn *t,dml_object_input in) {
  dml_buffer b={0}; dml_object_id id;
  CHECK(dml_object_encode(&in,&b,NULL)==DML_OK);
  CHECK(dml_txn_put_object(t,in.type,b.data,b.len,&id,NULL)==DML_OK);
  dml_buffer_free(&b); return id;
}
int main(int argc,char **argv) {
  CHECK(argc==2); dml_repo *repo=NULL; dml_txn *t=NULL; dml_service_error e={0};
  CHECK(dml_repo_open(argv[1],&(dml_repo_options){.create=true,.map_size=1048576},&repo,NULL)==DML_OK);
  CHECK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)==DML_OK);
  dml_buffer b={0}; dml_object_id null,error;
  CHECK(dml_datum_encode(&(dml_datum_input){.kind=DML_DATUM_NULL},&b,NULL)==DML_OK);
  CHECK(dml_txn_put_datum(t,b.data,b.len,&null,NULL)==DML_OK); dml_buffer_free(&b);
  CHECK(dml_datum_encode(&(dml_datum_input){.kind=DML_DATUM_ERROR,.value.target=null},&b,NULL)==DML_OK);
  CHECK(dml_txn_put_datum(t,b.data,b.len,&error,NULL)==DML_OK); dml_buffer_free(&b);
  dml_object_id root=object(t,(dml_object_input){.type=DML_REC_NODE,.value.node={DML_NODE_ERROR,error}});
  dml_object_id tree=object(t,(dml_object_input){.type=DML_REC_TREE});
  dml_object_id base=object(t,(dml_object_input){.type=DML_REC_COMMIT,.value.commit.tree=tree});
  CHECK(dml_txn_ref_create(t,B("main"),&base,NULL)==DML_OK); CHECK(dml_txn_commit(&t,NULL)==DML_OK);
  dml_author_capture *capture=NULL,*next=NULL;
  CHECK(dml_txn_begin(repo,DML_TXN_READ,&t,NULL)==DML_OK);
  CHECK(dml_author_capture_create(t,B("main"),&base,B("work"),B("wip"),&capture,&e)==DML_SERVICE_OK); dml_txn_abort(&t);
  CHECK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)==DML_OK);
  CHECK(dml_txn_index_create(t,B("wip"),&base,NULL)==DML_OK); CHECK(dml_txn_commit(&t,NULL)==DML_OK);
  capture->started=true; capture->wip=base;
  dml_author_node row={.kind=DML_AUTHOR_NODE_STORED,.target=root}; dml_author_nodes_plan *nodes=NULL;
  CHECK(dml_author_nodes_plan_create(&row,1,0,NULL,0,&nodes,&e)==DML_SERVICE_OK);
  dml_author_result out={0}; dml_author_nodes_result written={0};
  CHECK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)==DML_OK);
#ifdef DML_AUTHOR_TEST_PINS
  dml_service_code code=dml_author_retain_error(t,capture,nodes,&next,&out,&written,&e);
#else
  dml_service_code code=dml_author_finalize(t,capture,nodes,&next,&out,&written,&e);
#endif
  CHECK(code==DML_SERVICE_INVALID_BOUNDS && !next && !out.head_name.data && !written.ids);
  CHECK(dml_txn_commit(&t,NULL)==DML_INVALID_STATE && !t);
  CHECK(dml_txn_begin(repo,DML_TXN_READ,&t,NULL)==DML_OK); dml_object_id current;
  CHECK(dml_txn_ref_get(t,B("main"),&current,NULL)==DML_OK && !memcmp(&current,&base,sizeof(base)));
  CHECK(dml_txn_index_get(t,B("wip"),&current,NULL)==DML_OK && !memcmp(&current,&base,sizeof(base))); dml_txn_abort(&t);
  dml_author_nodes_plan_free(nodes); dml_author_capture_free(capture);
  CHECK(dml_repo_close(&repo,NULL)==DML_OK);
  puts("native terminal reduced ceiling rejected without publication"); return 0;
}
