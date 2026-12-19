#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <lmdb.h>
#define DML_PROFILE_NATIVE_TEST
#include "installed_profile.c"
#include "../src/repo_storage.h"
#include "../src/repo_internal.h"

static size_t allocation, fail_allocation, operation_count, fail_operation, binding_scan_work;
dml_status dml_profile_scan_binding(const dml_object_view *view, size_t index,
    dml_dag_binding *out, dml_error *e) {
  binding_scan_work += index + 1;
  return dml_object_view_binding(view, index, out, e);
}
static dml_object_id cycle_node;
static dml_buffer cycle_bytes;
void *dml_profile_malloc(size_t n) { return ++allocation == fail_allocation ? NULL : malloc(n); }
void *dml_profile_calloc(size_t n, size_t m) { return ++allocation == fail_allocation ? NULL : calloc(n, m); }
static bool fault(void) { return ++operation_count == fail_operation; }
int dml_profile_env_create(MDB_env **e) { return fault() ? EIO : mdb_env_create(e); }
int dml_profile_env_open(MDB_env *e, const char *p, unsigned f, mdb_mode_t m) { return fault() ? EIO : mdb_env_open(e,p,f,m); }
int dml_profile_set_mapsize(MDB_env *e, size_t n) { return fault() ? EIO : mdb_env_set_mapsize(e,n); }
int dml_profile_txn_begin(MDB_env *e, MDB_txn *p, unsigned f, MDB_txn **t) { return fault() ? EIO : mdb_txn_begin(e,p,f,t); }
int dml_profile_dbi_open(MDB_txn *t, const char *n, unsigned f, MDB_dbi *d) { return fault() ? EIO : mdb_dbi_open(t,n,f,d); }
int dml_profile_get(MDB_txn *t, MDB_dbi d, MDB_val *k, MDB_val *v) { return fault() ? EIO : mdb_get(t,d,k,v); }
int dml_profile_put(MDB_txn *t, MDB_dbi d, MDB_val *k, MDB_val *v, unsigned f) { return fault() ? EIO : mdb_put(t,d,k,v,f); }
int dml_profile_commit(MDB_txn *t) { if (fault()) { mdb_txn_abort(t); return EIO; } return mdb_txn_commit(t); }
dml_status dml_profile_borrow(dml_txn *t, dml_record_type k, const dml_object_id *id, size_t max, dml_bytes *out, dml_error *e) {
  if (cycle_bytes.data != NULL && k == DML_REC_NODE && same(*id, cycle_node)) {
    *out = (dml_bytes){cycle_bytes.data, cycle_bytes.len}; return DML_OK;
  }
  return dml_txn_borrow_object(t,k,id,max,out,e);
}
static bool empty_result(dml_profile_result *r) {
  dml_profile_result z = {0}; return memcmp(r, &z, sizeof(z)) == 0;
}
static void scale_checks(dml_repo *repo, const fixture *f) {
  size_t previous=0;
  for (size_t count=200;count<=600;count+=200) {
    dml_object_id *ids=calloc(count,sizeof(*ids)),*sources=calloc(count,sizeof(*sources));
    CHECK(ids && sources);
    for (size_t i=0;i<count;i++) { ids[i]=f->scalar; sources[i]=f->scalar_node; }
    dml_txn *tx=NULL; OK(dml_txn_begin(repo,DML_TXN_WRITE,&tx,NULL));
    dml_object_id bag=data(tx,(dml_datum_input){.kind=DML_DATUM_MULTISET,.value.ids={ids,count}});
    dml_author_profile_result authored={0};
    SERVICE(dml_author_profile_build(tx,DML_PROFILE_MULTISET,DML_NODE_LITERAL,&bag,sources,count,&authored,NULL));
    OK(dml_txn_commit(&tx,NULL)); OK(dml_txn_begin(repo,DML_TXN_READ,&tx,NULL));
    operation_count=binding_scan_work=0; dml_profile_sources members={0};
    SERVICE(dml_profile_members(tx,DML_REC_NODE,&authored.node_id,&members,NULL));
    size_t work=operation_count;
    CHECK(members.count==count);
    for (size_t i=0;i<count;i++) CHECK(same(members.items[i].node_id,f->scalar_node) && members.items[i].node_kind==DML_NODE_LITERAL);
    CHECK(work<300*count+1000 && binding_scan_work<8*count+100);
    if (previous) CHECK(work<previous*3);
    printf("profile_members count=%zu scratch_work=%zu binding_scan_work=%zu\n",count,work,binding_scan_work); previous=work;
    dml_profile_sources_free(&members); dml_txn_abort(&tx); free(ids); free(sources);
  }
}
static void native_checks(dml_repo *repo, fixture *f) {
  scale_checks(repo,f);
  dml_txn *tx = NULL; dml_profile_result r = {0}; dml_service_error e = {0};
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&tx,NULL));
  dml_object_id values[]={f->scalar,f->error,f->error}, members[]={f->scalar_node,f->failed,f->error_data};
  dml_object_id bag=data(tx,(dml_datum_input){.kind=DML_DATUM_MULTISET,.value.ids={values,3}});
  dml_author_profile_result multiset={0};
  SERVICE(dml_author_profile_build(tx,DML_PROFILE_MULTISET,DML_NODE_LITERAL,&bag,members,3,&multiset,&e));
  OK(dml_txn_commit(&tx,NULL));
  OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL));
  for (unsigned query = 0; query < 8; query++) {
    dml_buffer key = {0}; OK(dml_datum_encode(&(dml_datum_input){.kind = DML_DATUM_I64,
        .value.i64 = query >= 3 ? 42 : 0}, &key, NULL));
    allocation = operation_count = 0;
    dml_profile_datum_graph graph = {0}; dml_profile_sources sources = {0};
    if (query == 0) SERVICE(dml_profile_recognize(tx, &f->mixed, &r, &e));
    if (query == 1) SERVICE(dml_profile_provenance(tx, DML_REC_DAG, &f->mixed, (dml_bytes){key.data,key.len}, false, &r, &e));
    if (query == 2) SERVICE(dml_profile_datums(tx, &f->error, &graph, &e));
    if (query == 3) SERVICE(dml_profile_recognize(tx, &f->insertion, &r, &e));
    if (query == 4) SERVICE(dml_profile_provenance(tx, DML_REC_DAG, &f->insertion, (dml_bytes){key.data,key.len}, false, &r, &e));
    if (query == 5) SERVICE(dml_profile_members(tx, DML_REC_DAG, &f->mixed, &sources, &e));
    if (query == 6) SERVICE(dml_profile_members(tx, DML_REC_DAG, &f->insertion, &sources, &e));
    if (query == 7) SERVICE(dml_profile_members(tx, DML_REC_NODE, &multiset.node_id, &sources, &e));
    size_t allocations = allocation, operations = operation_count;
    dml_profile_result_free(&r); dml_profile_datum_graph_free(&graph); dml_profile_sources_free(&sources);
    for (unsigned mode = 0; mode < 2; mode++) {
      size_t count = mode == 0 ? allocations : operations;
      for (size_t i = 1; i <= count; i++) {
        allocation = operation_count = 0; fail_allocation = mode == 0 ? i : 0; fail_operation = mode == 1 ? i : 0;
        dml_service_code code;
        if (query == 0) code = dml_profile_recognize(tx, &f->mixed, &r, &e);
        else if (query == 1) code = dml_profile_provenance(tx, DML_REC_DAG, &f->mixed, (dml_bytes){key.data,key.len}, false, &r, &e);
        else if (query == 2) code = dml_profile_datums(tx, &f->error, &graph, &e);
        else if (query == 3) code = dml_profile_recognize(tx, &f->insertion, &r, &e);
        else if (query == 4) code = dml_profile_provenance(tx, DML_REC_DAG, &f->insertion, (dml_bytes){key.data,key.len}, false, &r, &e);
        else code = dml_profile_members(tx, query == 7 ? DML_REC_NODE : DML_REC_DAG,
            query == 7 ? &multiset.node_id : query == 5 ? &f->mixed : &f->insertion, &sources, &e);
        if (code != DML_SERVICE_RESOURCE_ERROR || !empty_result(&r) || graph.items != NULL || graph.count != 0 || sources.items || sources.count)
          fprintf(stderr,"fault query=%u mode=%u at=%zu/%zu code=%s stage=%s detail=%s\n",query,mode,i,count,dml_service_code_name(code),e.stage,e.detail);
        CHECK(code == DML_SERVICE_RESOURCE_ERROR && empty_result(&r) && graph.items == NULL && graph.count == 0 && !sources.items && !sources.count);
      }
    }
    fail_allocation = fail_operation = 0; dml_buffer_free(&key);
  }
  CHECK(dml_profile_recognize(NULL, &f->mixed, &r, &e) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_profile_recognize(tx, NULL, &r, &e) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_profile_recognize(tx, &f->mixed, NULL, &e) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_profile_recognize(tx, &f->mixed, &r, (dml_service_error *)&r) == DML_SERVICE_INVALID_ARGUMENT && empty_result(&r));
  CHECK(dml_profile_recognize(tx, &f->mixed, (dml_profile_result *)&f->mixed, &e) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_profile_recognize(tx, &f->mixed, (dml_profile_result *)tx, &e) == DML_SERVICE_INVALID_ARGUMENT);
  r.binding_count = 1; CHECK(dml_profile_recognize(tx, &f->mixed, &r, &e) == DML_SERVICE_INVALID_ARGUMENT && r.binding_count == 1); r = (dml_profile_result){0};
  dml_buffer container = {0}, selector = {0};
  OK(dml_txn_get_datum(tx, &f->list, &container, NULL)); OK(dml_txn_get_datum(tx, &f->index, &selector, NULL));
  dml_profile_selection selected = {0};
  SERVICE(dml_profile_select((dml_bytes){container.data,container.len}, (dml_bytes){selector.data,selector.len}, false, &selected, &e));
  CHECK(same(selected.id, f->scalar));
  CHECK(dml_profile_select((dml_bytes){container.data,container.len}, (dml_bytes){selector.data,selector.len}, false, &selected, &e) == DML_SERVICE_INVALID_ARGUMENT);
  selected = (dml_profile_selection){0};
  CHECK(dml_profile_select((dml_bytes){container.data,container.len}, B("bad"), false, &selected, &e) == DML_SERVICE_INTEGRITY_ERROR);
  CHECK(dml_profile_select((dml_bytes){container.data,container.len}, (dml_bytes){selector.data,selector.len}, false,
      &selected, (dml_service_error *)&selected) == DML_SERVICE_INVALID_ARGUMENT);
  dml_buffer_free(&container); dml_buffer_free(&selector);
  /* Synthetic cycle seam is test-only; ordinary lookup verifies content IDs. */
  cycle_node = f->scalar_node;
  OK(dml_object_encode(&(dml_object_input){.type = DML_REC_NODE,
      .value.node = {DML_NODE_SUBDAG, f->collections[0]}}, &cycle_bytes, NULL));
  CHECK(dml_profile_recognize(tx, &f->collections[0], &r, &e) == DML_SERVICE_INTEGRITY_ERROR && empty_result(&r));
  dml_buffer_free(&cycle_bytes); dml_txn_abort(&tx);
  /* Near profiles never reserve user binding names. */
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  dml_object_id root = node(tx, DML_NODE_LITERAL, f->list), good_role = role(tx, DML_PROFILE_LIST);
  dml_dag_binding fields[] = {{B("role"),good_role},{B("value"),root},{B("member.0"),f->scalar_node},{B("extra"),f->scalar_node}};
  dml_object_id near[4]; near[0] = dag(tx,root,fields,4); near[1] = dag(tx,root,fields,2);
  fields[0].node = f->scalar_node; near[2] = dag(tx,root,fields,3);
  fields[0].node = good_role; fields[2].node = f->error_data; near[3] = dag(tx,root,fields,3);
  OK(dml_txn_commit(&tx,NULL)); OK(dml_txn_begin(repo,DML_TXN_READ,&tx,NULL));
  for (unsigned i=0;i<4;i++) { SERVICE(dml_profile_recognize(tx,&near[i],&r,&e)); CHECK(r.classification == DML_PROFILE_ORDINARY && r.role == DML_PROFILE_NONE); dml_profile_result_free(&r); }
  dml_txn_abort(&tx);
  /* Native ERROR-node target integrity is stricter than generic packed shape. */
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&tx,NULL));
  dml_buffer invalid_node={0}; dml_object_id invalid_id;
  OK(dml_object_encode(&(dml_object_input){.type=DML_REC_NODE,.value.node={DML_NODE_ERROR,f->scalar}},&invalid_node,NULL));
  OK(dml_object_id_compute(invalid_node.data,invalid_node.len,&invalid_id,NULL));
  OK(dml_txn_store_validated_object(tx,DML_REC_NODE,&invalid_id,(dml_bytes){invalid_node.data,invalid_node.len},NULL));
  OK(dml_txn_commit(&tx,NULL)); dml_buffer_free(&invalid_node);
  OK(dml_txn_begin(repo,DML_TXN_READ,&tx,NULL));
  CHECK(dml_profile_resolve(tx,DML_REC_NODE,&invalid_id,&r,&e)==DML_SERVICE_INTEGRITY_ERROR && e.cause==DML_INVALID_KIND && empty_result(&r));
  dml_profile_datum_graph dirty={.count=1};
  CHECK(dml_profile_datums(tx,&f->scalar,&dirty,&e)==DML_SERVICE_INVALID_ARGUMENT && dirty.count==1);
  dirty=(dml_profile_datum_graph){0};
  CHECK(dml_profile_datums(tx,&f->scalar,&dirty,(dml_service_error *)&dirty)==DML_SERVICE_INVALID_ARGUMENT && dirty.items==NULL);
  dml_profile_sources sources={0};
  CHECK(dml_profile_members(tx,DML_REC_NODE,&f->scalar_node,&sources,&e)==DML_SERVICE_UNSUPPORTED_PROFILE && !sources.items && !sources.count);
  CHECK(dml_profile_members(tx,DML_REC_DAG,&f->wip,&sources,&e)==DML_SERVICE_UNSUPPORTED_PROFILE && !sources.items && !sources.count);
  CHECK(dml_profile_members(tx,DML_REC_DAG,&f->mixed,&sources,(dml_service_error *)&sources)==DML_SERVICE_INVALID_ARGUMENT && !sources.items && !sources.count);
  sources.count=1;
  CHECK(dml_profile_members(tx,DML_REC_DAG,&f->mixed,&sources,&e)==DML_SERVICE_INVALID_ARGUMENT && sources.count==1);
  sources=(dml_profile_sources){0};
  dml_txn_abort(&tx);
  /* Missing required dependencies and malformed packed records fail closed,
   * including unused edges in an otherwise ordinary DAG. Restore each row. */
  dml_object_id targets[] = {f->scalar, f->key};
  for (unsigned mode=0;mode<2;mode++) {
    OK(dml_txn_begin(repo,DML_TXN_READ,&tx,NULL)); dml_buffer original={0};
    OK(dml_txn_get_datum(tx,&targets[mode],&original,NULL)); dml_txn_abort(&tx);
    char hex[33], key[48]; OK(dml_object_id_format(&targets[mode],hex,NULL));
    int len=snprintf(key,sizeof(key),"objects/datums/%s",hex); MDB_val k={(size_t)len,key}, v={1,"x"};
    OK(dml_txn_begin(repo,DML_TXN_WRITE,&tx,NULL));
    if (mode==0) OK(dml_txn_delete_scanned_object(tx,DML_REC_DATUM,&targets[mode],NULL));
    else CHECK(mdb_put(tx->native,tx->repo->dbi,&k,&v,0)==0);
    OK(dml_txn_commit(&tx,NULL)); OK(dml_txn_begin(repo,DML_TXN_READ,&tx,NULL));
    CHECK(dml_profile_recognize(tx,&f->collections[mode==0?0:2],&r,&e)==DML_SERVICE_INTEGRITY_ERROR && empty_result(&r));
    dml_txn_abort(&tx); OK(dml_txn_begin(repo,DML_TXN_WRITE,&tx,NULL));
    if(mode==1) CHECK(mdb_del(tx->native,tx->repo->dbi,&k,NULL)==0);
    dml_object_id restored; OK(dml_txn_put_datum(tx,original.data,original.len,&restored,NULL));
    CHECK(same(restored,targets[mode])); OK(dml_txn_commit(&tx,NULL)); dml_buffer_free(&original);
  }
}
