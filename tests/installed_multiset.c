/* Native MULTISET codec, exact provenance, batch authoring, retention and transfer.
 * This consumer uses installed public headers only. */
#include <dml/author.h>
#include <dml/transfer.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr,"multiset:%d: %s\n",__LINE__,#c); exit(1); } } while (0)
#define OK(c) CHECK((c)==DML_OK)
#define SERVICE(c) CHECK((c)==DML_SERVICE_OK)
#define B(s) ((dml_bytes){(const uint8_t *)(s),sizeof(s)-1})
static bool same(dml_object_id a,dml_object_id b) { return !memcmp(&a,&b,sizeof(a)); }
static int compare(const void *a,const void *b) { return memcmp(a,b,sizeof(dml_object_id)); }
static dml_buffer encode(dml_datum_input input) {
  dml_buffer b={0}; OK(dml_datum_encode(&input,&b,NULL)); return b;
}
static dml_object_id datum(dml_txn *tx,dml_datum_input input) {
  dml_buffer b=encode(input); dml_object_id id;
  OK(dml_txn_put_datum(tx,b.data,b.len,&id,NULL)); dml_buffer_free(&b); return id;
}
static dml_object_id object(dml_txn *tx,dml_object_input input) {
  dml_buffer b={0}; dml_object_id id;
  OK(dml_object_encode(&input,&b,NULL));
  OK(dml_txn_put_object(tx,input.type,b.data,b.len,&id,NULL)); dml_buffer_free(&b); return id;
}
static dml_object_id node(dml_txn *tx,unsigned kind,dml_object_id target) {
  return object(tx,(dml_object_input){.type=DML_REC_NODE,.value.node={kind,target}});
}
static dml_object_id wrapper(dml_txn *tx,dml_object_id root,const char *name) {
  dml_dag_binding binding={{(const uint8_t *)name,strlen(name)},root};
  dml_object_id dag=object(tx,(dml_object_input){.type=DML_REC_DAG,.value.dag={root,&binding,1}});
  return node(tx,DML_NODE_SUBDAG,dag);
}
static dml_author_profile_result collection(dml_txn *tx,dml_object_id value,const dml_object_id *sources,size_t count) {
  dml_author_profile_result r={0};
  SERVICE(dml_author_profile_build(tx,DML_PROFILE_MULTISET,DML_NODE_LITERAL,&value,sources,count,&r,NULL)); return r;
}
static dml_object_id raw_collection(dml_txn *tx,dml_object_id value,const dml_object_id *sources,size_t count) {
  dml_object_id role=datum(tx,(dml_datum_input){.kind=DML_DATUM_STRING,.value.bytes=B("dml-porcelain-multiset-v1")});
  dml_object_id role_node=node(tx,DML_NODE_LITERAL,role),value_node=node(tx,DML_NODE_LITERAL,value);
  dml_dag_binding *bindings=calloc(count+2,sizeof(*bindings)); CHECK(bindings);
  char (*names)[40]=calloc(count?count:1,sizeof(*names)); CHECK(names);
  bindings[0]=(dml_dag_binding){B("role"),role_node}; bindings[1]=(dml_dag_binding){B("value"),value_node};
  for (size_t i=0;i<count;i++) { snprintf(names[i],sizeof(names[i]),"member.%zu",i);
    bindings[i+2]=(dml_dag_binding){{(const uint8_t *)names[i],strlen(names[i])},sources[i]}; }
  dml_object_id dag=object(tx,(dml_object_input){.type=DML_REC_DAG,.value.dag={value_node,bindings,count+2}});
  free(bindings); free(names); return node(tx,DML_NODE_SUBDAG,dag);
}
static void codec(void) {
  dml_object_id ids[3]={{{2}},{{1}},{{1}}};
  dml_buffer b=encode((dml_datum_input){.kind=DML_DATUM_MULTISET,.value.ids={ids,3}});
  dml_datum_view v; OK(dml_datum_decode(b.data,b.len,&v,NULL));
  CHECK(v.kind==DML_DATUM_MULTISET && v.count==3 && b.len==92);
  dml_object_id expected[3]={ids[1],ids[2],ids[0]};
  for (size_t i=0;i<3;i++) { dml_object_id id; OK(dml_datum_view_id(&v,i,&id,NULL)); CHECK(same(id,expected[i])); }
  dml_dependency_cursor *cursor=NULL; OK(dml_dependencies_open((dml_bytes){b.data,b.len},&cursor,NULL));
  for (size_t i=0;i<3;i++) { bool found=false; dml_record_type type=0; dml_object_id id;
    OK(dml_dependencies_next(cursor,&found,&type,&id,NULL)); CHECK(found && type==DML_REC_DATUM && same(id,expected[i])); }
  bool found=true; dml_record_type type=0; dml_object_id id={{0}};
  OK(dml_dependencies_next(cursor,&found,&type,&id,NULL)); CHECK(!found); dml_dependencies_close(cursor);
  for (size_t i=0;i<b.len;i++) CHECK(dml_record_validate(b.data,i,NULL)!=DML_OK);
  b.data[40]=4; CHECK(dml_record_validate(b.data,b.len,NULL)==DML_INVALID_BOUNDS); b.data[40]=3;
  uint8_t saved=b.data[44]; b.data[44]=3;
  CHECK(dml_record_validate(b.data,b.len,NULL)==DML_INVALID_PAYLOAD); b.data[44]=saved;
  dml_buffer selector=encode((dml_datum_input){.kind=DML_DATUM_I64,.value.i64=1});
  dml_profile_selection selection={0};
  SERVICE(dml_profile_select((dml_bytes){b.data,b.len},(dml_bytes){selector.data,selector.len},false,&selection,NULL));
  CHECK(selection.index==1 && same(selection.id,expected[1])); dml_buffer_free(&selector);
  const int64_t bad[]={-1,INT64_MIN,3,INT64_MAX};
  for (size_t i=0;i<sizeof(bad)/sizeof(*bad);i++) {
    selector=encode((dml_datum_input){.kind=DML_DATUM_I64,.value.i64=bad[i]}); selection=(dml_profile_selection){0};
    CHECK(dml_profile_select((dml_bytes){b.data,b.len},(dml_bytes){selector.data,selector.len},false,&selection,NULL)==DML_SERVICE_INVALID_BOUNDS);
    CHECK(selection.index==0 && same(selection.id,(dml_object_id){{0}})); dml_buffer_free(&selector);
  }
  selector=encode((dml_datum_input){.kind=DML_DATUM_BOOL,.value.boolean=true}); selection=(dml_profile_selection){0};
  CHECK(dml_profile_select((dml_bytes){b.data,b.len},(dml_bytes){selector.data,selector.len},false,&selection,NULL)==DML_SERVICE_UNSUPPORTED_PROFILE);
  dml_buffer_free(&selector); dml_buffer_free(&b);
  dml_buffer rejected={0};
  CHECK(dml_datum_encode(&(dml_datum_input){.kind=DML_DATUM_SET,.value.ids={ids,3}},&rejected,NULL)==DML_INVALID_PAYLOAD);
  CHECK(!rejected.data && !rejected.len);
  b=encode((dml_datum_input){.kind=DML_DATUM_LIST,.value.ids={ids,3}});
  OK(dml_datum_decode(b.data,b.len,&v,NULL)); OK(dml_datum_view_id(&v,0,&id,NULL)); CHECK(same(id,ids[0])); dml_buffer_free(&b);
  b=encode((dml_datum_input){.kind=DML_DATUM_MULTISET});
  OK(dml_datum_decode(b.data,b.len,&v,NULL)); CHECK(v.count==0 && b.len==44); dml_buffer_free(&b);
}
static void provenance(dml_txn *tx,dml_object_id source,size_t ordinal,dml_object_id expected,unsigned kind) {
  dml_buffer selector=encode((dml_datum_input){.kind=DML_DATUM_I64,.value.i64=(int64_t)ordinal});
  dml_profile_result r={0}; SERVICE(dml_profile_provenance(tx,DML_REC_NODE,&source,
      (dml_bytes){selector.data,selector.len},false,&r,NULL));
  CHECK(same(r.node_id,expected) && r.node_kind==kind);
  CHECK(r.classification==(kind==DML_NODE_ERROR?DML_PROFILE_FAILED:DML_PROFILE_ORDINARY));
  dml_profile_result_free(&r); dml_buffer_free(&selector);
}
static void members(dml_txn *tx,dml_object_id source,const dml_object_id *expected,
    const unsigned *kinds,size_t count) {
  dml_profile_sources r={0}; SERVICE(dml_profile_members(tx,DML_REC_NODE,&source,&r,NULL));
  CHECK(r.count==count);
  for (size_t i=0;i<count;i++) CHECK(same(r.items[i].node_id,expected[i]) &&
      r.items[i].node_kind==(kinds?kinds[i]:DML_NODE_LITERAL));
  dml_profile_sources_free(&r); CHECK(!r.items && !r.count);
}
static void clean(dml_txn *tx) {
  dml_repo_integrity r={0}; OK(dml_txn_check_integrity(tx,&r,NULL,NULL,NULL));
  CHECK(!r.broken_refs && !r.invalid_entries && !r.invalid_objects && !r.broken_reachable_edges && !r.broken_unreachable_edges);
}
static void repository(const char *path) {
  dml_repo *repo=NULL; dml_repo_options options={.create=true};
  OK(dml_repo_open(path,&options,&repo,NULL)); dml_txn *tx=NULL;
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&tx,NULL));
  dml_object_id value=datum(tx,(dml_datum_input){.kind=DML_DATUM_I64,.value.i64=42});
  dml_object_id literal=node(tx,DML_NODE_LITERAL,value),a=wrapper(tx,literal,"a"),b=wrapper(tx,literal,"b");
  CHECK(!same(a,b)); dml_object_id ids[]={value,value},ab[]={a,b},ba[]={b,a},aa[]={a,a},bb[]={b,b};
  dml_object_id bag=datum(tx,(dml_datum_input){.kind=DML_DATUM_MULTISET,.value.ids={ids,2}});
  dml_object_id bag_literal=node(tx,DML_NODE_LITERAL,bag);
  dml_author_profile_result n1=collection(tx,bag,ab,2),p=collection(tx,bag,ba,2),n2=collection(tx,bag,aa,2),n3=collection(tx,bag,bb,2);
  CHECK(same(n1.node_id,p.node_id) && !same(n1.node_id,n2.node_id) && !same(n1.node_id,n3.node_id) && !same(n2.node_id,n3.node_id));
  dml_object_id single=datum(tx,(dml_datum_input){.kind=DML_DATUM_MULTISET,.value.ids={ids,1}});
  dml_author_profile_result n4=collection(tx,single,ab,1); CHECK(!same(bag,single) && !same(n1.node_id,n4.node_id));
  dml_object_id empty=datum(tx,(dml_datum_input){.kind=DML_DATUM_MULTISET});
  dml_author_profile_result empty_profile=collection(tx,empty,NULL,0);
  /* Explicitly ensure construction-node ordering differs from result ordering. */
  dml_object_id other=datum(tx,(dml_datum_input){.kind=DML_DATUM_STRING,.value.bytes=B("different")});
  dml_object_id other_node=node(tx,DML_NODE_LITERAL,other),c=other_node;
  for (size_t i=0;(compare(&a,&c)<0)==(compare(&value,&other)<0);i++) {
    CHECK(i<256); char name[40]; snprintf(name,sizeof(name),"different.%zu",i); c=wrapper(tx,other_node,name);
  }
  dml_object_id mixed_ids[]={value,other,value},mixed_sources[]={a,c,b};
  dml_object_id mixed=datum(tx,(dml_datum_input){.kind=DML_DATUM_MULTISET,.value.ids={mixed_ids,3}});
  dml_author_profile_result mixed_profile=collection(tx,mixed,mixed_sources,3);
  dml_object_id sorted_ab[]={a,b}; qsort(sorted_ab,2,sizeof(*sorted_ab),compare);
  dml_object_id reversed[]={sorted_ab[1],sorted_ab[0]},wrong_members[]={a,c};
  qsort(wrong_members,2,sizeof(*wrong_members),compare);
  dml_object_id near[]={raw_collection(tx,bag,reversed,2),raw_collection(tx,bag,wrong_members,2),raw_collection(tx,bag,ab,1)};
  /* A nested frozen plan copies caller source arrays before write. */
  size_t inner_sources[]={0,1},outer_sources[]={2,2};
  dml_object_id nested_ids[]={bag,bag};
  dml_object_id nested=datum(tx,(dml_datum_input){.kind=DML_DATUM_MULTISET,.value.ids={nested_ids,2}});
  dml_author_node rows[]={
    {.kind=DML_AUTHOR_NODE_STORED,.target=b}, {.kind=DML_AUTHOR_NODE_STORED,.target=a},
    {.kind=DML_AUTHOR_NODE_PROFILE,.target=bag,.node_kind=DML_NODE_LITERAL,.role=DML_PROFILE_MULTISET,.sources=inner_sources,.source_count=2},
    {.kind=DML_AUTHOR_NODE_PROFILE,.target=nested,.node_kind=DML_NODE_LITERAL,.role=DML_PROFILE_MULTISET,.sources=outer_sources,.source_count=2}};
  dml_author_nodes_plan *plan=NULL; SERVICE(dml_author_nodes_plan_create(rows,4,3,NULL,0,&plan,NULL));
  inner_sources[0]=0; inner_sources[1]=0;
  dml_author_nodes_result written={0}; SERVICE(dml_author_nodes_write(tx,plan,&written,NULL));
  CHECK(written.count==4 && same(written.ids[2],n1.node_id));
  dml_object_id nested_node=written.root; dml_author_nodes_result_free(&written); dml_author_nodes_plan_free(plan);
  /* A literal ERROR and a failed node have identical datum IDs, different provenance. */
  dml_object_id error=datum(tx,(dml_datum_input){.kind=DML_DATUM_ERROR,.value.target=value});
  dml_object_id errors[]={error,error},error_sources[]={node(tx,DML_NODE_ERROR,error),node(tx,DML_NODE_LITERAL,error)};
  dml_object_id error_bag=datum(tx,(dml_datum_input){.kind=DML_DATUM_MULTISET,.value.ids={errors,2}});
  dml_author_profile_result error_profile=collection(tx,error_bag,error_sources,2);
  size_t failed_ordinal=compare(&error_sources[0],&error_sources[1])<0?0:1;
  dml_object_id failed_selector_value=datum(tx,(dml_datum_input){.kind=DML_DATUM_I64,.value.i64=(int64_t)failed_ordinal});
  dml_object_id forged_sources[]={error_profile.node_id,node(tx,DML_NODE_LITERAL,failed_selector_value)};
  dml_author_profile_result forged={0};
  /* Native projection roots follow the existing literal/error + exact datum
   * rule. Their result kind is separate from original occurrence provenance. */
  SERVICE(dml_author_profile_build(tx,DML_PROFILE_MULTISET_GET,DML_NODE_LITERAL,&error,forged_sources,2,&forged,NULL));
  dml_object_id ordinal=datum(tx,(dml_datum_input){.kind=DML_DATUM_I64,.value.i64=1});
  dml_object_id selector=node(tx,DML_NODE_LITERAL,ordinal),projection_sources[]={nested_node,selector};
  dml_author_profile_result projection={0};
  SERVICE(dml_author_profile_build(tx,DML_PROFILE_MULTISET_GET,DML_NODE_LITERAL,&bag,projection_sources,2,&projection,NULL));
  dml_dag_binding bindings[]={ {B("one"),n1.node_id}, {B("two"),n2.node_id}, {B("three"),n3.node_id},
    {B("single"),n4.node_id}, {B("empty"),empty_profile.node_id}, {B("mixed"),mixed_profile.node_id},
    {B("errors"),error_profile.node_id}, {B("nested"),nested_node}, {B("projection"),projection.node_id}, {B("forged"),forged.node_id} };
  dml_object_id dag=object(tx,(dml_object_input){.type=DML_REC_DAG,.value.dag={n1.node_id,bindings,sizeof(bindings)/sizeof(*bindings)}});
  dml_tree_entry entry={B("bag"),dag}; dml_object_id tree=object(tx,(dml_object_input){.type=DML_REC_TREE,.value.tree={&entry,1}});
  dml_object_id commit=object(tx,(dml_object_input){.type=DML_REC_COMMIT,.value.commit.tree=tree});
  (void)datum(tx,(dml_datum_input){.kind=DML_DATUM_I64,.value.i64=99999}); /* Detached GC control. */
  OK(dml_txn_ref_create(tx,B("main"),&commit,NULL)); OK(dml_txn_commit(&tx,NULL));
  OK(dml_txn_begin(repo,DML_TXN_READ,&tx,NULL)); clean(tx);
  dml_profile_result r={0}; SERVICE(dml_profile_operation(tx,DML_REC_NODE,&mixed_profile.node_id,&r,NULL));
  CHECK(r.classification==DML_PROFILE_VALID && r.role==DML_PROFILE_MULTISET); dml_profile_result_free(&r);
  for (size_t i=0;i<sizeof(near)/sizeof(*near);i++) {
    SERVICE(dml_profile_operation(tx,DML_REC_NODE,&near[i],&r,NULL));
    CHECK(r.classification==DML_PROFILE_ORDINARY && r.role==DML_PROFILE_NONE); dml_profile_result_free(&r);
  }
  dml_object_id mixed_expected[3];
  if (compare(&value,&other)<0) { mixed_expected[0]=sorted_ab[0]; mixed_expected[1]=sorted_ab[1]; mixed_expected[2]=c; }
  else { mixed_expected[0]=c; mixed_expected[1]=sorted_ab[0]; mixed_expected[2]=sorted_ab[1]; }
  for (size_t i=0;i<3;i++) provenance(tx,mixed_profile.node_id,i,mixed_expected[i],DML_NODE_LITERAL);
  members(tx,mixed_profile.node_id,mixed_expected,NULL,3);
  members(tx,empty_profile.node_id,NULL,NULL,0);
  qsort(ab,2,sizeof(*ab),compare); provenance(tx,n1.node_id,0,ab[0],DML_NODE_LITERAL); provenance(tx,n1.node_id,1,ab[1],DML_NODE_LITERAL);
  provenance(tx,n2.node_id,0,a,DML_NODE_LITERAL); provenance(tx,n2.node_id,1,a,DML_NODE_LITERAL);
  provenance(tx,projection.node_id,0,ab[0],DML_NODE_LITERAL); provenance(tx,projection.node_id,1,ab[1],DML_NODE_LITERAL);
  SERVICE(dml_profile_operation(tx,DML_REC_NODE,&forged.node_id,&r,NULL));
  CHECK(r.role==DML_PROFILE_MULTISET_GET && r.classification==DML_PROFILE_VALID && r.node_kind==DML_NODE_LITERAL);
  dml_profile_result_free(&r);
  provenance(tx,error_profile.node_id,failed_ordinal,error_sources[0],DML_NODE_ERROR);
  dml_object_id failed=error_sources[0]; qsort(error_sources,2,sizeof(*error_sources),compare);
  for (size_t i=0;i<2;i++) provenance(tx,error_profile.node_id,i,error_sources[i],same(error_sources[i],failed)?DML_NODE_ERROR:DML_NODE_LITERAL);
  unsigned error_kinds[]={same(error_sources[0],failed)?DML_NODE_ERROR:DML_NODE_LITERAL,
      same(error_sources[1],failed)?DML_NODE_ERROR:DML_NODE_LITERAL};
  members(tx,error_profile.node_id,error_sources,error_kinds,2);
  members(tx,n2.node_id,aa,NULL,2);
  members(tx,projection.node_id,ab,NULL,2);
  dml_object_id absent[2]={0}; unsigned absent_kinds[2]={0};
  members(tx,bag_literal,absent,absent_kinds,2);
  dml_profile_datum_graph graph={0}; SERVICE(dml_profile_datums(tx,&nested,&graph,NULL)); CHECK(graph.count==3); dml_profile_datum_graph_free(&graph);
  dml_txn_abort(&tx);
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&tx,NULL)); size_t removed=0;
  OK(dml_txn_collect_garbage(tx,&removed,NULL)); CHECK(removed>0); OK(dml_txn_commit(&tx,NULL));
  OK(dml_txn_begin(repo,DML_TXN_READ,&tx,NULL)); clean(tx);
  provenance(tx,n1.node_id,1,ab[1],DML_NODE_LITERAL);
  char stream[4096],scratch[4096],destination[4096];
  CHECK(snprintf(stream,sizeof(stream),"%s.dmll",path)>0); CHECK(snprintf(scratch,sizeof(scratch),"%s.scratch",path)>0);
  CHECK(snprintf(destination,sizeof(destination),"%s.import",path)>0);
  dml_export_options selection={.roots=&commit,.root_count=1}; dml_export_result exported={0};
  SERVICE(dml_txn_export_file(tx,stream,NULL,&selection,&exported,NULL)); dml_txn_abort(&tx);
  OK(dml_repo_close(&repo,NULL)); OK(dml_repo_open_readonly(path,&repo,NULL));
  OK(dml_txn_begin(repo,DML_TXN_READ,&tx,NULL)); provenance(tx,n1.node_id,0,ab[0],DML_NODE_LITERAL); dml_txn_abort(&tx); OK(dml_repo_close(&repo,NULL));
  OK(dml_repo_open(destination,&options,&repo,NULL)); dml_object_id imported;
  OK(dml_repo_import_file_staged(repo,stream,scratch,B("main"),&imported,NULL)); CHECK(same(imported,commit));
  OK(dml_txn_begin(repo,DML_TXN_READ,&tx,NULL)); clean(tx);
  provenance(tx,projection.node_id,1,ab[1],DML_NODE_LITERAL); dml_txn_abort(&tx);
  /* Canonical datum plans accept repeated indices, but still check missing external closures. */
  size_t repeats[]={0,0}; dml_author_value values[]={
    {.kind=DML_AUTHOR_SCALAR,.value.scalar={.kind=DML_DATUM_I64,.value.i64=42}},
    {.kind=DML_AUTHOR_MULTISET,.value.children={repeats,2}}};
  dml_author_plan *datums=NULL; SERVICE(dml_author_plan_create(values,2,1,&datums,NULL)); CHECK(same(*dml_author_plan_root(datums),bag));
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&tx,NULL)); dml_object_id result={{0}};
  SERVICE(dml_author_plan_write(tx,datums,&result,NULL)); CHECK(same(result,bag)); dml_txn_abort(&tx); dml_author_plan_free(datums);
  values[0]=(dml_author_value){.kind=DML_AUTHOR_ID,.value.id={{255}}}; datums=NULL;
  SERVICE(dml_author_plan_create(values,2,1,&datums,NULL)); OK(dml_txn_begin(repo,DML_TXN_WRITE,&tx,NULL)); result=(dml_object_id){{0}};
  CHECK(dml_author_plan_write(tx,datums,&result,NULL)!=DML_SERVICE_OK); CHECK(same(result,(dml_object_id){{0}}));
  CHECK(dml_txn_commit(&tx,NULL)==DML_INVALID_STATE && !tx); dml_author_plan_free(datums);
  dml_author_node missing={.kind=DML_AUTHOR_NODE_STORED,.target={{254}}}; plan=NULL;
  SERVICE(dml_author_nodes_plan_create(&missing,1,0,NULL,0,&plan,NULL));
  written=(dml_author_nodes_result){0};
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&tx,NULL));
  CHECK(dml_author_nodes_write(tx,plan,&written,NULL)!=DML_SERVICE_OK && !written.ids && !written.count);
  CHECK(dml_txn_commit(&tx,NULL)==DML_INVALID_STATE && !tx);
  dml_author_nodes_plan_free(plan);
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&tx,NULL)); p=(dml_author_profile_result){0};
  CHECK(dml_author_profile_build(tx,DML_PROFILE_MULTISET,DML_NODE_LITERAL,&bag,ab,1,&p,NULL)==DML_SERVICE_UNSUPPORTED_PROFILE);
  CHECK(same(p.node_id,(dml_object_id){{0}}) && same(p.dag_id,(dml_object_id){{0}}));
  CHECK(dml_txn_commit(&tx,NULL)==DML_INVALID_STATE && !tx);
  /* The non-first forest root is validated too: no valid-prefix publication. */
  size_t good_edges[]={0,1},bad_edges[]={0},forest_roots[]={2,3};
  dml_author_node forest[]={
    {.kind=DML_AUTHOR_NODE_STORED,.target=a}, {.kind=DML_AUTHOR_NODE_STORED,.target=b},
    {.kind=DML_AUTHOR_NODE_PROFILE,.target=bag,.node_kind=DML_NODE_LITERAL,.role=DML_PROFILE_MULTISET,.sources=good_edges,.source_count=2},
    {.kind=DML_AUTHOR_NODE_PROFILE,.target=bag,.node_kind=DML_NODE_LITERAL,.role=DML_PROFILE_MULTISET,.sources=bad_edges,.source_count=1}};
  plan=NULL; SERVICE(dml_author_nodes_plan_create_many(forest,4,forest_roots,2,NULL,0,&plan,NULL));
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&tx,NULL)); written=(dml_author_nodes_result){0};
  CHECK(dml_author_nodes_write(tx,plan,&written,NULL)==DML_SERVICE_UNSUPPORTED_PROFILE && !written.ids && !written.count);
  CHECK(dml_txn_commit(&tx,NULL)==DML_INVALID_STATE && !tx); dml_author_nodes_plan_free(plan);
  OK(dml_repo_close(&repo,NULL)); CHECK(remove(stream)==0);
}
int main(int argc,char **argv) { CHECK(argc==2); codec(); repository(argv[1]); return 0; }
