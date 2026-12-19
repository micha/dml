#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <dml/author.h>
#include "../src/repo_storage.h"
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"author_wip:%d: %s\n",__LINE__,#x); exit(1); } } while (0)
#define OK(x) CHECK((x)==DML_OK)
#define SERVICE(x) do { dml_service_code c_=(x); if (c_!=DML_SERVICE_OK) fprintf(stderr,"%s %s: %s\n",dml_service_code_name(c_),e.stage,e.detail); CHECK(c_==DML_SERVICE_OK); } while (0)
#define B(s) ((dml_bytes){(const uint8_t *)(s),sizeof(s)-1})
static size_t allocations,fail_allocation,operations,fail_operation,writes,fail_write,scratch_work;
int dml_author_wip_scratch_get(MDB_txn *t,MDB_dbi d,MDB_val *k,MDB_val *v) {
  scratch_work++; return mdb_get(t,d,k,v);
}
int dml_author_wip_scratch_put(MDB_txn *t,MDB_dbi d,MDB_val *k,MDB_val *v,unsigned f) {
  scratch_work++; return mdb_put(t,d,k,v,f);
}
static dml_status failure=DML_MAP_FULL;
static bool fail_commit;
void *dml_author_wip_malloc(size_t n) { return ++allocations==fail_allocation?NULL:malloc(n); }
void *dml_author_wip_calloc(size_t n,size_t m) { return ++allocations==fail_allocation?NULL:calloc(n,m); }
void *dml_author_wip_realloc(void *p,size_t n) { return ++allocations==fail_allocation?NULL:realloc(p,n); }
static dml_status fault(dml_error *e,bool write) {
  dml_status s=DML_OK;
  if (++operations==fail_operation) s=DML_OUT_OF_MEMORY;
  if (write && ++writes==fail_write) s=failure;
  if (s!=DML_OK && e) *e=(dml_error){.code=s,.native_code=s==DML_MAP_FULL?MDB_MAP_FULL:s==DML_STORAGE_ERROR?EIO:0};
  return s;
}
dml_status dml_author_wip_datum_encode(const dml_datum_input *v,dml_buffer *b,dml_error *e) { dml_status s=fault(e,false); return s==DML_OK?dml_datum_encode(v,b,e):s; }
dml_status dml_author_wip_object_encode(const dml_object_input *v,dml_buffer *b,dml_error *e) { dml_status s=fault(e,false); return s==DML_OK?dml_object_encode(v,b,e):s; }
dml_status dml_author_wip_put_datum(dml_txn *t,const uint8_t *b,size_t n,dml_object_id *out,dml_error *e) { dml_status s=fault(e,true); return s==DML_OK?dml_txn_put_datum(t,b,n,out,e):s; }
dml_status dml_author_wip_put_object(dml_txn *t,dml_record_type k,const uint8_t *b,size_t n,dml_object_id *out,dml_error *e) { dml_status s=fault(e,true); return s==DML_OK?dml_txn_put_object(t,k,b,n,out,e):s; }
dml_status dml_author_wip_update(dml_txn *t,dml_ref_kind k,dml_bytes n,const dml_object_id *id,const dml_ref_expected *x,dml_error *e) { dml_status s=fault(e,true); return s==DML_OK?dml_txn_ref_update_expected(t,k,n,id,x,e):s; }
int dml_author_wip_repo_commit(MDB_txn *t) { if (fail_commit) { fail_commit=false; mdb_txn_abort(t); return EIO; } return mdb_txn_commit(t); }
static bool same(dml_object_id a,dml_object_id b) { return !memcmp(&a,&b,sizeof(a)); }
static dml_object_id object(dml_txn *t,dml_object_input in) {
  dml_buffer b={0}; dml_object_id id; OK(dml_object_encode(&in,&b,NULL)); OK(dml_txn_put_object(t,in.type,b.data,b.len,&id,NULL)); dml_buffer_free(&b); return id;
}
static dml_author_nodes_plan *literal(int64_t value) {
  dml_service_error e={0}; dml_author_plan *datum=NULL;
  dml_author_value v={.kind=DML_AUTHOR_SCALAR,.value.scalar={.kind=DML_DATUM_I64,.value.i64=value}};
  SERVICE(dml_author_plan_create(&v,1,0,&datum,&e));
  dml_author_node n={.kind=DML_AUTHOR_NODE_DATUM,.target=*dml_author_plan_root(datum),.node_kind=DML_NODE_LITERAL};
  dml_author_nodes_plan *p=NULL; SERVICE(dml_author_nodes_plan_create(&n,1,0,(const dml_author_plan *const *)&datum,1,&p,&e));
  dml_author_plan_free(datum); return p;
}
static dml_author_nodes_plan *collection(void) {
  dml_service_error e={0}; dml_author_plan *datum=NULL;
  size_t members[]={0}; dml_author_value v[]={
    {.kind=DML_AUTHOR_SCALAR,.value.scalar={.kind=DML_DATUM_I64,.value.i64=10}},
    {.kind=DML_AUTHOR_LIST,.value.children={members,1}}
  };
  SERVICE(dml_author_plan_create(v,2,1,&datum,&e));
  dml_author_node nodes[]={
    {.kind=DML_AUTHOR_NODE_DATUM,.target=*dml_author_plan_value_id(datum,0),.node_kind=DML_NODE_LITERAL},
    {.kind=DML_AUTHOR_NODE_PROFILE,.target=*dml_author_plan_root(datum),.node_kind=DML_NODE_LITERAL,.role=DML_PROFILE_LIST,.sources=members,.source_count=1}
  };
  dml_author_nodes_plan *p=NULL; SERVICE(dml_author_nodes_plan_create(nodes,2,1,(const dml_author_plan *const *)&datum,1,&p,&e));
  dml_author_plan_free(datum); return p;
}
static void pure(void) {
  dml_service_error e={0}; size_t child[]={0};
  dml_author_node n={.kind=DML_AUTHOR_NODE_PROFILE,.node_kind=DML_NODE_LITERAL,.role=DML_PROFILE_LIST,.sources=child,.source_count=1};
  dml_author_nodes_plan *p=NULL;
  CHECK(dml_author_nodes_plan_create(&n,1,0,NULL,0,&p,&e)==DML_SERVICE_INVALID_ARGUMENT && !p);
  child[0]=1; CHECK(dml_author_nodes_plan_create(&n,1,0,NULL,0,&p,&e)==DML_SERVICE_INVALID_ARGUMENT && !p);
  n.role=DML_PROFILE_WIP; CHECK(dml_author_nodes_plan_create(&n,1,0,NULL,0,&p,&e)==DML_SERVICE_INVALID_ARGUMENT && !p);
  CHECK(dml_author_nodes_plan_create(&n,SIZE_MAX,0,NULL,0,&p,NULL)==DML_SERVICE_INVALID_BOUNDS && !p);
  dml_author_node alias[8]={{0}},original[8]; memcpy(original,alias,sizeof(alias));
  CHECK(dml_author_nodes_plan_create(alias,SIZE_MAX,0,NULL,0,&p,(dml_service_error *)&alias[1])==DML_SERVICE_INVALID_ARGUMENT && !p && !memcmp(alias,original,sizeof(alias)));
  CHECK(dml_author_nodes_plan_create(&n,1,0,NULL,0,&p,(dml_service_error *)&p)==DML_SERVICE_INVALID_ARGUMENT && !p);
  dml_author_node unused[2]={{.kind=DML_AUTHOR_NODE_STORED},{.kind=DML_AUTHOR_NODE_STORED}};
  CHECK(dml_author_nodes_plan_create(unused,2,0,NULL,0,&p,&e)==DML_SERVICE_INVALID_ARGUMENT && !p);
  size_t roots[]={0,1};
  SERVICE(dml_author_nodes_plan_create_many(unused,2,roots,2,NULL,0,&p,&e));
  dml_author_nodes_plan_free(p); p=NULL;
  CHECK(dml_author_nodes_plan_create_many(unused,2,roots,1,NULL,0,&p,&e)==DML_SERVICE_INVALID_ARGUMENT && !p);
  CHECK(dml_author_nodes_plan_create_many(unused,2,NULL,2,NULL,0,&p,&e)==DML_SERVICE_INVALID_ARGUMENT && !p);
  CHECK(dml_author_nodes_plan_create_many(unused,2,roots,0,NULL,0,&p,&e)==DML_SERVICE_INVALID_ARGUMENT && !p);
  roots[1]=2;
  CHECK(dml_author_nodes_plan_create_many(unused,2,roots,2,NULL,0,&p,&e)==DML_SERVICE_INVALID_ARGUMENT && !p);
  roots[1]=1;
  CHECK(dml_author_nodes_plan_create_many(unused,2,roots,SIZE_MAX,NULL,0,&p,NULL)==DML_SERVICE_INVALID_BOUNDS && !p);
  CHECK(dml_author_nodes_plan_create_many(unused,2,roots,2,NULL,0,(dml_author_nodes_plan **)roots,&e)==DML_SERVICE_INVALID_ARGUMENT && !p);
  /* Every pure staged-plan allocation, including copied datum bytes. */
  dml_author_plan *datum=NULL; dml_author_value v={.kind=DML_AUTHOR_SCALAR,.value.scalar={.kind=DML_DATUM_NULL}};
  SERVICE(dml_author_plan_create(&v,1,0,&datum,&e));
  n=(dml_author_node){.kind=DML_AUTHOR_NODE_DATUM,.target=*dml_author_plan_root(datum),.node_kind=DML_NODE_LITERAL};
  allocations=0; SERVICE(dml_author_nodes_plan_create(&n,1,0,(const dml_author_plan *const *)&datum,1,&p,&e));
  size_t total=allocations; dml_author_nodes_plan_free(p);
  for (size_t i=1;i<=total;i++) {
    allocations=0; fail_allocation=i; p=NULL;
    CHECK(dml_author_nodes_plan_create(&n,1,0,(const dml_author_plan *const *)&datum,1,&p,&e)==DML_SERVICE_RESOURCE_ERROR && !p);
  }
  fail_allocation=0; dml_author_plan_free(datum);
}
static dml_object_id initialize(dml_repo *repo) {
  dml_txn *t=NULL; OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL));
  dml_object_id tree=object(t,(dml_object_input){.type=DML_REC_TREE});
  dml_object_id base=object(t,(dml_object_input){.type=DML_REC_COMMIT,.value.commit.tree=tree});
  OK(dml_txn_ref_create(t,B("main"),&base,NULL)); OK(dml_txn_commit(&t,NULL)); return base;
}
static dml_author_capture *capture(dml_repo *repo,dml_object_id base) {
  dml_service_error e={0}; dml_txn *t=NULL; dml_author_capture *p=NULL;
  OK(dml_txn_begin(repo,DML_TXN_READ,&t,NULL)); allocations=0;
  SERVICE(dml_author_capture_create(t,B("main"),&base,B("result"),B("wip"),&p,&e));
  size_t total=allocations; dml_author_capture_free(p); p=NULL;
  for (size_t i=1;i<=total;i++) {
    allocations=0; fail_allocation=i;
    CHECK(dml_author_capture_create(t,B("main"),&base,B("result"),B("wip"),&p,&e)==DML_SERVICE_RESOURCE_ERROR && !p && !t->poisoned);
  }
  fail_allocation=0; SERVICE(dml_author_capture_create(t,B("main"),&base,B("result"),B("wip"),&p,&e));
  dml_txn_abort(&t); return p;
}
static void expect_ref(dml_repo *repo,dml_ref_kind kind,dml_bytes name_,const dml_object_id *id) {
  dml_txn *t=NULL; dml_ref_expected value={0}; OK(dml_txn_begin(repo,DML_TXN_READ,&t,NULL));
  OK(dml_txn_ref_read_raw(t,kind,NULL,name_,&value.present,&value.id,NULL)); CHECK(value.present==(id!=NULL)); if (id) CHECK(same(value.id,*id)); dml_txn_abort(&t);
}
static void wip_parent(dml_repo *repo,dml_author_capture *p,dml_object_id base) {
  dml_txn *t=NULL; dml_buffer b={0}; dml_object_view view; dml_object_id parent;
  OK(dml_txn_begin(repo,DML_TXN_READ,&t,NULL));
  OK(dml_txn_get_object(t,DML_REC_COMMIT,dml_author_capture_wip(p),&b,NULL)); OK(dml_object_decode(b.data,b.len,&view,NULL));
  CHECK(view.count==1); OK(dml_object_view_parent(&view,0,&parent,NULL)); CHECK(same(parent,base)); dml_buffer_free(&b); dml_txn_abort(&t);
}
static dml_buffer snapshot(dml_repo *repo) {
  dml_txn *t=NULL; MDB_cursor *cursor=NULL; MDB_val key,value; dml_buffer bytes={0};
  OK(dml_txn_begin(repo,DML_TXN_READ,&t,NULL)); CHECK(mdb_cursor_open(t->native,t->repo->dbi,&cursor)==MDB_SUCCESS);
  int code=mdb_cursor_get(cursor,&key,&value,MDB_FIRST);
  while (code==MDB_SUCCESS) {
    size_t add=2*sizeof(size_t)+key.mv_size+value.mv_size;
    uint8_t *copy=realloc(bytes.data,bytes.len+add); CHECK(copy); bytes.data=copy;
    uint8_t *end=copy+bytes.len;
    memcpy(end,&key.mv_size,sizeof(size_t)); end+=sizeof(size_t);
    memcpy(end,&value.mv_size,sizeof(size_t)); end+=sizeof(size_t);
    memcpy(end,key.mv_data,key.mv_size); end+=key.mv_size; memcpy(end,value.mv_data,value.mv_size);
    bytes.len+=add; code=mdb_cursor_get(cursor,&key,&value,MDB_NEXT);
  }
  CHECK(code==MDB_NOTFOUND); mdb_cursor_close(cursor); dml_txn_abort(&t); return bytes;
}
static void unchanged(dml_repo *repo,const dml_buffer *before) {
  dml_buffer after=snapshot(repo); CHECK(after.len==before->len && !memcmp(after.data,before->data,before->len)); dml_buffer_free(&after);
}
static void faults(dml_repo *repo,dml_author_capture *p,dml_author_nodes_plan *nodes,bool start) {
  dml_service_error e={0}; dml_txn *t=NULL; dml_author_capture *next=NULL; dml_author_nodes_result result={0};
  dml_bytes binding=B("value"); dml_buffer before=snapshot(repo);
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)); allocations=operations=writes=0;
  SERVICE(start?dml_author_wip_start(t,p,&next,&e):dml_author_wip_append(t,p,nodes,&binding,&next,&result,&e));
  size_t na=allocations,no=operations,nw=writes;
  dml_txn_abort(&t); dml_author_capture_free(next); dml_author_nodes_result_free(&result); next=NULL;
  for (unsigned mode=0;mode<4;mode++) for (size_t i=1;i<=(mode>=2?nw:mode?no:na);i++) {
    OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)); allocations=operations=writes=0;
    fail_allocation=mode==0?i:0; fail_operation=mode==1?i:0; fail_write=mode>=2?i:0;
    failure=mode==3?DML_STORAGE_ERROR:DML_MAP_FULL;
    dml_service_code code=start?dml_author_wip_start(t,p,&next,&e):dml_author_wip_append(t,p,nodes,&binding,&next,&result,&e);
    if (code!=(mode==3?DML_SERVICE_CORE_ERROR:DML_SERVICE_RESOURCE_ERROR)) fprintf(stderr,"fault start=%d mode=%u slot=%zu stage=%s detail=%s code=%s\n",start,mode,i,e.stage,e.detail,dml_service_code_name(code));
    CHECK(code==(mode==3?DML_SERVICE_CORE_ERROR:DML_SERVICE_RESOURCE_ERROR) && !next && !result.ids && !result.count && t->poisoned);
    if (mode>=2) CHECK(e.cause==failure && e.native_code==(mode==3?EIO:MDB_MAP_FULL));
    fail_allocation=fail_operation=fail_write=0;
    CHECK(dml_txn_commit(&t,NULL)==DML_INVALID_STATE && !t);
    expect_ref(repo,DML_REF_INDEX,B("wip"),dml_author_capture_wip(p)); unchanged(repo,&before);
  }
  /* A successfully returned successor is provisional until caller commit. */
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL));
  SERVICE(start?dml_author_wip_start(t,p,&next,&e):dml_author_wip_append(t,p,nodes,&binding,&next,&result,&e));
  fail_commit=true; CHECK(dml_txn_commit(&t,NULL)==DML_STORAGE_ERROR && !t);
  expect_ref(repo,DML_REF_INDEX,B("wip"),dml_author_capture_wip(p));
  dml_author_capture_free(next); dml_author_nodes_result_free(&result);
  unchanged(repo,&before); dml_buffer_free(&before);
}
static void argument_checks(dml_repo *repo,const dml_author_capture *capture_,const dml_author_nodes_plan *nodes) {
  dml_service_error e={0}; dml_txn *t=NULL; dml_buffer before=snapshot(repo);
  for (unsigned operation=0;operation<10;operation++) {
    dml_author_capture *next=NULL; dml_author_nodes_result result={0};
    if (operation==1 || operation==7) result.count=17;
    if (operation==4 || operation==8) next=(dml_author_capture *)capture_;
    OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)); dml_service_code code;
    switch (operation) {
      case 0: code=dml_author_nodes_write(t,nodes,NULL,&e); break;
      case 1: code=dml_author_nodes_write(t,nodes,&result,&e); break;
      case 2: code=dml_author_wip_start(t,NULL,&next,&e); break;
      case 3: code=dml_author_wip_start(t,capture_,NULL,&e); break;
      case 4: code=dml_author_wip_start(t,capture_,&next,&e); break;
      case 5: code=dml_author_wip_append(t,capture_,nodes,NULL,NULL,&result,&e); break;
      case 6: code=dml_author_wip_append(t,capture_,nodes,NULL,&next,NULL,&e); break;
      case 7: code=dml_author_wip_append(t,capture_,nodes,NULL,&next,&result,&e); break;
      case 8: code=dml_author_wip_append(t,capture_,nodes,NULL,&next,&result,&e); break;
      default: code=dml_author_nodes_write(t,NULL,&result,&e); break;
    }
    CHECK(code==DML_SERVICE_INVALID_ARGUMENT && t->poisoned && !result.ids);
    CHECK(result.count==(operation==1 || operation==7?17:0));
    CHECK(next==(operation==4 || operation==8?capture_:NULL));
    CHECK(dml_txn_commit(&t,NULL)==DML_INVALID_STATE && !t); unchanged(repo,&before);
  }
  dml_author_capture *next=NULL; dml_author_nodes_result result={0};
  CHECK(dml_author_wip_start(NULL,capture_,&next,&e)==DML_SERVICE_INVALID_ARGUMENT && !next);
  CHECK(dml_author_nodes_write(NULL,nodes,&result,&e)==DML_SERVICE_INVALID_ARGUMENT && !result.ids);
  CHECK(dml_author_wip_append(NULL,capture_,nodes,NULL,&next,&result,&e)==DML_SERVICE_INVALID_ARGUMENT && !next && !result.ids);
  dml_buffer_free(&before);
}
static void combined_order_checks(dml_repo *repo) {
  dml_service_error e={0}; dml_author_plan *scalar=NULL,*list=NULL;
  dml_author_value value={.kind=DML_AUTHOR_SCALAR,.value.scalar={.kind=DML_DATUM_I64,.value.i64=1234}};
  SERVICE(dml_author_plan_create(&value,1,0,&scalar,&e));
  size_t child[]={0}; dml_author_value values[]={
    {.kind=DML_AUTHOR_ID,.value.id=*dml_author_plan_root(scalar)},
    {.kind=DML_AUTHOR_LIST,.value.children={child,1}}
  };
  SERVICE(dml_author_plan_create(values,2,1,&list,&e));
  dml_author_node row={.kind=DML_AUTHOR_NODE_DATUM,.target=*dml_author_plan_root(list),.node_kind=DML_NODE_LITERAL};
  for (unsigned reverse=0;reverse<2;reverse++) {
    const dml_author_plan *plans[]={reverse?scalar:list,reverse?list:scalar,list};
    dml_author_nodes_plan *nodes=NULL; SERVICE(dml_author_nodes_plan_create(&row,1,0,plans,3,&nodes,&e));
    dml_txn *t=NULL; dml_author_nodes_result result={0};
    OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)); SERVICE(dml_author_nodes_write(t,nodes,&result,&e));
    /* Abort each success so the other order cannot rely on stored dependencies. */
    dml_txn_abort(&t); dml_author_nodes_result_free(&result); dml_author_nodes_plan_free(nodes);
  }
  dml_author_plan_free(scalar); dml_author_plan_free(list);
}
static void external_checks(dml_repo *repo) {
  dml_service_error e={0}; dml_author_plan *external=NULL,*error_plan=NULL,*scalar=NULL;
  dml_author_value absent={.kind=DML_AUTHOR_ID,.value.id={{0xff}}};
  SERVICE(dml_author_plan_create(&absent,1,0,&external,&e));
  dml_author_node node_={.kind=DML_AUTHOR_NODE_DATUM,.target=*dml_author_plan_root(external),.node_kind=DML_NODE_LITERAL};
  dml_author_nodes_plan *nodes=NULL; dml_author_nodes_result result={0}; dml_txn *t=NULL;
  SERVICE(dml_author_nodes_plan_create(&node_,1,0,(const dml_author_plan *const *)&external,1,&nodes,&e));
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)); writes=0;
  CHECK(dml_author_nodes_write(t,nodes,&result,&e)==DML_SERVICE_NOT_FOUND && !result.ids && !writes && t->poisoned); dml_txn_abort(&t);
  dml_author_nodes_plan_free(nodes); nodes=NULL; dml_author_plan_free(external);
  dml_author_value value={.kind=DML_AUTHOR_SCALAR,.value.scalar={.kind=DML_DATUM_I64,.value.i64=99}};
  SERVICE(dml_author_plan_create(&value,1,0,&scalar,&e));
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)); dml_object_id id={{0}};
  SERVICE(dml_author_plan_write(t,scalar,&id,&e)); OK(dml_txn_commit(&t,NULL));
  dml_author_value error_values[]={
    {.kind=DML_AUTHOR_ID,.value.id=id},
    {.kind=DML_AUTHOR_ERROR,.value.error={B("type"),B("message"),B(""),0,DML_AUTHOR_ABSENT}}
  };
  SERVICE(dml_author_plan_create(error_values,2,1,&error_plan,&e));
  node_.target=*dml_author_plan_root(error_plan);
  SERVICE(dml_author_nodes_plan_create(&node_,1,0,(const dml_author_plan *const *)&error_plan,1,&nodes,&e));
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)); writes=0;
  CHECK(dml_author_nodes_write(t,nodes,&result,&e)==DML_SERVICE_INVALID_ARGUMENT && !result.ids && !writes && t->poisoned); dml_txn_abort(&t);
  dml_author_nodes_plan_free(nodes); nodes=NULL;
  const dml_author_plan *both[]={scalar,error_plan};
  CHECK(dml_author_nodes_plan_create(&node_,1,0,both,2,&nodes,&e)==DML_SERVICE_INVALID_ARGUMENT && !nodes);
  /* Correct packed source copied by plan remains valid after source plan free. */
  node_.target=*dml_author_plan_root(scalar);
  SERVICE(dml_author_nodes_plan_create(&node_,1,0,(const dml_author_plan *const *)&scalar,1,&nodes,&e));
  dml_author_plan_free(scalar); dml_author_plan_free(error_plan);
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)); SERVICE(dml_author_nodes_write(t,nodes,&result,&e)); dml_txn_abort(&t);
  dml_author_nodes_result_free(&result); dml_author_nodes_plan_free(nodes);
}
static void writer(dml_repo *repo,dml_repo *other,dml_object_id base) {
  dml_service_error e={0}; dml_author_capture *p=capture(repo,base),*started=NULL,*next=NULL;
  dml_author_nodes_plan *nodes=collection(),*one=literal(1),*two=literal(2); dml_author_nodes_result result={0};
  dml_txn *t=NULL; dml_bytes binding=B("value");
  argument_checks(repo,p,nodes); faults(repo,p,nodes,true);
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)); SERVICE(dml_author_wip_start(t,p,&started,&e)); OK(dml_txn_commit(&t,NULL));
  CHECK(!dml_author_capture_wip(p)); wip_parent(repo,started,base); faults(repo,started,nodes,false);
  /* Anonymous append and overwritten bindings retain every authored identity. */
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)); SERVICE(dml_author_wip_append(t,started,one,NULL,&next,&result,&e)); OK(dml_txn_commit(&t,NULL));
  dml_object_id anonymous=result.root; dml_author_nodes_result_free(&result); dml_author_capture_free(started); started=next; next=NULL;
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)); SERVICE(dml_author_wip_append(t,started,two,&binding,&next,&result,&e)); OK(dml_txn_commit(&t,NULL));
  dml_object_id overwritten=result.root; dml_author_nodes_result_free(&result); dml_author_capture_free(started); started=next; next=NULL;
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)); SERVICE(dml_author_wip_append(t,started,nodes,&binding,&next,&result,&e)); OK(dml_txn_commit(&t,NULL));
  size_t count=0; const dml_object_id *pins=dml_author_capture_pins(next,&count); CHECK(count==4);
  bool a=false,b=false; for (size_t i=0;i<count;i++) { a|=same(pins[i],anonymous); b|=same(pins[i],overwritten); }
  CHECK(a && b); const dml_dag_binding *fields=dml_author_capture_bindings(next,&count); CHECK(count==1 && same(fields[0].node,result.root));
  dml_author_nodes_result_free(&result); wip_parent(repo,next,base);
  /* Retention is durable storage reachability, not merely a getter report. */
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)); size_t removed=0;
  OK(dml_txn_collect_garbage(t,&removed,NULL)); OK(dml_txn_commit(&t,NULL));
  OK(dml_txn_begin(repo,DML_TXN_READ,&t,NULL)); dml_buffer retained={0};
  OK(dml_txn_get_object(t,DML_REC_NODE,&anonymous,&retained,NULL)); dml_buffer_free(&retained);
  OK(dml_txn_get_object(t,DML_REC_NODE,&overwritten,&retained,NULL)); dml_buffer_free(&retained);
  /* Extract a real WIP DAG and reject adopting it through the native API. */
  dml_object_view view; dml_tree_entry entry;
  OK(dml_txn_get_object(t,DML_REC_COMMIT,dml_author_capture_wip(next),&retained,NULL));
  OK(dml_object_decode(retained.data,retained.len,&view,NULL)); dml_object_id tree_id=view.reference; dml_buffer_free(&retained);
  OK(dml_txn_get_object(t,DML_REC_TREE,&tree_id,&retained,NULL));
  OK(dml_object_decode(retained.data,retained.len,&view,NULL)); OK(dml_object_view_entry(&view,0,&entry,NULL));
  dml_object_id wip_dag=entry.dag; dml_buffer_free(&retained); dml_txn_abort(&t);
  dml_author_node in_progress={.kind=DML_AUTHOR_NODE_DAG,.target=wip_dag}; dml_author_nodes_plan *wip_source=NULL;
  SERVICE(dml_author_nodes_plan_create(&in_progress,1,0,NULL,0,&wip_source,&e)); dml_author_capture *wip_rejected=NULL;
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL));
  CHECK(dml_author_wip_append(t,next,wip_source,NULL,&wip_rejected,&result,&e)==DML_SERVICE_UNSUPPORTED_PROFILE && !wip_rejected && !result.ids && t->poisoned);
  dml_txn_abort(&t); dml_author_nodes_plan_free(wip_source);
  /* Original stale capture guard wins even over a missing dependency. */
  dml_author_node missing={.kind=DML_AUTHOR_NODE_STORED}; dml_author_nodes_plan *bad=NULL;
  SERVICE(dml_author_nodes_plan_create(&missing,1,0,NULL,0,&bad,&e)); dml_author_capture *rejected=NULL;
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL));
  CHECK(dml_author_wip_append(t,started,bad,NULL,&rejected,&result,&e)==DML_SERVICE_CONFLICT && !rejected && !result.ids && t->poisoned);
  CHECK(!strcmp(e.stage,"author.index_guard")); dml_txn_abort(&t);
  OK(dml_txn_begin(other,DML_TXN_WRITE,&t,NULL));
  CHECK(dml_author_wip_append(t,next,bad,NULL,&rejected,&result,&e)==DML_SERVICE_INVALID_ARGUMENT && t->poisoned && !rejected); dml_txn_abort(&t);
  OK(dml_txn_begin(repo,DML_TXN_READ,&t,NULL));
  CHECK(dml_author_wip_append(t,next,bad,NULL,&rejected,&result,&e)==DML_SERVICE_INVALID_ARGUMENT && !t->poisoned); dml_txn_abort(&t);
  /* Error/output alias never clobbers result or capture data. */
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL));
  CHECK(dml_author_wip_append(t,next,bad,NULL,&rejected,&result,(dml_service_error *)&result)==DML_SERVICE_INVALID_ARGUMENT && !result.ids && !rejected && t->poisoned); dml_txn_abort(&t);
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL));
  CHECK(dml_author_wip_append(t,next,bad,NULL,&rejected,(dml_author_nodes_result *)dml_author_capture_base(next),&e)==DML_SERVICE_INVALID_ARGUMENT && same(*dml_author_capture_base(next),base) && t->poisoned); dml_txn_abort(&t);
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL));
  CHECK(dml_author_wip_append(t,next,bad,NULL,&rejected,(dml_author_nodes_result *)dml_author_capture_base(next),(dml_service_error *)dml_author_capture_base(next))==DML_SERVICE_INVALID_ARGUMENT && same(*dml_author_capture_base(next),base) && t->poisoned); dml_txn_abort(&t);
  /* Invalid profile and existing WIP sources reject native callers directly. */
  dml_author_value wrong_value={.kind=DML_AUTHOR_SCALAR,.value.scalar={.kind=DML_DATUM_I64,.value.i64=7}};
  dml_author_plan *wrong_datum=NULL; SERVICE(dml_author_plan_create(&wrong_value,1,0,&wrong_datum,&e));
  dml_author_node wrong={.kind=DML_AUTHOR_NODE_PROFILE,.target=*dml_author_plan_root(wrong_datum),.node_kind=DML_NODE_LITERAL,.role=DML_PROFILE_LIST};
  dml_author_nodes_plan *invalid_profile=NULL;
  SERVICE(dml_author_nodes_plan_create(&wrong,1,0,(const dml_author_plan *const *)&wrong_datum,1,&invalid_profile,&e)); dml_author_plan_free(wrong_datum);
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL));
  CHECK(dml_author_wip_append(t,next,invalid_profile,NULL,&rejected,&result,&e)==DML_SERVICE_UNSUPPORTED_PROFILE && !rejected && !result.ids && t->poisoned); dml_txn_abort(&t);
  /* Damaged raw INDEX shape wins over dependency access and poisons writer. */
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL));
  MDB_val key={sizeof("refs/index/wip")-1,(void *)"refs/index/wip"},damaged={1,(void *)"x"};
  CHECK(mdb_put(t->native,t->repo->dbi,&key,&damaged,0)==MDB_SUCCESS);
  CHECK(dml_author_wip_append(t,next,bad,NULL,&rejected,&result,&e)==DML_SERVICE_INTEGRITY_ERROR && !rejected && !result.ids && t->poisoned);
  dml_txn_abort(&t);
  /* Move HEAD; append must not adopt it and must reject before bad source. */
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL));
  dml_object_id tree=object(t,(dml_object_input){.type=DML_REC_TREE});
  dml_object_id moved=object(t,(dml_object_input){.type=DML_REC_COMMIT,.value.commit={tree,{&base,1}}});
  dml_ref_expected expected={.present=true,.id=base}; OK(dml_txn_ref_update_expected(t,DML_REF_HEAD,B("main"),&moved,&expected,NULL)); OK(dml_txn_commit(&t,NULL));
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL));
  CHECK(dml_author_wip_append(t,next,bad,NULL,&rejected,&result,&e)==DML_SERVICE_CONFLICT && !strcmp(e.stage,"author.head_guard") && !result.ids); dml_txn_abort(&t);
  expect_ref(repo,DML_REF_INDEX,B("wip"),dml_author_capture_wip(next));
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL));
  CHECK(mdb_put(t->native,t->repo->dbi,&key,&damaged,0)==MDB_SUCCESS);
  CHECK(dml_author_wip_append(t,next,bad,NULL,&rejected,&result,&e)==DML_SERVICE_INTEGRITY_ERROR && !strcmp(e.stage,"author.index_guard") && !result.ids);
  dml_txn_abort(&t);
  dml_author_nodes_plan_free(invalid_profile); dml_author_nodes_plan_free(bad);
  dml_author_capture_free(p); dml_author_capture_free(started); dml_author_capture_free(next);
  dml_author_nodes_plan_free(nodes); dml_author_nodes_plan_free(one); dml_author_nodes_plan_free(two);
}
static dml_object_id scale_datum(dml_txn *t,dml_datum_input input) {
  dml_buffer b={0}; dml_object_id id;
  OK(dml_datum_encode(&input,&b,NULL)); OK(dml_txn_put_datum(t,b.data,b.len,&id,NULL));
  dml_buffer_free(&b); return id;
}
static void projection_scale(dml_repo *repo) {
  size_t previous=0; dml_service_error e={0};
  for (size_t count=200;count<=600;count+=200) {
    dml_txn *t=NULL; OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL));
    dml_object_id value=scale_datum(t,(dml_datum_input){.kind=DML_DATUM_I64,.value.i64=42});
    dml_object_id source=object(t,(dml_object_input){.type=DML_REC_NODE,.value.node={DML_NODE_LITERAL,value}});
    dml_object_id *values=calloc(count,sizeof(*values)),*sources=calloc(count,sizeof(*sources));
    dml_author_node *rows=calloc(1+2*count,sizeof(*rows));
    size_t *roots=calloc(count,sizeof(*roots)),(*edges)[2]=calloc(count,sizeof(*edges));
    CHECK(values && sources && rows && roots && edges);
    for (size_t i=0;i<count;i++) { values[i]=value; sources[i]=source; }
    dml_object_id bag=scale_datum(t,(dml_datum_input){.kind=DML_DATUM_MULTISET,.value.ids={values,count}});
    dml_author_profile_result profile={0};
    SERVICE(dml_author_profile_build(t,DML_PROFILE_MULTISET,DML_NODE_LITERAL,&bag,sources,count,&profile,&e));
    rows[0]=(dml_author_node){.kind=DML_AUTHOR_NODE_STORED,.target=profile.node_id};
    for (size_t i=0;i<count;i++) {
      dml_object_id selector=scale_datum(t,(dml_datum_input){.kind=DML_DATUM_I64,.value.i64=(int64_t)i});
      rows[1+2*i]=(dml_author_node){.kind=DML_AUTHOR_NODE_DATUM,.target=selector,.node_kind=DML_NODE_LITERAL};
      edges[i][0]=0; edges[i][1]=1+2*i; roots[i]=2+2*i;
      rows[roots[i]]=(dml_author_node){.kind=DML_AUTHOR_NODE_PROFILE,.target=value,
        .node_kind=DML_NODE_LITERAL,.role=DML_PROFILE_MULTISET_GET,.sources=edges[i],.source_count=2};
    }
    dml_author_nodes_plan *plan=NULL;
    SERVICE(dml_author_nodes_plan_create_many(rows,1+2*count,roots,count,NULL,0,&plan,&e));
    scratch_work=0; dml_author_nodes_result result={0};
    SERVICE(dml_author_nodes_write(t,plan,&result,&e)); size_t work=scratch_work;
    CHECK(result.count==1+2*count && same(result.root,result.ids[roots[0]]));
    CHECK(work<count*500+1000);
    if (previous) CHECK(work<previous*3);
    printf("author_projection_forest count=%zu scratch_work=%zu\n",count,work); previous=work;
    dml_author_nodes_result_free(&result); dml_author_nodes_plan_free(plan); dml_txn_abort(&t);
    free(values); free(sources); free(rows); free(roots); free(edges);
  }
}
#include "author_finalize_cases.h"
int main(int argc,char **argv) {
  CHECK(argc==3); pure(); dml_repo *repo=NULL,*other=NULL; dml_repo_options o={.create=true,.map_size=16u*1024u*1024u};
  OK(dml_repo_open(argv[1],&o,&repo,NULL)); OK(dml_repo_open(argv[2],&o,&other,NULL));
  dml_object_id base=initialize(repo); (void)initialize(other); projection_scale(repo); combined_order_checks(repo); external_checks(repo); writer(repo,other,base); terminal_tests(repo,other);
  /* Captures survive close as copied values, but never bind a reopened handle. */
  dml_service_error e={0}; dml_txn *t=NULL; dml_author_capture *old=NULL,*next=NULL;
  OK(dml_txn_begin(repo,DML_TXN_READ,&t,NULL)); OK(dml_txn_ref_get(t,B("main"),&base,NULL));
  SERVICE(dml_author_capture_create(t,B("main"),&base,B("again"),B("new-index"),&old,&e)); dml_txn_abort(&t);
  OK(dml_repo_close(&repo,NULL)); OK(dml_repo_open(argv[1],&o,&repo,NULL));
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL));
  CHECK(dml_author_wip_start(t,old,&next,&e)==DML_SERVICE_INVALID_ARGUMENT && !next && t->poisoned); dml_txn_abort(&t);
  dml_author_capture_free(old); OK(dml_repo_close(&other,NULL)); OK(dml_repo_close(&repo,NULL));
  OK(dml_repo_open_readonly(argv[1],&repo,NULL));
  dml_author_nodes_plan *readonly_nodes=literal(5); dml_author_nodes_result readonly_result={0}; old=NULL;
  OK(dml_txn_begin(repo,DML_TXN_READ,&t,NULL));
  SERVICE(dml_author_capture_create(t,B("main"),&base,B("readonly"),B("readonly-index"),&old,&e));
  CHECK(dml_author_wip_start(t,old,&next,&e)==DML_SERVICE_INVALID_ARGUMENT && !next && !t->poisoned);
  CHECK(dml_author_nodes_write(t,readonly_nodes,&readonly_result,&e)==DML_SERVICE_INVALID_ARGUMENT && !readonly_result.ids && !t->poisoned);
  CHECK(dml_author_wip_append(t,old,readonly_nodes,NULL,&next,&readonly_result,&e)==DML_SERVICE_INVALID_ARGUMENT && !next && !readonly_result.ids && !t->poisoned);
  dml_txn_abort(&t); CHECK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)==DML_INVALID_STATE && !t);
  dml_author_capture_free(old); dml_author_nodes_plan_free(readonly_nodes); OK(dml_repo_close(&repo,NULL));
  puts("native captured authoring and terminal lifecycle: guards, siblings, retention, immutable rollback, allocation/write/commit faults passed"); return 0;
}
