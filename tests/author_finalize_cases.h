/* Included only by the instrumented native author subject's test driver. */
static dml_author_nodes_plan *failure_nodes(void) {
  dml_service_error e={0}; dml_author_plan *datum=NULL;
  dml_author_value value={.kind=DML_AUTHOR_ERROR,.value.error={B("Failure"),B("retained"),B("trace"),DML_AUTHOR_ABSENT,DML_AUTHOR_ABSENT}};
  SERVICE(dml_author_plan_create(&value,1,0,&datum,&e));
  dml_author_node node={.kind=DML_AUTHOR_NODE_DATUM,.target=*dml_author_plan_root(datum),.node_kind=DML_NODE_ERROR};
  dml_author_nodes_plan *plan=NULL;
  SERVICE(dml_author_nodes_plan_create(&node,1,0,(const dml_author_plan *const *)&datum,1,&plan,&e));
  dml_author_plan_free(datum); return plan;
}
static dml_service_code terminal_call(unsigned op,dml_txn *t,const dml_author_capture *p,
    const dml_author_nodes_plan *nodes,const dml_object_id *root,dml_author_capture **next,
    dml_author_result *out,dml_author_nodes_result *written,dml_service_error *e) {
  switch (op) {
    case 0: return dml_author_finalize(t,p,nodes,next,out,written,e);
    case 1: return dml_author_promote(t,p,root,next,out,e);
    case 2: return dml_author_abort(t,p,next,out,e);
    default: return dml_author_retain_error(t,p,nodes,next,out,written,e);
  }
}
static void terminal_faults(unsigned op,dml_repo *repo,dml_author_capture *p,
    dml_author_nodes_plan *nodes,dml_object_id root) {
  dml_service_error e={0}; dml_txn *t=NULL; dml_author_capture *next=NULL;
  dml_author_result out={0}; dml_author_nodes_result written={0};
  dml_buffer before=snapshot(repo);
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)); allocations=operations=writes=0;
  SERVICE(terminal_call(op,t,p,nodes,&root,&next,&out,&written,&e));
  size_t na=allocations,no=operations,nw=writes;
  dml_txn_abort(&t); dml_author_capture_free(next); next=NULL;
  dml_author_result_free(&out); dml_author_nodes_result_free(&written);
  for (unsigned mode=0;mode<4;mode++) for (size_t i=1;i<=(mode>=2?nw:mode?no:na);i++) {
    OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)); allocations=operations=writes=0;
    fail_allocation=mode==0?i:0; fail_operation=mode==1?i:0; fail_write=mode>=2?i:0;
    failure=mode==3?DML_STORAGE_ERROR:DML_MAP_FULL;
    dml_service_code code=terminal_call(op,t,p,nodes,&root,&next,&out,&written,&e);
    if (code!=(mode==3?DML_SERVICE_CORE_ERROR:DML_SERVICE_RESOURCE_ERROR))
      fprintf(stderr,"terminal fault op=%u mode=%u slot=%zu code=%s stage=%s detail=%s\n",op,mode,i,dml_service_code_name(code),e.stage,e.detail);
    CHECK(code==(mode==3?DML_SERVICE_CORE_ERROR:DML_SERVICE_RESOURCE_ERROR));
    CHECK(!next && !out.head_name.data && !out.index_name.data && !out.head_updated && !out.index_present && !written.ids && t->poisoned);
    if (mode>=2) CHECK(e.cause==failure && e.native_code==(mode==3?EIO:MDB_MAP_FULL));
    fail_allocation=fail_operation=fail_write=0;
    CHECK(dml_txn_commit(&t,NULL)==DML_INVALID_STATE && !t); unchanged(repo,&before);
    CHECK(!dml_author_capture_terminal(p));
  }
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL));
  SERVICE(terminal_call(op,t,p,nodes,&root,&next,&out,&written,&e));
  CHECK(dml_author_capture_terminal(next) && !dml_author_capture_terminal(p));
  fail_commit=true; CHECK(dml_txn_commit(&t,NULL)==DML_STORAGE_ERROR && !t);
  unchanged(repo,&before); dml_author_capture_free(next); dml_author_result_free(&out);
  dml_author_nodes_result_free(&written); dml_buffer_free(&before);
}
static void terminal_arguments(unsigned op,dml_repo *repo,dml_repo *other,
    dml_author_capture *p,dml_author_nodes_plan *nodes,dml_object_id root) {
  dml_service_error e={0}; dml_txn *t=NULL; dml_author_capture *next=NULL;
  dml_author_result out={0}; dml_author_nodes_result written={0}; dml_buffer before=snapshot(repo);
  for (unsigned test=0;test<9;test++) {
    OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL));
    if (test==3) out.index_present=true;
    if (test==4) next=p;
    dml_service_code code=terminal_call(op,t,test==0?NULL:p,nodes,&root,
        test==1?NULL:&next,test==2?NULL:test==5?(dml_author_result *)dml_author_capture_base(p):&out,
        &written,test==6?(dml_service_error *)&out:test==7?(dml_service_error *)dml_author_capture_base(p):&e);
    if (test==8) {
      /* A successful terminal action cannot be repeated in this same writer. */
      CHECK(code==DML_SERVICE_OK && next && dml_author_capture_terminal(next));
      dml_author_capture *again=NULL; dml_author_result other_out={0}; dml_author_nodes_result other_ids={0};
      CHECK(terminal_call(op,t,next,nodes,&root,&again,&other_out,&other_ids,&e)==DML_SERVICE_INVALID_ARGUMENT && !again && !other_out.head_name.data && !other_ids.ids);
      dml_author_capture_free(next); next=NULL; dml_author_result_free(&out); dml_author_nodes_result_free(&written);
    } else {
      CHECK(code==DML_SERVICE_INVALID_ARGUMENT && t->poisoned && !written.ids);
      CHECK(next==(test==4?p:NULL)); next=NULL;
      CHECK(out.index_present==(test==3)); out=(dml_author_result){0};
    }
    CHECK(dml_txn_commit(&t,NULL)==DML_INVALID_STATE && !t); unchanged(repo,&before);
  }
  CHECK(terminal_call(op,NULL,p,nodes,&root,&next,&out,&written,&e)==DML_SERVICE_INVALID_ARGUMENT && !next);
  OK(dml_txn_begin(other,DML_TXN_WRITE,&t,NULL));
  CHECK(terminal_call(op,t,p,nodes,&root,&next,&out,&written,&e)==DML_SERVICE_INVALID_ARGUMENT && t->poisoned && !next); dml_txn_abort(&t);
  OK(dml_txn_begin(repo,DML_TXN_READ,&t,NULL));
  CHECK(terminal_call(op,t,p,nodes,&root,&next,&out,&written,&e)==DML_SERVICE_INVALID_ARGUMENT && !t->poisoned && !next); dml_txn_abort(&t);
  if (op==0 || op==3) {
    OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)); written.count=1;
    CHECK(terminal_call(op,t,p,nodes,&root,&next,&out,&written,&e)==DML_SERVICE_INVALID_ARGUMENT && t->poisoned && written.count==1); dml_txn_abort(&t); written.count=0;
    OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL));
    CHECK(terminal_call(op,t,p,nodes,&root,&next,&out,(dml_author_nodes_result *)&out,&e)==DML_SERVICE_INVALID_ARGUMENT && t->poisoned && !next); dml_txn_abort(&t);
    OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL));
    CHECK(terminal_call(op,t,p,NULL,&root,&next,&out,&written,&e)==DML_SERVICE_INVALID_ARGUMENT && t->poisoned && !next); dml_txn_abort(&t);
    OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL));
    CHECK(terminal_call(op,t,p,nodes,&root,&next,&out,NULL,&e)==DML_SERVICE_INVALID_ARGUMENT && t->poisoned && !next); dml_txn_abort(&t);
  }
  if (op==1) {
    OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL));
    CHECK(dml_author_promote(t,p,&out.commit,&next,&out,&e)==DML_SERVICE_INVALID_ARGUMENT && t->poisoned && !next); dml_txn_abort(&t);
    OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL));
    CHECK(dml_author_promote(t,p,NULL,&next,&out,&e)==DML_SERVICE_INVALID_ARGUMENT && t->poisoned && !next); dml_txn_abort(&t);
  }
  unchanged(repo,&before); dml_buffer_free(&before);
}
static void terminal_guards(unsigned op,dml_repo *repo,dml_author_capture *p,
    dml_author_nodes_plan *nodes,dml_object_id root) {
  dml_service_error e={0}; dml_txn *t=NULL; dml_author_capture *next=NULL;
  dml_author_result out={0}; dml_author_nodes_result written={0};
  for (unsigned shape=0;shape<3;shape++) {
    OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL));
    MDB_val key={sizeof("refs/index/wip")-1,(void *)"refs/index/wip"};
    MDB_val value=shape==2?(MDB_val){1,(void *)"x"}:(MDB_val){16,&root};
    CHECK((shape==0?mdb_del(t->native,t->repo->dbi,&key,NULL):mdb_put(t->native,t->repo->dbi,&key,&value,0))==MDB_SUCCESS);
    writes=0;
    CHECK(terminal_call(op,t,p,nodes,&root,&next,&out,&written,&e)==(shape==2?DML_SERVICE_INTEGRITY_ERROR:DML_SERVICE_CONFLICT));
    CHECK(!strcmp(e.stage,"author.index_guard") && !next && !out.head_name.data && !written.ids && !writes && t->poisoned); dml_txn_abort(&t);
  }
  for (unsigned head=0;head<3;head++) {
    OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL));
    MDB_val key={sizeof("refs/heads/main")-1,(void *)"refs/heads/main"};
    /* Native head keys are refs/heads/<name>. Raw corruption stays private. */
    MDB_val value=head==2?(MDB_val){1,(void *)"x"}:(MDB_val){16,&root};
    CHECK((head==0?mdb_del(t->native,t->repo->dbi,&key,NULL):mdb_put(t->native,t->repo->dbi,&key,&value,0))==MDB_SUCCESS);
    writes=0;
    dml_service_code code=terminal_call(op,t,p,nodes,&root,&next,&out,&written,&e);
    if (op<2) {
      CHECK(code==(head==2?DML_SERVICE_INTEGRITY_ERROR:DML_SERVICE_CONFLICT));
      CHECK(!strcmp(e.stage,"author.head_guard") && !next && !out.head_name.data && !written.ids && !writes && t->poisoned);
    } else {
      CHECK(code==DML_SERVICE_OK && next && dml_author_capture_terminal(next));
      dml_author_capture_free(next); next=NULL; dml_author_result_free(&out); dml_author_nodes_result_free(&written);
    }
    dml_txn_abort(&t);
  }
}
static void terminal_snapshot(dml_repo *repo,const dml_author_result *out,dml_object_id base,dml_object_id sibling) {
  dml_txn *t=NULL; dml_buffer b={0}; dml_object_view v; dml_object_id parent;
  OK(dml_txn_begin(repo,DML_TXN_READ,&t,NULL));
  OK(dml_txn_get_object(t,DML_REC_COMMIT,&out->commit,&b,NULL)); OK(dml_object_decode(b.data,b.len,&v,NULL));
  CHECK(v.count==1); OK(dml_object_view_parent(&v,0,&parent,NULL)); CHECK(same(parent,base));
  dml_object_id tree=v.reference; dml_buffer_free(&b);
  OK(dml_txn_get_object(t,DML_REC_TREE,&tree,&b,NULL)); OK(dml_object_decode(b.data,b.len,&v,NULL));
  CHECK(v.count==2); bool sibling_found=false,result_found=false;
  for (size_t i=0;i<v.count;i++) {
    dml_tree_entry entry; OK(dml_object_view_entry(&v,i,&entry,NULL));
    if (entry.name.len==7 && !memcmp(entry.name.data,"sibling",7)) sibling_found=same(entry.dag,sibling);
    if (entry.name.len==6 && !memcmp(entry.name.data,"result",6)) result_found=same(entry.dag,out->dag);
  }
  CHECK(sibling_found && result_found); dml_buffer_free(&b); dml_txn_abort(&t);
}
static void retained_envelope(dml_repo *repo,const dml_object_id *dag) {
  dml_txn *t=NULL; dml_buffer b={0}; dml_object_view v; dml_object_id id=*dag;
  OK(dml_txn_begin(repo,DML_TXN_READ,&t,NULL));
  const dml_record_type types[]={DML_REC_DAG,DML_REC_NODE,DML_REC_DAG,DML_REC_NODE};
  for (size_t i=0;i<4;i++) {
    OK(dml_txn_get_object(t,types[i],&id,&b,NULL)); OK(dml_object_decode(b.data,b.len,&v,NULL));
    if (i==1) CHECK(v.node_kind==DML_NODE_SUBDAG);
    if (i==3) CHECK(v.node_kind==DML_NODE_ERROR);
    id=v.reference; dml_buffer_free(&b);
  }
  dml_txn_abort(&t);
}
static void terminal_error_roots(dml_repo *repo,dml_author_capture *p,dml_author_nodes_plan *error_nodes) {
  dml_service_error e={0}; dml_txn *t=NULL; dml_author_nodes_result ids={0},written={0};
  dml_author_result out={0}; dml_author_capture *next=NULL;
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL));
  SERVICE(dml_author_finalize(t,p,error_nodes,&next,&out,&written,&e));
  /* The final root remains explicitly failed, without an error-valued WIP. */
  dml_buffer b={0}; dml_object_view v;
  OK(dml_txn_get_object(t,DML_REC_DAG,&out.dag,&b,NULL)); OK(dml_object_decode(b.data,b.len,&v,NULL));
  dml_object_id root=v.reference; dml_buffer_free(&b);
  OK(dml_txn_get_object(t,DML_REC_NODE,&root,&b,NULL)); OK(dml_object_decode(b.data,b.len,&v,NULL)); CHECK(v.node_kind==DML_NODE_ERROR); dml_buffer_free(&b);
  dml_txn_abort(&t); dml_author_capture_free(next); next=NULL; dml_author_result_free(&out); dml_author_nodes_result_free(&written);
  for (unsigned literal_error=0;literal_error<2;literal_error++) {
    OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)); SERVICE(dml_author_nodes_write(t,error_nodes,&ids,&e));
    OK(dml_txn_get_object(t,DML_REC_NODE,&ids.root,&b,NULL)); OK(dml_object_decode(b.data,b.len,&v,NULL)); dml_object_id datum=v.reference; dml_buffer_free(&b);
    dml_object_id nested=literal_error?object(t,(dml_object_input){.type=DML_REC_NODE,.value.node={DML_NODE_LITERAL,datum}}):
      object(t,(dml_object_input){.type=DML_REC_DAG,.value.dag.root=ids.root});
    dml_author_node row={.kind=literal_error?DML_AUTHOR_NODE_STORED:DML_AUTHOR_NODE_DAG,.target=nested};
    dml_author_nodes_plan *nodes=NULL; SERVICE(dml_author_nodes_plan_create(&row,1,0,NULL,0,&nodes,&e));
    dml_service_code code=dml_author_retain_error(t,p,nodes,&next,&out,&written,&e);
    if (literal_error) CHECK(code==DML_SERVICE_INVALID_ARGUMENT && t->poisoned && !next && !written.ids && !out.head_name.data);
    else CHECK(code==DML_SERVICE_OK && next && out.index_present && written.count==1);
    dml_txn_abort(&t); dml_author_nodes_result_free(&ids); dml_author_nodes_result_free(&written);
    dml_author_capture_free(next); next=NULL; dml_author_result_free(&out); dml_author_nodes_plan_free(nodes);
  }
}
static void terminal_tests(dml_repo *repo,dml_repo *other) {
  dml_service_error e={0}; dml_txn *t=NULL; dml_object_id old,index;
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL));
  OK(dml_txn_ref_get(t,B("main"),&old,NULL)); OK(dml_txn_index_get(t,B("wip"),&index,NULL));
  OK(dml_txn_index_delete_expected(t,B("wip"),&index,NULL));
  dml_author_nodes_plan *literal_nodes=literal(12345),*error_nodes=failure_nodes();
  dml_author_nodes_result ids={0}; SERVICE(dml_author_nodes_write(t,literal_nodes,&ids,&e));
  dml_object_id stored=ids.root; dml_author_nodes_result_free(&ids);
  dml_object_id sibling=object(t,(dml_object_input){.type=DML_REC_DAG,.value.dag.root=stored});
  dml_tree_entry entry={B("sibling"),sibling};
  dml_object_id tree=object(t,(dml_object_input){.type=DML_REC_TREE,.value.tree={&entry,1}});
  dml_object_id base=object(t,(dml_object_input){.type=DML_REC_COMMIT,.value.commit={tree,{&old,1}}});
  OK(dml_txn_ref_update(t,B("main"),&base,NULL)); OK(dml_txn_commit(&t,NULL));
  for (unsigned op=0;op<4;op++) {
    dml_author_capture *initial=capture(repo,base),*p=NULL,*next=NULL;
    OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)); SERVICE(dml_author_wip_start(t,initial,&p,&e)); OK(dml_txn_commit(&t,NULL));
    dml_author_nodes_plan *nodes=op==3?error_nodes:literal_nodes;
    dml_bytes binding=B("kept");
    OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)); SERVICE(dml_author_wip_append(t,p,literal_nodes,&binding,&next,&ids,&e)); OK(dml_txn_commit(&t,NULL));
    dml_author_nodes_result_free(&ids); dml_author_capture_free(p); p=next; next=NULL;
    if (op==3) terminal_error_roots(repo,p,error_nodes);
    terminal_arguments(op,repo,other,p,nodes,stored); terminal_guards(op,repo,p,nodes,stored); terminal_faults(op,repo,p,nodes,stored);
    dml_author_result out={0};
    OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)); SERVICE(terminal_call(op,t,p,nodes,&stored,&next,&out,&ids,&e)); OK(dml_txn_commit(&t,NULL));
    CHECK(dml_author_capture_terminal(next) && !dml_author_capture_terminal(p));
    CHECK(out.head_name.len==4 && !memcmp(out.head_name.data,"main",4)); CHECK(out.index_name.len==3 && !memcmp(out.index_name.data,"wip",3));
    expect_ref(repo,DML_REF_HEAD,B("main"),op<2?&out.commit:&base);
    expect_ref(repo,DML_REF_INDEX,B("wip"),op==3?&out.commit:NULL);
    CHECK(out.head_updated==(op<2) && out.index_present==(op==3));
    if (op!=2) terminal_snapshot(repo,&out,base,sibling);
    if (op==3) {
      retained_envelope(repo,&out.dag);
      size_t pins=0; (void)dml_author_capture_pins(next,&pins); CHECK(pins==2);
      OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL)); OK(dml_txn_index_delete_expected(t,B("wip"),&out.index,NULL)); OK(dml_txn_commit(&t,NULL));
    }
    if (op<2) base=out.commit;
    dml_author_nodes_result_free(&ids); dml_author_result_free(&out);
    dml_author_capture_free(initial); dml_author_capture_free(p); dml_author_capture_free(next);
  }
  dml_author_nodes_plan_free(literal_nodes); dml_author_nodes_plan_free(error_nodes);
}
