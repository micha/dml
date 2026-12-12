#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dml/calls.h"
#include "checked_dag.h"
#include "repo_internal.h"
#include "repo_storage.h"
#include "service_internal.h"

struct dml_calls_recorder {
  dml_calls_limits limits;
  uint64_t scope;
  bool failed, finished;
  dml_object_id reached[DML_BUILTIN_MAX_PROFILES];
  size_t reached_count;
  dml_object_id nodes[DML_BUILTIN_MAX_PROFILES];
  size_t node_count;
  dml_object_id positions[DML_BUILTIN_MAX_POSITIONS];
  size_t position_count;
};
static atomic_uint_fast64_t sequence = ATOMIC_VAR_INIT(1);
typedef struct { const void *p; size_t n; } span;
#define SPAN(p) (span){p,(p)?sizeof(*(p)):0}
static bool same(const dml_object_id *a,const dml_object_id *b) { return !memcmp(a,b,sizeof(*a)); }
static bool overlap(span a,span b) {
  if (!a.p || !b.p || !a.n || !b.n) return false;
  uintptr_t x=(uintptr_t)a.p,y=(uintptr_t)b.p;
  return x<=y ? y-x<a.n : x-y<b.n;
}
static bool empty(const void *p,size_t n) {
  const uint8_t *s=p; for (size_t i=0;i<n;i++) if (s[i]) return false; return true;
}
static dml_service_code invalid(dml_service_error *e,const char *detail) {
  return dml_service_fail(e,DML_SERVICE_INVALID_ARGUMENT,DML_INVALID_ARGUMENT,0,"calls.arguments",detail);
}
static dml_service_code bounds(dml_service_error *e,const char *detail) {
  return dml_service_fail(e,DML_SERVICE_INVALID_BOUNDS,DML_INVALID_BOUNDS,0,"calls.limits",detail);
}
static dml_service_code shape(dml_service_error *e,const char *detail) {
  return dml_service_fail(e,DML_SERVICE_UNSUPPORTED_PROFILE,DML_OK,0,"calls.profile",detail);
}
static dml_service_code memory(dml_service_error *e) {
  return dml_service_fail(e,DML_SERVICE_RESOURCE_ERROR,DML_OUT_OF_MEMORY,0,"calls.allocation","allocating copied call state/output");
}
static dml_service_code core(dml_status status,dml_error *cause,dml_service_error *e) {
  return status==DML_OK ? DML_SERVICE_OK : dml_service_from_core(e,cause,"calls.storage",false);
}
static dml_service_code finish(dml_calls_recorder *r,dml_txn *t,dml_service_code code,dml_service_error *e) {
  if (code==DML_SERVICE_OK) dml_service_error_clear(e);
  else { if (r) r->failed=true; if (t && t->mode==DML_TXN_WRITE) t->poisoned=1; }
  return code;
}
static dml_service_code limits(const dml_calls_limits *l,dml_service_error *e) {
  if (!l) return invalid(e,"explicit call limits required");
  const dml_builtin_limits *b=&l->builtin;
  if (!b->profiles || b->profiles>DML_BUILTIN_MAX_PROFILES || b->map_entries>DML_BUILTIN_MAX_MAP_ENTRIES ||
      b->arguments>DML_BUILTIN_MAX_ARGUMENTS || b->positions>DML_BUILTIN_MAX_POSITIONS ||
      !b->visits || b->visits>DML_BUILTIN_MAX_VISITS || l->captures>DML_CALLS_MAX_CAPTURES)
    return bounds(e,"call limits exceed supported ceilings");
  return DML_SERVICE_OK;
}
/* Reject aliases before clearing errors or poisoning state. Immutable input
 * spans may alias each other; none may alias mutable state/error/output. */
static bool aliases(dml_calls_recorder *r,dml_txn *t,void *out,size_t n,
    dml_service_error *e,const span *inputs,size_t count) {
  span mutable[]={SPAN(r),SPAN(t),(span){t?t->repo:NULL,t?sizeof(*t->repo):0},
    {out,n},SPAN(e)};
  for (size_t i=0;i<5;i++) {
    for (size_t j=i+1;j<5;j++) if (overlap(mutable[i],mutable[j])) return true;
    for (size_t j=0;j<count;j++) if (overlap(mutable[i],inputs[j])) return true;
  }
  return false;
}
static dml_service_code ready(dml_calls_recorder *r,dml_txn *t,void *out,size_t n,
    bool writer,dml_service_error *e) {
  if (!t || !out || !empty(out,n) || t->poisoned ||
      (t->mode!=DML_TXN_READ && t->mode!=DML_TXN_WRITE) || (writer && t->mode!=DML_TXN_WRITE))
    return invalid(e,"live caller transaction and zeroed separate output required");
  if (r && (r->failed || r->finished)) return invalid(e,"call recorder is poisoned or finished");
  return DML_SERVICE_OK;
}
static dml_service_code copy(dml_bytes in,dml_buffer *out,dml_service_error *e) {
  if (!in.len) return DML_SERVICE_OK;
  out->data=malloc(in.len); if (!out->data) return memory(e);
  memcpy(out->data,in.data,in.len); out->len=in.len; return DML_SERVICE_OK;
}
void dml_calls_node_free(dml_calls_node *n) { if (n) { dml_buffer_free(&n->packed); *n=(dml_calls_node){0}; } }
void dml_calls_closure_free(dml_calls_closure *c) {
  if (!c) return;
  dml_buffer_free(&c->intent); dml_buffer_free(&c->implementation);
  for (size_t i=0;i<c->capture_count;i++) dml_buffer_free(&c->captures[i].name);
  free(c->captures); *c=(dml_calls_closure){0};
}
dml_service_code dml_calls_recorder_new(const dml_calls_limits *l,dml_calls_recorder **out,dml_service_error *e) {
  span in[]={SPAN(l)};
  if (aliases(NULL,NULL,out,out?sizeof(*out):0,e,in,1)) return DML_SERVICE_INVALID_ARGUMENT;
  if (!out || *out) return invalid(e,"empty separate recorder output required");
  dml_service_code code=limits(l,e); if (code!=DML_SERVICE_OK) return code;
  uint_fast64_t id=atomic_load(&sequence);
  do { if (!id || id>=UINT64_MAX) return bounds(e,"call scope identity exhausted"); }
  while (!atomic_compare_exchange_weak(&sequence,&id,id+1));
  dml_calls_recorder *r=calloc(1,sizeof(*r)); if (!r) return memory(e);
  r->scope=(uint64_t)id; r->limits=*l; *out=r; dml_service_error_clear(e); return DML_SERVICE_OK;
}
void dml_calls_recorder_poison(dml_calls_recorder *r) { if (r) r->failed=true; }
dml_service_code dml_calls_recorder_finish(dml_calls_recorder *r,dml_service_error *e) {
  if (overlap(SPAN(r),SPAN(e))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!r) return invalid(e,"recorder required");
  bool bad=r->failed || r->finished; r->finished=true;
  if (bad) return invalid(e,"call recorder is poisoned or finished");
  dml_service_error_clear(e); return DML_SERVICE_OK;
}
void dml_calls_recorder_free(dml_calls_recorder *r) { free(r); }
static dml_service_code charge(dml_calls_recorder *r,const dml_object_id *id,dml_service_error *e) {
  for (size_t i=0;i<r->reached_count;i++) if (same(id,&r->reached[i])) return DML_SERVICE_OK;
  if (r->reached_count>=r->limits.builtin.profiles) return bounds(e,"builtin reached profile limit exceeded");
  r->reached[r->reached_count++]=*id; return DML_SERVICE_OK;
}
static dml_service_code inspect(dml_calls_recorder *r,dml_txn *t,const dml_object_id *id,
    dml_builtin_graph *g,dml_service_error *e) {
  dml_service_code code=dml_builtin_inspect(t,id,&r->limits.builtin,r->reached,r->reached_count,g,e);
  if (code==DML_SERVICE_OK) {
    memcpy(r->reached,g->reached,g->reached_count*sizeof(*r->reached)); r->reached_count=g->reached_count;
  }
  return code;
}
static dml_service_code node_result(dml_calls_recorder *r,dml_txn *t,const dml_object_id *id,
    dml_calls_node *out,dml_service_error *e) {
  dml_builtin_graph g={0}; dml_service_code code=inspect(r,t,id,&g,e);
  if (code==DML_SERVICE_OK) {
    dml_builtin_profile *p=&g.profiles[0];
    if (!p->packed.data) code=shape(e,"value-bearing builtin profile required");
    else {
      *out=(dml_calls_node){.scope=r->scope,.dag=*id,.datum=p->datum,.node_kind=p->node_kind,.packed=p->packed};
      p->packed=(dml_buffer){0};
      bool found=false; for (size_t i=0;i<r->node_count;i++) if (same(id,&r->nodes[i])) found=true;
      if (!found) r->nodes[r->node_count++]=*id; /* Already bounded by reached set. */
    }
  }
  dml_builtin_graph_free(&g); return code;
}
static dml_service_code owned(dml_calls_recorder *r,dml_txn *t,const dml_calls_node *n,
    dml_builtin_role expected,dml_object_id *literal,dml_service_error *e) {
  bool found=false;
  if (n && n->scope==r->scope) for (size_t i=0;i<r->node_count;i++) if (same(&n->dag,&r->nodes[i])) found=true;
  if (!found || !n->packed.data) return invalid(e,"foreign or fabricated builtin value node");
  dml_builtin_graph g={0}; dml_service_code code=inspect(r,t,&n->dag,&g,e);
  if (code==DML_SERVICE_OK) {
    dml_builtin_profile *p=&g.profiles[0];
    if ((expected && p->role!=expected) || !p->packed.data) code=shape(e,"unexpected builtin node role");
    else if (!same(&n->datum,&p->datum) || n->node_kind!=p->node_kind || n->packed.len!=p->packed.len ||
        memcmp(n->packed.data,p->packed.data,n->packed.len)) code=invalid(e,"owned node value differs from native profile");
    else if (literal) *literal=p->node;
  }
  dml_builtin_graph_free(&g); return code;
}
static size_t node_spans(const dml_calls_node *n,span *s) {
  s[0]=SPAN(n); s[1]=(span){n?n->packed.data:NULL,n?n->packed.len:0}; return 2;
}
static dml_service_code put_object(dml_txn *t,const dml_object_input *in,dml_object_id *id,dml_service_error *e) {
  dml_buffer b={0}; dml_error cause={0}; dml_status status=dml_object_encode(in,&b,&cause);
  if (status==DML_OK) status=dml_txn_put_object(t,in->type,b.data,b.len,id,&cause);
  dml_buffer_free(&b); return core(status,&cause,e);
}
static dml_service_code put_node(dml_txn *t,uint32_t kind,const dml_object_id *id,dml_object_id *out,dml_service_error *e) {
  dml_object_input in={.type=DML_REC_NODE,.value.node={kind,*id}}; return put_object(t,&in,out,e);
}
static dml_service_code put_datum(dml_txn *t,const dml_datum_input *in,dml_object_id *id,dml_service_error *e) {
  dml_buffer b={0}; dml_error cause={0}; dml_status status=dml_datum_encode(in,&b,&cause);
  if (status==DML_OK) status=dml_txn_put_datum(t,b.data,b.len,id,&cause);
  dml_buffer_free(&b); return core(status,&cause,e);
}
static dml_service_code scalar(dml_txn *t,dml_datum_kind kind,dml_bytes bytes,dml_object_id *out,dml_service_error *e) {
  dml_datum_input in={.kind=kind,.value.bytes=bytes}; dml_object_id id;
  dml_service_code code=put_datum(t,&in,&id,e);
  return code==DML_SERVICE_OK ? put_node(t,DML_NODE_LITERAL,&id,out,e):code;
}
static dml_bytes text(const char *s) { return (dml_bytes){(const uint8_t *)s,strlen(s)}; }
static dml_service_code record(dml_txn *t,const char *role,dml_dag_binding *items,size_t n,
    const dml_object_id *root,dml_object_id *out,dml_service_error *e) {
  dml_object_id role_node; dml_service_code code=scalar(t,DML_DATUM_STRING,text(role),&role_node,e);
  if (code!=DML_SERVICE_OK) return code;
  items[n]=(dml_dag_binding){text("role"),role_node};
  dml_object_input in={.type=DML_REC_DAG,.value.dag={root?*root:role_node,items,n+1}};
  return put_object(t,&in,out,e);
}
static dml_service_code checked(dml_txn *t,const dml_object_id *id,const dml_calls_limits *l,dml_service_error *e) {
  dml_checked_dag c={.txn=t,.visit_limit=l->builtin.visits};
  dml_service_code code=dml_checked_dag_require(&c,DML_REC_DAG,id,e);
  int cleanup=dml_checked_dag_close(&c,e);
  if (code==DML_SERVICE_OK && cleanup) {
    if (e) {
      e->code=DML_SERVICE_RESOURCE_ERROR; e->cause=DML_STORAGE_ERROR; e->native_code=e->cleanup_native_code;
      snprintf(e->stage,sizeof(e->stage),"calls.cleanup");
      snprintf(e->detail,sizeof(e->detail),"private call scratch cleanup failed");
    }
    return DML_SERVICE_RESOURCE_ERROR;
  }
  return code;
}
dml_service_code dml_calls_load(dml_calls_recorder *r,dml_txn *t,const dml_object_id *id,dml_calls_node *out,dml_service_error *e) {
  span s[]={SPAN(id)}; if (aliases(r,t,out,out?sizeof(*out):0,e,s,1)) return DML_SERVICE_INVALID_ARGUMENT;
  dml_service_code code=ready(r,t,out,sizeof(*out),false,e);
  if (code==DML_SERVICE_OK && (!r || !id)) code=invalid(e,"recorder and profile ID required");
  if (code==DML_SERVICE_OK) code=node_result(r,t,id,out,e);
  return finish(r,t,code,e);
}
dml_service_code dml_calls_literal(dml_calls_recorder *r,dml_txn *t,dml_bytes packed,dml_calls_node *out,dml_service_error *e) {
  span s[]={{packed.data,packed.len}}; if (aliases(r,t,out,out?sizeof(*out):0,e,s,1)) return DML_SERVICE_INVALID_ARGUMENT;
  dml_service_code code=ready(r,t,out,sizeof(*out),true,e); dml_error cause={0}; dml_object_id datum={0},node={0},dag={0};
  if (code==DML_SERVICE_OK && (!r || !packed.data)) code=invalid(e,"recorder and canonical packed datum required");
  if (code==DML_SERVICE_OK) code=core(dml_txn_put_datum(t,packed.data,packed.len,&datum,&cause),&cause,e);
  if (code==DML_SERVICE_OK) code=put_node(t,DML_NODE_LITERAL,&datum,&node,e);
  dml_dag_binding items[2]={{text("value"),node}};
  if (code==DML_SERVICE_OK) code=record(t,dml_builtin_role_name(DML_BUILTIN_LITERAL),items,1,&node,&dag,e);
  if (code==DML_SERVICE_OK) code=node_result(r,t,&dag,out,e);
  return finish(r,t,code,e);
}
dml_service_code dml_calls_source(dml_calls_recorder *r,dml_txn *t,const dml_object_id *source,dml_bytes name,
    dml_calls_node *out,dml_service_error *e) {
  span s[]={SPAN(source),{name.data,name.len}}; if (aliases(r,t,out,out?sizeof(*out):0,e,s,2)) return DML_SERVICE_INVALID_ARGUMENT;
  dml_service_code code=ready(r,t,out,sizeof(*out),true,e); dml_object_id selected={0},dag;
  dml_error cause={0};
  if (code==DML_SERVICE_OK && (!r || !source || !name.data)) code=invalid(e,"recorder, source DAG and name required");
  if (code==DML_SERVICE_OK) code=checked(t,source,&r->limits,e);
  if (code==DML_SERVICE_OK) code=charge(r,source,e);
  if (code==DML_SERVICE_OK) code=core(dml_txn_lookup_node(t,source,name,&selected,&cause),&cause,e);
  dml_dag_binding items[4]={{text("value"),selected},{.name=text("name")},{.name=text("source")}};
  if (code==DML_SERVICE_OK) code=scalar(t,DML_DATUM_STRING,name,&items[1].node,e);
  if (code==DML_SERVICE_OK) code=put_node(t,DML_NODE_SUBDAG,source,&items[2].node,e);
  if (code==DML_SERVICE_OK) code=record(t,dml_builtin_role_name(DML_BUILTIN_SOURCE),items,3,&selected,&dag,e);
  if (code==DML_SERVICE_OK) code=node_result(r,t,&dag,out,e);
  return finish(r,t,code,e);
}
typedef struct { dml_buffer key; dml_object_id key_id,source,value; } argument;
static int bytes_compare(dml_bytes a,dml_bytes b) {
  size_t n=a.len<b.len?a.len:b.len; int cmp=n?memcmp(a.data,b.data,n):0;
  return cmp?cmp:a.len<b.len?-1:a.len>b.len;
}
static int argument_compare(const void *a,const void *b) {
  const argument *x=a,*y=b;
  return bytes_compare((dml_bytes){x->key.data,x->key.len},(dml_bytes){y->key.data,y->key.len});
}
dml_service_code dml_calls_arguments(dml_calls_recorder *r,dml_txn *t,const dml_calls_argument *entries,
    size_t count,dml_calls_node *out,dml_service_error *e) {
  if (count>DML_BUILTIN_MAX_ARGUMENTS) {
    /* No array span is safe to inspect beyond the public ceiling. */
    span s[]={{entries,count<=SIZE_MAX/sizeof(*entries)?count*sizeof(*entries):SIZE_MAX}};
    if (aliases(r,t,out,out?sizeof(*out):0,e,s,1)) return DML_SERVICE_INVALID_ARGUMENT;
    return finish(r,t,bounds(e,"builtin argument limit exceeded"),e);
  }
  span s[1+3*DML_BUILTIN_MAX_ARGUMENTS]; size_t n=0; s[n++]=(span){entries,count*sizeof(*entries)};
  if (entries) for (size_t i=0;i<count;i++) {
    s[n++]=(span){entries[i].key.data,entries[i].key.len}; n+=node_spans(entries[i].source,s+n);
  }
  if (aliases(r,t,out,out?sizeof(*out):0,e,s,n)) return DML_SERVICE_INVALID_ARGUMENT;
  dml_service_code code=ready(r,t,out,sizeof(*out),true,e);
  if (code==DML_SERVICE_OK && (!r || (count && !entries))) code=invalid(e,"recorder and argument array required");
  if (code==DML_SERVICE_OK && count>r->limits.builtin.arguments) code=bounds(e,"builtin argument limit exceeded");
  argument args[DML_BUILTIN_MAX_ARGUMENTS]={0}; dml_error cause={0};
  for (size_t i=0;i<count && code==DML_SERVICE_OK;i++) {
    if (!entries[i].key.data && entries[i].key.len) { code=invalid(e,"argument key bytes required"); break; }
    code=owned(r,t,entries[i].source,0,NULL,e); if (code!=DML_SERVICE_OK) break;
    args[i].source=entries[i].source->dag; args[i].value=entries[i].source->datum;
    dml_buffer packed={0}; dml_datum_input in={.kind=DML_DATUM_STRING,.value.bytes=entries[i].key};
    code=core(dml_datum_encode(&in,&packed,&cause),&cause,e);
    dml_datum_view v={0};
    if (code==DML_SERVICE_OK) code=core(dml_datum_decode(packed.data,packed.len,&v,&cause),&cause,e);
    if (code==DML_SERVICE_OK) code=copy((dml_bytes){v.payload,v.payload_len},&args[i].key,e);
    if (code==DML_SERVICE_OK) code=core(dml_txn_put_datum(t,packed.data,packed.len,&args[i].key_id,&cause),&cause,e);
    dml_buffer_free(&packed);
  }
  if (code==DML_SERVICE_OK) qsort(args,count,sizeof(*args),argument_compare);
  for (size_t i=1;i<count && code==DML_SERVICE_OK;i++) if (!argument_compare(&args[i-1],&args[i]))
    code=invalid(e,"duplicate canonical argument key");
  dml_datum_map_entry map[DML_BUILTIN_MAX_ARGUMENTS];
  for (size_t i=0;i<count;i++) map[i]=(dml_datum_map_entry){args[i].key_id,args[i].value};
  dml_dag_binding items[2+2*DML_BUILTIN_MAX_ARGUMENTS]={{.name=text("value")}};
  char names[2*DML_BUILTIN_MAX_ARGUMENTS][24]; dml_object_id datum,dag;
  dml_datum_input in={.kind=DML_DATUM_MAP,.value.map={map,count}};
  if (code==DML_SERVICE_OK) code=put_datum(t,&in,&datum,e);
  if (code==DML_SERVICE_OK) code=put_node(t,DML_NODE_LITERAL,&datum,&items[0].node,e);
  for (size_t i=0;i<count && code==DML_SERVICE_OK;i++) {
    snprintf(names[2*i],sizeof(names[2*i]),"key-%02u",(unsigned)i);
    snprintf(names[2*i+1],sizeof(names[2*i+1]),"source-%02u",(unsigned)i);
    items[1+2*i].name=text(names[2*i]); items[2+2*i].name=text(names[2*i+1]);
    code=put_node(t,DML_NODE_LITERAL,&args[i].key_id,&items[1+2*i].node,e);
    if (code==DML_SERVICE_OK) code=put_node(t,DML_NODE_SUBDAG,&args[i].source,&items[2+2*i].node,e);
  }
  if (code==DML_SERVICE_OK) code=record(t,dml_builtin_role_name(DML_BUILTIN_ARGUMENTS),items,1+2*count,&items[0].node,&dag,e);
  if (code==DML_SERVICE_OK) code=node_result(r,t,&dag,out,e);
  for (size_t i=0;i<count;i++) dml_buffer_free(&args[i].key);
  return finish(r,t,code,e);
}
dml_service_code dml_calls_call(dml_calls_recorder *r,dml_txn *t,dml_bytes func,const dml_object_id *binding,
    const dml_calls_node *args,dml_calls_node *out,dml_service_error *e) {
  span s[4]={{func.data,func.len},SPAN(binding)}; node_spans(args,s+2);
  if (aliases(r,t,out,out?sizeof(*out):0,e,s,4)) return DML_SERVICE_INVALID_ARGUMENT;
  dml_service_code code=ready(r,t,out,sizeof(*out),true,e); dml_object_id dag;
  if (code==DML_SERVICE_OK && (!r || !binding || !func.data)) code=invalid(e,"recorder, binding and func bytes required");
  if (code==DML_SERVICE_OK && r->position_count>=r->limits.builtin.positions) code=bounds(e,"builtin call position limit exceeded");
  if (code==DML_SERVICE_OK) code=owned(r,t,args,DML_BUILTIN_ARGUMENTS,NULL,e);
  dml_builtin_graph g={0};
  if (code==DML_SERVICE_OK) code=inspect(r,t,binding,&g,e);
  if (code==DML_SERVICE_OK && g.profiles[0].role!=DML_BUILTIN_BINDING) code=shape(e,"builtin binding profile required");
  dml_builtin_graph_free(&g);
  dml_builtin_value value={0};
  if (code==DML_SERVICE_OK) code=dml_builtin_evaluate(t,func,binding,&args->dag,&r->limits.builtin,&value,e);
  dml_dag_binding items[5]={{text("value"),value.node},{.name=text("func")},
    {.name=text("binding")},{.name=text("arguments")}};
  if (code==DML_SERVICE_OK) code=scalar(t,DML_DATUM_URI,func,&items[1].node,e);
  if (code==DML_SERVICE_OK) code=put_node(t,DML_NODE_SUBDAG,binding,&items[2].node,e);
  if (code==DML_SERVICE_OK) code=put_node(t,DML_NODE_SUBDAG,&args->dag,&items[3].node,e);
  if (code==DML_SERVICE_OK) code=record(t,dml_builtin_role_name(DML_BUILTIN_OPERATION),items,4,&items[0].node,&dag,e);
  if (code==DML_SERVICE_OK) code=node_result(r,t,&dag,out,e);
  if (code==DML_SERVICE_OK) r->positions[r->position_count++]=dag;
  dml_builtin_value_free(&value); return finish(r,t,code,e);
}
dml_service_code dml_calls_supports(dml_calls_recorder *r,dml_txn *t,dml_bytes func,
    const dml_object_id *binding,dml_service_error *e) {
  span s[]={{func.data,func.len},SPAN(binding)};
  if (aliases(r,t,NULL,0,e,s,2)) return DML_SERVICE_INVALID_ARGUMENT;
  dml_object_id unused={0}; dml_service_code code=ready(r,t,&unused,sizeof(unused),false,e);
  if (code==DML_SERVICE_OK && (!r || !binding || !func.data)) code=invalid(e,"recorder, binding and func required");
  dml_builtin_graph g={0};
  if (code==DML_SERVICE_OK) code=inspect(r,t,binding,&g,e);
  if (code==DML_SERVICE_OK && g.profiles[0].role!=DML_BUILTIN_BINDING) code=shape(e,"builtin binding profile required");
  if (code==DML_SERVICE_OK) code=dml_builtin_supports(func,
      (dml_bytes){g.profiles[0].source_uri.data,g.profiles[0].source_uri.len},e);
  dml_builtin_graph_free(&g); return finish(r,t,code,e);
}
static dml_service_code trace(dml_calls_recorder *r,dml_txn *t,dml_object_id *id,dml_service_error *e) {
  dml_dag_binding items[DML_BUILTIN_MAX_POSITIONS+1]; char names[DML_BUILTIN_MAX_POSITIONS][24];
  dml_service_code code=DML_SERVICE_OK;
  for (size_t i=0;i<r->position_count && code==DML_SERVICE_OK;i++) {
    snprintf(names[i],sizeof(names[i]),"call-%02u",(unsigned)i); items[i].name=text(names[i]);
    code=put_node(t,DML_NODE_SUBDAG,&r->positions[i],&items[i].node,e);
  }
  if (code==DML_SERVICE_OK) code=record(t,dml_builtin_role_name(DML_BUILTIN_TRACE),items,r->position_count,NULL,id,e);
  dml_builtin_graph g={0}; if (code==DML_SERVICE_OK) code=inspect(r,t,id,&g,e);
  dml_builtin_graph_free(&g); return code;
}
dml_service_code dml_calls_trace(dml_calls_recorder *r,dml_txn *t,dml_object_id *out,dml_service_error *e) {
  if (aliases(r,t,out,out?sizeof(*out):0,e,NULL,0)) return DML_SERVICE_INVALID_ARGUMENT;
  dml_service_code code=ready(r,t,out,sizeof(*out),true,e); dml_object_id id;
  if (code==DML_SERVICE_OK && !r) code=invalid(e,"recorder required");
  if (code==DML_SERVICE_OK) code=trace(r,t,&id,e);
  if (code==DML_SERVICE_OK) *out=id;
  return finish(r,t,code,e);
}
dml_service_code dml_calls_returned(dml_calls_recorder *r,dml_txn *t,const dml_calls_node *node,
    const dml_calls_node *inputs,dml_calls_node *out,dml_service_error *e) {
  span s[4]; node_spans(node,s); node_spans(inputs,s+2);
  if (aliases(r,t,out,out?sizeof(*out):0,e,s,4)) return DML_SERVICE_INVALID_ARGUMENT;
  dml_service_code code=ready(r,t,out,sizeof(*out),true,e); dml_object_id value={0},tr,dag;
  if (code==DML_SERVICE_OK && !r) code=invalid(e,"recorder required");
  if (code==DML_SERVICE_OK) code=owned(r,t,node,0,&value,e);
  if (code==DML_SERVICE_OK) code=owned(r,t,inputs,DML_BUILTIN_ARGUMENTS,NULL,e);
  if (code==DML_SERVICE_OK) code=trace(r,t,&tr,e);
  dml_dag_binding items[5]={{text("value"),value},{.name=text("returned")},
    {.name=text("trace")},{.name=text("inputs")}};
  if (code==DML_SERVICE_OK) code=put_node(t,DML_NODE_SUBDAG,&node->dag,&items[1].node,e);
  if (code==DML_SERVICE_OK) code=put_node(t,DML_NODE_SUBDAG,&tr,&items[2].node,e);
  if (code==DML_SERVICE_OK) code=put_node(t,DML_NODE_SUBDAG,&inputs->dag,&items[3].node,e);
  if (code==DML_SERVICE_OK) code=record(t,dml_builtin_role_name(DML_BUILTIN_RETURN),items,4,&value,&dag,e);
  if (code==DML_SERVICE_OK) code=node_result(r,t,&dag,out,e);
  return finish(r,t,code,e);
}
dml_service_code dml_calls_dag(dml_calls_recorder *r,dml_txn *t,const dml_calls_node *node,dml_object_id *out,dml_service_error *e) {
  span s[2]; node_spans(node,s);
  if (aliases(r,t,out,out?sizeof(*out):0,e,s,2)) return DML_SERVICE_INVALID_ARGUMENT;
  dml_service_code code=ready(r,t,out,sizeof(*out),false,e);
  if (code==DML_SERVICE_OK && !r) code=invalid(e,"recorder required");
  if (code==DML_SERVICE_OK) code=owned(r,t,node,0,NULL,e);
  if (code==DML_SERVICE_OK) *out=node->dag;
  return finish(r,t,code,e);
}
dml_service_code dml_calls_binding_put(dml_txn *t,dml_bytes source,const dml_calls_limits *l,dml_object_id *out,dml_service_error *e) {
  span s[]={{source.data,source.len},SPAN(l)};
  if (aliases(NULL,t,out,out?sizeof(*out):0,e,s,2)) return DML_SERVICE_INVALID_ARGUMENT;
  dml_service_code code=ready(NULL,t,out,sizeof(*out),true,e); dml_object_id id;
  if (code==DML_SERVICE_OK) code=limits(l,e);
  if (code==DML_SERVICE_OK && !source.data) code=invalid(e,"binding source URI bytes required");
  dml_dag_binding items[5]={{.name=text("source")},{.name=text("adapter")},
    {.name=text("interpreter")},{.name=text("timeout-ms")}};
  if (code==DML_SERVICE_OK) code=scalar(t,DML_DATUM_URI,source,&items[0].node,e);
  if (code==DML_SERVICE_OK) code=scalar(t,DML_DATUM_NULL,(dml_bytes){0},&items[1].node,e);
  items[2].node=items[3].node=items[1].node;
  if (code==DML_SERVICE_OK) code=record(t,dml_builtin_role_name(DML_BUILTIN_BINDING),items,4,NULL,&id,e);
  dml_builtin_graph g={0};
  if (code==DML_SERVICE_OK) code=dml_builtin_inspect(t,&id,&l->builtin,NULL,0,&g,e);
  dml_builtin_graph_free(&g);
  if (code==DML_SERVICE_OK) *out=id;
  return finish(NULL,t,code,e);
}
static bool istext(dml_bytes b,const char *s) { return b.len==strlen(s) && !memcmp(b.data,s,b.len); }
static dml_service_code names_validate(const dml_bytes *names,size_t n,const dml_calls_limits *l,dml_service_error *e) {
  if (n>l->captures) return bounds(e,"implementation capture limit exceeded");
  dml_error cause={0};
  for (size_t i=0;i<n;i++) {
    if (dml_name_validate(names[i],&cause)!=DML_OK) return invalid(e,"invalid closure capture name");
    if (istext(names[i],"role") || istext(names[i],"intent") || istext(names[i],"implementation"))
      return invalid(e,"closure capture shadows metadata");
    for (size_t j=0;j<i;j++) if (!bytes_compare(names[i],names[j])) return invalid(e,"duplicate implementation capture name");
  }
  return DML_SERVICE_OK;
}
static int capture_compare(const void *a,const void *b) {
  const dml_calls_owned_capture *x=a,*y=b;
  return bytes_compare((dml_bytes){x->name.data,x->name.len},(dml_bytes){y->name.data,y->name.len});
}
dml_service_code dml_calls_closure_put(dml_txn *t,dml_bytes intent,dml_bytes implementation,
    const dml_calls_capture *captures,size_t count,const dml_calls_limits *l,dml_object_id *out,dml_service_error *e) {
  if (count>DML_CALLS_MAX_CAPTURES) {
    span oversized[]={{intent.data,intent.len},{implementation.data,implementation.len},SPAN(l),
      {captures,count<=SIZE_MAX/sizeof(*captures)?count*sizeof(*captures):SIZE_MAX}};
    if (aliases(NULL,t,out,out?sizeof(*out):0,e,oversized,4)) return DML_SERVICE_INVALID_ARGUMENT;
    return finish(NULL,t,bounds(e,"implementation capture limit exceeded"),e);
  }
  span s[4+DML_CALLS_MAX_CAPTURES]={{intent.data,intent.len},{implementation.data,implementation.len},
    {captures,count*sizeof(*captures)},SPAN(l)};
  if (captures) for (size_t i=0;i<count;i++) s[4+i]=(span){captures[i].name.data,captures[i].name.len};
  if (aliases(NULL,t,out,out?sizeof(*out):0,e,s,captures?4+count:4)) return DML_SERVICE_INVALID_ARGUMENT;
  dml_service_code code=ready(NULL,t,out,sizeof(*out),true,e); dml_object_id id;
  if (code==DML_SERVICE_OK) code=limits(l,e);
  if (code==DML_SERVICE_OK && ((!captures && count) || !intent.data || !implementation.data)) code=invalid(e,"closure URIs and capture array required");
  dml_bytes names[DML_CALLS_MAX_CAPTURES];
  if (captures) for (size_t i=0;i<count;i++) names[i]=captures[i].name;
  if (code==DML_SERVICE_OK) code=names_validate(names,count,l,e);
  dml_dag_binding items[DML_CALLS_MAX_CAPTURES+3]={{.name=text("intent")},{.name=text("implementation")}};
  if (code==DML_SERVICE_OK) code=scalar(t,DML_DATUM_URI,intent,&items[0].node,e);
  if (code==DML_SERVICE_OK) code=scalar(t,DML_DATUM_URI,implementation,&items[1].node,e);
  for (size_t i=0;i<count && code==DML_SERVICE_OK;i++) {
    code=checked(t,&captures[i].dag,l,e); items[2+i].name=captures[i].name;
    if (code==DML_SERVICE_OK) code=put_node(t,DML_NODE_SUBDAG,&captures[i].dag,&items[2+i].node,e);
  }
  if (code==DML_SERVICE_OK) code=record(t,DML_CALLS_CLOSURE_ROLE,items,2+count,NULL,&id,e);
  if (code==DML_SERVICE_OK) code=checked(t,&id,l,e);
  if (code==DML_SERVICE_OK) *out=id;
  return finish(NULL,t,code,e);
}
static dml_service_code get_object(dml_txn *t,dml_record_type type,const dml_object_id *id,dml_buffer *out,dml_service_error *e) {
  dml_error cause={0}; return core(dml_txn_get_object(t,type,id,out,&cause),&cause,e);
}
static dml_service_code closure_scalar(dml_txn *t,const dml_object_id *node,dml_datum_kind kind,dml_buffer *out,dml_service_error *e) {
  dml_buffer packed={0},value={0}; dml_object_view n={0}; dml_datum_view v={0}; dml_error cause={0};
  dml_service_code code=get_object(t,DML_REC_NODE,node,&packed,e);
  if (code==DML_SERVICE_OK) code=core(dml_object_decode(packed.data,packed.len,&n,&cause),&cause,e);
  if (code==DML_SERVICE_OK && n.node_kind!=DML_NODE_LITERAL) code=shape(e,"closure scalar must be a literal");
  if (code==DML_SERVICE_OK) code=core(dml_txn_get_datum(t,&n.reference,&value,&cause),&cause,e);
  if (code==DML_SERVICE_OK) code=core(dml_datum_decode(value.data,value.len,&v,&cause),&cause,e);
  if (code==DML_SERVICE_OK && v.kind!=kind) code=shape(e,"wrong closure scalar kind");
  if (code==DML_SERVICE_OK) code=copy((dml_bytes){v.payload,v.payload_len},out,e);
  dml_buffer_free(&packed); dml_buffer_free(&value); return code;
}
dml_service_code dml_calls_closure_inspect(dml_txn *t,const dml_object_id *id,const dml_bytes *names,
    size_t count,const dml_calls_limits *l,dml_calls_closure *out,dml_service_error *e) {
  if (count>DML_CALLS_MAX_CAPTURES) {
    span oversized[]={SPAN(id),SPAN(l),{names,count<=SIZE_MAX/sizeof(*names)?count*sizeof(*names):SIZE_MAX}};
    if (aliases(NULL,t,out,out?sizeof(*out):0,e,oversized,3)) return DML_SERVICE_INVALID_ARGUMENT;
    return bounds(e,"implementation capture limit exceeded");
  }
  span s[3+DML_CALLS_MAX_CAPTURES]={SPAN(id),{names,count*sizeof(*names)},SPAN(l)};
  if (names) for (size_t i=0;i<count;i++) s[3+i]=(span){names[i].data,names[i].len};
  if (aliases(NULL,t,out,out?sizeof(*out):0,e,s,names?3+count:3)) return DML_SERVICE_INVALID_ARGUMENT;
  dml_service_code code=ready(NULL,t,out,sizeof(*out),false,e);
  if (code==DML_SERVICE_OK) code=limits(l,e);
  if (code==DML_SERVICE_OK && (!id || (!names && count))) code=invalid(e,"closure ID and capture names required");
  if (code==DML_SERVICE_OK) code=names_validate(names,count,l,e);
  if (code==DML_SERVICE_OK) code=checked(t,id,l,e);
  dml_buffer packed={0}; dml_object_view dag={0}; dml_error cause={0}; dml_calls_closure result={0};
  if (code==DML_SERVICE_OK) code=get_object(t,DML_REC_DAG,id,&packed,e);
  if (code==DML_SERVICE_OK) code=core(dml_object_decode(packed.data,packed.len,&dag,&cause),&cause,e);
  if (code==DML_SERVICE_OK && dag.count!=3+count) code=shape(e,"closure has wrong binding count");
  if (code==DML_SERVICE_OK && count) {
    result.captures=calloc(count,sizeof(*result.captures)); if (!result.captures) code=memory(e);
    else result.capture_count=count;
  }
  bool role_found=false,intent_found=false,implementation_found=false;
  size_t capture_found=0;
  for (size_t i=0;i<dag.count && code==DML_SERVICE_OK;i++) {
    dml_dag_binding b={0}; code=core(dml_object_view_binding(&dag,i,&b,&cause),&cause,e);
    if (code!=DML_SERVICE_OK) break;
    if (istext(b.name,"role")) {
      dml_buffer role={0}; role_found=true;
      if (!same(&b.node,&dag.reference)) code=shape(e,"closure has wrong root");
      if (code==DML_SERVICE_OK) code=closure_scalar(t,&b.node,DML_DATUM_STRING,&role,e);
      if (code==DML_SERVICE_OK && !istext((dml_bytes){role.data,role.len},DML_CALLS_CLOSURE_ROLE)) code=shape(e,"unexpected implementation closure role");
      dml_buffer_free(&role);
    } else if (istext(b.name,"intent")) {
      intent_found=true; code=closure_scalar(t,&b.node,DML_DATUM_URI,&result.intent,e);
    } else if (istext(b.name,"implementation")) {
      implementation_found=true; code=closure_scalar(t,&b.node,DML_DATUM_URI,&result.implementation,e);
    } else {
      bool found=false; for (size_t j=0;j<count;j++) if (!bytes_compare(b.name,names[j])) found=true;
      if (!found) { code=shape(e,"unexpected closure capture slot"); break; }
      dml_buffer node={0}; dml_object_view v={0}; code=get_object(t,DML_REC_NODE,&b.node,&node,e);
      if (code==DML_SERVICE_OK) code=core(dml_object_decode(node.data,node.len,&v,&cause),&cause,e);
      if (code==DML_SERVICE_OK && v.node_kind!=DML_NODE_SUBDAG) code=shape(e,"closure capture must be a SUBDAG node");
      if (code==DML_SERVICE_OK) {
        result.captures[capture_found].dag=v.reference;
        code=copy(b.name,&result.captures[capture_found].name,e); capture_found++;
      }
      dml_buffer_free(&node);
    }
  }
  if (code==DML_SERVICE_OK && (!role_found || !intent_found || !implementation_found || capture_found!=count))
    code=shape(e,"incomplete implementation closure");
  if (code==DML_SERVICE_OK) {
    if (count) qsort(result.captures,count,sizeof(*result.captures),capture_compare);
    result.dag=*id; *out=result; result=(dml_calls_closure){0}; dml_service_error_clear(e);
  }
  dml_buffer_free(&packed); dml_calls_closure_free(&result); return code;
}
