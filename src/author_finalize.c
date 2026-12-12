#include <stdlib.h>
#include <string.h>

#include "author_internal.h"
#include "profile_internal.h"
#include "repo_internal.h"
#include "repo_storage.h"
#include "service_internal.h"

typedef enum { FINALIZE, PROMOTE, ABORT, RETAIN_ERROR } operation;
static bool overlap(const void *a,size_t n,const void *b,size_t m) {
  if (!a || !b || !n || !m) return false;
  uintptr_t x=(uintptr_t)a,y=(uintptr_t)b;
  return x<=y?y-x<n:x-y<m;
}
static bool zero(const void *p,size_t n) {
  const uint8_t *b=p; for (size_t i=0;i<n;i++) if (b[i]) return false; return true;
}
static bool txn_aliases(const dml_txn *t,const void *p,size_t n) {
  return t && (overlap(p,n,t,sizeof(*t)) || overlap(p,n,t->repo,sizeof(*t->repo)));
}
static dml_service_code invalid(dml_service_error *e,const char *detail) {
  return dml_service_fail(e,DML_SERVICE_INVALID_ARGUMENT,DML_INVALID_ARGUMENT,0,"author.arguments",detail);
}
static dml_service_code poison(dml_txn *t,dml_service_code code) {
  if (t && t->mode==DML_TXN_WRITE && code!=DML_SERVICE_OK) t->poisoned=1;
  return code;
}
static dml_service_code core(dml_service_error *e,const dml_error *c,const char *stage) {
  if (c->code==DML_INVALID_STATE)
    return dml_service_fail(e,DML_SERVICE_CONFLICT,c->code,c->native_code,stage,c->detail);
  return dml_service_from_core(e,c,stage,false);
}
void dml_author_result_free(dml_author_result *r) {
  if (!r) return;
  dml_buffer_free(&r->head_name); dml_buffer_free(&r->index_name);
  *r=(dml_author_result){0};
}
static dml_service_code result_names(const dml_author_capture *p,dml_author_result *r,dml_service_error *e) {
  r->head_name.data=malloc(p->head_len); r->index_name.data=malloc(p->index_len);
  if (!r->head_name.data || !r->index_name.data)
    return dml_service_fail(e,DML_SERVICE_RESOURCE_ERROR,DML_OUT_OF_MEMORY,0,"author.allocation","copying terminal ref outcomes");
  r->head_name.len=p->head_len; r->index_name.len=p->index_len;
  memcpy(r->head_name.data,p->head,p->head_len); memcpy(r->index_name.data,p->index,p->index_len);
  return DML_SERVICE_OK;
}
/* Check aliases before diagnostics and before reading dirty outputs. No failure
 * clears or takes ownership of caller output storage. */
static dml_service_code arguments(dml_txn *t,const dml_author_capture *p,
    const dml_author_nodes_plan *nodes,const dml_object_id *root,
    dml_author_capture **next,dml_author_result *out,dml_author_nodes_result *written,
    operation op,dml_service_error *e) {
  const void *outputs[]={next,out,written};
  size_t lengths[]={next?sizeof(*next):0,out?sizeof(*out):0,written?sizeof(*written):0};
  if (txn_aliases(t,e,e?sizeof(*e):0) ||
      dml_author_private_capture_aliases(p,e,e?sizeof(*e):0) ||
      dml_author_private_nodes_aliases(nodes,e,e?sizeof(*e):0) ||
      overlap(e,e?sizeof(*e):0,root,root?sizeof(*root):0)) return DML_SERVICE_INVALID_ARGUMENT;
  for (size_t i=0;i<3;i++) if (overlap(e,e?sizeof(*e):0,outputs[i],lengths[i])) return DML_SERVICE_INVALID_ARGUMENT;
  for (size_t i=0;i<3;i++) {
    if (txn_aliases(t,outputs[i],lengths[i]) ||
        dml_author_private_capture_aliases(p,outputs[i],lengths[i]) ||
        dml_author_private_nodes_aliases(nodes,outputs[i],lengths[i]) ||
        overlap(outputs[i],lengths[i],root,root?sizeof(*root):0))
      return invalid(e,"terminal inputs and outputs must be separate");
    for (size_t j=i+1;j<3;j++) if (overlap(outputs[i],lengths[i],outputs[j],lengths[j]))
      return invalid(e,"terminal outputs must be separate");
  }
  if (root && txn_aliases(t,root,sizeof(*root))) return invalid(e,"root overlaps transaction state");
  dml_service_code code=dml_author_private_arguments(t,p,next,e);
  if (code!=DML_SERVICE_OK) return code;
  if (!p->started || p->terminal || !out || !zero(out,sizeof(*out)) ||
      ((op==FINALIZE || op==RETAIN_ERROR) && (!nodes || !written || !zero(written,sizeof(*written)))) ||
      (op==PROMOTE && !root)) return invalid(e,"active started capture and empty terminal outputs required");
  return DML_SERVICE_OK;
}
static dml_service_code apply(dml_txn *t,const dml_author_capture *p,
    const dml_author_nodes_plan *nodes,const dml_object_id *root,
    dml_author_capture **next,dml_author_result *out,dml_author_nodes_result *written,
    operation op,dml_service_error *e) {
  dml_service_code code=arguments(t,p,nodes,root,next,out,written,op,e);
  if (code==DML_SERVICE_OK) code=dml_author_private_guards(t,p,op==FINALIZE || op==PROMOTE,e);
  dml_author_capture *r=NULL; dml_author_result result={0};
  dml_author_nodes_result ids={0}; dml_author_nodes_plan *promoted=NULL;
  if (code==DML_SERVICE_OK) code=dml_author_private_clone(p,&r,e);
  if (code==DML_SERVICE_OK) code=result_names(p,&result,e);
  if (code==DML_SERVICE_OK && op==PROMOTE) {
    dml_author_node row={.kind=DML_AUTHOR_NODE_STORED,.target=*root};
    code=dml_author_nodes_plan_create(&row,1,0,NULL,0,&promoted,e); nodes=promoted;
  }
  uint64_t bytes=0; size_t records=0;
  if (code==DML_SERVICE_OK && op!=ABORT) {
    dml_author_private_nodes_budget(nodes,&bytes,&records);
    code=dml_author_nodes_write(t,nodes,&ids,e);
  }
  dml_error c={0};
  if (code==DML_SERVICE_OK && op==RETAIN_ERROR) {
    dml_object_id error_datum={{0}};
    code=dml_profile_require_error(t,&ids.root,&error_datum,e);
    if (code==DML_SERVICE_OK) code=dml_author_private_retain(r,&ids,e);
    if (code==DML_SERVICE_OK) code=dml_author_private_write_wip(t,r,bytes,records,&error_datum,&result.dag,e);
    if (code==DML_SERVICE_OK) {
      result.commit=r->wip; result.index=r->wip; result.index_present=true;
    }
  } else if (code==DML_SERVICE_OK) {
    if (op!=ABORT) code=dml_author_private_snapshot(t,r,&ids.root,bytes,records,&result.dag,&result.commit,e);
    dml_ref_expected expected={.present=true,.id=p->wip};
    if (code==DML_SERVICE_OK && dml_txn_ref_update_expected(t,DML_REF_INDEX,
        (dml_bytes){p->index,p->index_len},NULL,&expected,&c)!=DML_OK)
      code=core(e,&c,"author.index_release");
    expected.id=p->base;
    if (code==DML_SERVICE_OK && op!=ABORT) {
      if (dml_txn_ref_update_expected(t,DML_REF_HEAD,(dml_bytes){p->head,p->head_len},
          &result.commit,&expected,&c)!=DML_OK) code=core(e,&c,"author.head_publish");
      else result.head_updated=true;
    }
  }
  dml_author_nodes_plan_free(promoted);
  if (code==DML_SERVICE_OK) {
    r->terminal=true; *next=r; *out=result;
    if (written) { *written=ids; ids=(dml_author_nodes_result){0}; }
    dml_service_error_clear(e);
  } else { dml_author_capture_free(r); dml_author_result_free(&result); }
  dml_author_nodes_result_free(&ids);
  return poison(t,code);
}
dml_service_code dml_author_finalize(dml_txn *t,const dml_author_capture *p,
    const dml_author_nodes_plan *nodes,dml_author_capture **next,dml_author_result *out,
    dml_author_nodes_result *written,dml_service_error *e) {
  return apply(t,p,nodes,NULL,next,out,written,FINALIZE,e);
}
dml_service_code dml_author_promote(dml_txn *t,const dml_author_capture *p,
    const dml_object_id *root,dml_author_capture **next,dml_author_result *out,dml_service_error *e) {
  return apply(t,p,NULL,root,next,out,NULL,PROMOTE,e);
}
dml_service_code dml_author_abort(dml_txn *t,const dml_author_capture *p,
    dml_author_capture **next,dml_author_result *out,dml_service_error *e) {
  return apply(t,p,NULL,NULL,next,out,NULL,ABORT,e);
}
dml_service_code dml_author_retain_error(dml_txn *t,const dml_author_capture *p,
    const dml_author_nodes_plan *nodes,dml_author_capture **next,dml_author_result *out,
    dml_author_nodes_result *written,dml_service_error *e) {
  return apply(t,p,nodes,NULL,next,out,written,RETAIN_ERROR,e);
}
