#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dml/author.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"author_wip_bounds:%d: %s\n",__LINE__,#x); exit(1); } } while (0)
#define B(s) ((dml_bytes){(const uint8_t *)(s),sizeof(s)-1})
int main(int argc,char **argv) {
  dml_service_error e={0}; dml_author_nodes_plan *p=NULL;
#if defined(DML_AUTHOR_TEST_VALUES)
  (void)argc; (void)argv;
  dml_author_node rows[33]={{0}};
  CHECK(dml_author_nodes_plan_create(rows,33,0,NULL,0,&p,&e)==DML_SERVICE_INVALID_BOUNDS && !p);
#elif defined(DML_AUTHOR_TEST_MEMBERS)
  (void)argc; (void)argv;
  size_t edges[33]={0}; dml_author_node rows[]={
    {.kind=DML_AUTHOR_NODE_STORED},
    {.kind=DML_AUTHOR_NODE_PROFILE,.node_kind=DML_NODE_LITERAL,.role=DML_PROFILE_LIST,.sources=edges,.source_count=33}
  };
  CHECK(dml_author_nodes_plan_create(rows,2,1,NULL,0,&p,&e)==DML_SERVICE_INVALID_BOUNDS && !p);
#elif defined(DML_AUTHOR_TEST_DEPTH)
  (void)argc; (void)argv;
  size_t edges[33]={0}; dml_author_node rows[33]={{0}};
  for (size_t i=1;i<33;i++) { edges[i]=i-1; rows[i]=(dml_author_node){.kind=DML_AUTHOR_NODE_PROFILE,.node_kind=DML_NODE_LITERAL,.role=DML_PROFILE_LIST,.sources=&edges[i],.source_count=1}; }
  CHECK(dml_author_nodes_plan_create(rows,33,32,NULL,0,&p,&e)==DML_SERVICE_INVALID_BOUNDS && !p);
#elif defined(DML_AUTHOR_TEST_BYTES)
  (void)argc; (void)argv;
  size_t edges[7]={0}; dml_author_node rows[8]={{0}};
  for (size_t i=0;i<7;i++) edges[i]=i;
  rows[7]=(dml_author_node){.kind=DML_AUTHOR_NODE_PROFILE,.node_kind=DML_NODE_LITERAL,.role=DML_PROFILE_LIST,.sources=edges,.source_count=7};
  CHECK(dml_author_nodes_plan_create(rows,8,7,NULL,0,&p,&e)==DML_SERVICE_INVALID_BOUNDS && !p);
#elif defined(DML_AUTHOR_TEST_RECORD) || defined(DML_AUTHOR_TEST_PINS)
  (void)p;
  CHECK(argc==2); dml_repo *repo=NULL; dml_txn *t=NULL; dml_repo_options o={.create=true,.map_size=1048576};
  CHECK(dml_repo_open(argv[1],&o,&repo,NULL)==DML_OK); CHECK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)==DML_OK);
  dml_buffer b={0}; dml_object_id tree,base; dml_object_input in={.type=DML_REC_TREE};
  CHECK(dml_object_encode(&in,&b,NULL)==DML_OK); CHECK(dml_txn_put_object(t,DML_REC_TREE,b.data,b.len,&tree,NULL)==DML_OK); dml_buffer_free(&b);
  in=(dml_object_input){.type=DML_REC_COMMIT,.value.commit.tree=tree};
  CHECK(dml_object_encode(&in,&b,NULL)==DML_OK); CHECK(dml_txn_put_object(t,DML_REC_COMMIT,b.data,b.len,&base,NULL)==DML_OK); dml_buffer_free(&b);
  CHECK(dml_txn_ref_create(t,B("main"),&base,NULL)==DML_OK); CHECK(dml_txn_commit(&t,NULL)==DML_OK);
  dml_author_capture *capture=NULL,*next=NULL;
  CHECK(dml_txn_begin(repo,DML_TXN_READ,&t,NULL)==DML_OK);
#ifdef DML_AUTHOR_TEST_RECORD
  /* Fixed COMMIT record exceeds the private 32-byte ceiling at capture. */
  CHECK(dml_author_capture_create(t,B("main"),&base,B("dag"),B("wip"),&capture,&e)==DML_SERVICE_INVALID_BOUNDS && !capture);
  dml_txn_abort(&t);
#else
  CHECK(dml_author_capture_create(t,B("main"),&base,B("dag"),B("wip"),&capture,&e)==DML_SERVICE_OK); dml_txn_abort(&t);
  CHECK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)==DML_OK);
  CHECK(dml_author_wip_start(t,capture,&next,&e)==DML_SERVICE_OK); CHECK(dml_txn_commit(&t,NULL)==DML_OK);
  dml_author_capture_free(capture); capture=next; next=NULL;
  const int64_t values[]={1,2,2,3};
  for (size_t i=0;i<4;i++) {
    dml_author_plan *datum=NULL; dml_author_value value={.kind=DML_AUTHOR_SCALAR,.value.scalar={.kind=DML_DATUM_I64,.value.i64=values[i]}};
    CHECK(dml_author_plan_create(&value,1,0,&datum,&e)==DML_SERVICE_OK);
    dml_author_node row={.kind=DML_AUTHOR_NODE_DATUM,.target=*dml_author_plan_root(datum),.node_kind=DML_NODE_LITERAL};
    dml_author_nodes_plan *nodes=NULL;
    CHECK(dml_author_nodes_plan_create(&row,1,0,(const dml_author_plan *const *)&datum,1,&nodes,&e)==DML_SERVICE_OK); dml_author_plan_free(datum);
    dml_author_nodes_result result={0};
    CHECK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)==DML_OK);
    dml_service_code code=dml_author_wip_append(t,capture,nodes,NULL,&next,&result,&e);
    if (i<3) {
      CHECK(code==DML_SERVICE_OK); CHECK(dml_txn_commit(&t,NULL)==DML_OK);
      dml_author_capture_free(capture); capture=next; next=NULL;
      size_t pins=0; (void)dml_author_capture_pins(capture,&pins); CHECK(pins==(i?2:1));
    } else {
      CHECK(code==DML_SERVICE_INVALID_BOUNDS && !next && !result.ids);
      CHECK(dml_txn_commit(&t,NULL)==DML_INVALID_STATE && !t);
      CHECK(dml_txn_begin(repo,DML_TXN_READ,&t,NULL)==DML_OK);
      bool present=false; dml_object_id current;
      CHECK(dml_txn_ref_read_raw(t,DML_REF_INDEX,NULL,B("wip"),&present,&current,NULL)==DML_OK && present);
      CHECK(!memcmp(&current,dml_author_capture_wip(capture),sizeof(current))); dml_txn_abort(&t);
      size_t pins=0; (void)dml_author_capture_pins(capture,&pins); CHECK(pins==2);
    }
    dml_author_nodes_result_free(&result); dml_author_nodes_plan_free(nodes);
  }
#endif
  dml_author_capture_free(capture); dml_author_capture_free(next); CHECK(dml_repo_close(&repo,NULL)==DML_OK);
#else
#error missing authoring bound variant
#endif
  puts("native author WIP reduced ceiling rejected without publication"); return 0;
}
