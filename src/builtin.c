#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dml/builtin.h"
#include "checked_dag.h"
#include "encoding.h"
#include "repo_internal.h"
#include "repo_storage.h"
#include "service_internal.h"

static const char *const roles[] = {NULL, "builtin-binding-v1", "builtin-literal-v1",
  "builtin-literal-source-v1", "builtin-arguments-v1", "builtin-operation-v1",
  "builtin-trace-v1", "builtin-return-v1"};
const char *dml_builtin_role_name(dml_builtin_role r) {
  return r >= DML_BUILTIN_BINDING && r <= DML_BUILTIN_RETURN ? roles[r] : NULL;
}
static bool same(const dml_object_id *a, const dml_object_id *b) { return memcmp(a,b,sizeof(*a)) == 0; }
static bool empty(const void *p, size_t n) {
  const unsigned char *b=p; for (size_t i=0;i<n;i++) if (b[i]) return false; return true;
}
static bool overlap(const void *a,size_t an,const void *b,size_t bn) {
  if (!a || !b || !an || !bn) return false;
  uintptr_t x=(uintptr_t)a,y=(uintptr_t)b; return x<=y ? y-x<an : x-y<bn;
}
static dml_service_code fail(dml_service_error *e,dml_service_code code,dml_status cause,
    const char *stage,const char *detail) { return dml_service_fail(e,code,cause,0,stage,detail); }
static dml_service_code invalid(dml_service_error *e,const char *detail) {
  return fail(e,DML_SERVICE_INVALID_ARGUMENT,DML_INVALID_ARGUMENT,"builtin.arguments",detail);
}
static dml_service_code shape(dml_service_error *e,const char *detail) {
  return fail(e,DML_SERVICE_UNSUPPORTED_PROFILE,DML_OK,"builtin.profile",detail);
}
static dml_service_code bound(dml_service_error *e,const char *stage,const char *detail) {
  return fail(e,DML_SERVICE_INVALID_BOUNDS,DML_INVALID_BOUNDS,stage,detail);
}
static dml_service_code memory(dml_service_error *e) {
  return fail(e,DML_SERVICE_RESOURCE_ERROR,DML_OUT_OF_MEMORY,"builtin.result","allocating builtin copied output");
}
static dml_service_code poison(dml_txn *t,dml_service_code c) {
  if (t && t->mode==DML_TXN_WRITE && c!=DML_SERVICE_OK) t->poisoned=1;
  return c;
}
static dml_service_code copy(dml_buffer *out,dml_bytes b,dml_service_error *e) {
  if (!b.len) return DML_SERVICE_OK;
  out->data=malloc(b.len); if (!out->data) return memory(e);
  memcpy(out->data,b.data,b.len); out->len=b.len; return DML_SERVICE_OK;
}
void dml_builtin_value_free(dml_builtin_value *v) {
  if (v) { dml_buffer_free(&v->packed); *v=(dml_builtin_value){0}; }
}
void dml_builtin_graph_free(dml_builtin_graph *g) {
  if (!g) return;
  for (size_t i=0;i<g->profile_count;i++) {
    dml_builtin_profile *p=&g->profiles[i];
    dml_buffer_free(&p->packed); dml_buffer_free(&p->source_uri);
    dml_buffer_free(&p->func_uri); dml_buffer_free(&p->name);
    for (size_t j=0;j<p->entry_count;j++) dml_buffer_free(&p->entries[j].key);
    free(p->entries); free(p->positions);
  }
  free(g->profiles); free(g->reached); *g=(dml_builtin_graph){0};
}
static bool text(dml_bytes b,const char *s) { return b.len==strlen(s) && memcmp(b.data,s,b.len)==0; }
static int handler(dml_bytes func,dml_bytes source) {
  static const char *const names[]={"map/empty","map/insert","map/get","list/get"};
  for (int i=0;i<4;i++) {
    char f[64],s[80]; snprintf(f,sizeof(f),"dml://builtin/%s",names[i]);
    snprintf(s,sizeof(s),"dml://source/builtin/%s/v1",names[i]);
    if (text(func,f) && text(source,s)) return i;
  }
  return -1;
}
dml_service_code dml_builtin_supports(dml_bytes func,dml_bytes source,dml_service_error *e) {
  if (overlap(func.data,func.len,e,e?sizeof(*e):0) || overlap(source.data,source.len,e,e?sizeof(*e):0))
    return DML_SERVICE_INVALID_ARGUMENT;
  if (!func.data || !source.data) return invalid(e,"builtin func/source bytes required");
  if (handler(func,source)<0) return fail(e,DML_SERVICE_UNSUPPORTED_PROFILE,DML_OK,
      "builtin.handler","unsupported builtin func/source pairing");
  dml_service_error_clear(e); return DML_SERVICE_OK;
}
static dml_service_code operands(dml_txn *t,const dml_object_id *a,const dml_object_id *b,
    dml_bytes func,const dml_builtin_limits *l,const dml_object_id *prior,size_t n,
    void *out,size_t out_size,bool writer,dml_service_error *e) {
  /* Bound arithmetic before constructing input spans. An oversized prior
   * count has no safely writable error span: preserve every operand verbatim. */
  if (n>DML_BUILTIN_MAX_PROFILES) return DML_SERVICE_INVALID_ARGUMENT;
  const void *p[]={t,t?t->repo:NULL,a,b,func.data,l,prior,out,e};
  size_t z[]={t?sizeof(*t):0,t?sizeof(*t->repo):0,a?sizeof(*a):0,b?sizeof(*b):0,
    func.len,l?sizeof(*l):0,n*sizeof(*prior),out?out_size:0,e?sizeof(*e):0};
  for (size_t i=0;i<8;i++) if (overlap(p[i],z[i],e,z[8])) return DML_SERVICE_INVALID_ARGUMENT;
  /* Immutable IDs may be identical. No other input/output or transaction aliases. */
  for (size_t i=0;i<8;i++) for (size_t j=i+1;j<8;j++) {
    if (i==2 && j==3) continue;
    if (overlap(p[i],z[i],p[j],z[j])) return invalid(e,"builtin operands overlap");
  }
  if (!t || !a || !l || !out || !empty(out,out_size) || (n && !prior) ||
      (func.len && !func.data) || (t->mode!=DML_TXN_READ && t->mode!=DML_TXN_WRITE) ||
      t->poisoned || (writer && t->mode!=DML_TXN_WRITE))
    return invalid(e,writer?"unpoisoned caller writer and empty separate output required":"live snapshot and empty separate output required");
  if (!l->profiles || l->profiles>DML_BUILTIN_MAX_PROFILES || l->map_entries>DML_BUILTIN_MAX_MAP_ENTRIES ||
      l->arguments>DML_BUILTIN_MAX_ARGUMENTS || l->positions>DML_BUILTIN_MAX_POSITIONS ||
      !l->visits || l->visits>DML_BUILTIN_MAX_VISITS)
    return bound(e,"builtin.limits","builtin limits exceed supported ceilings");
  return DML_SERVICE_OK;
}
typedef struct {
  dml_checked_dag checked;
  dml_builtin_graph result;
  dml_builtin_limits limits;
  unsigned char state[DML_BUILTIN_MAX_PROFILES];
  dml_service_error *error;
} inspection;
static dml_object_view object(inspection *c,dml_record_type type,const dml_object_id *id) {
  const dml_checked_row *r=dml_checked_dag_row(&c->checked,type,id);
  dml_object_view v={.record=r->packed.data,.record_len=r->packed.len,.type=type};
  if (type==DML_REC_NODE) { v.node_kind=dml_read_u32_le(v.record+20); memcpy(v.reference.bytes,v.record+24,16); }
  else { memcpy(v.reference.bytes,v.record+20,16); v.count=dml_read_u32_le(v.record+36); }
  return v;
}
static dml_datum_view datum(inspection *c,const dml_object_id *id) {
  const dml_checked_row *r=dml_checked_dag_row(&c->checked,DML_REC_DATUM,id);
  dml_datum_view v={.record=r->packed.data,.record_len=r->packed.len,.payload=r->packed.data+40,
    .payload_len=r->packed.len-40,.kind=(dml_datum_kind)dml_read_u32_le(r->packed.data+20)};
  if ((v.kind>=DML_DATUM_LIST && v.kind<=DML_DATUM_MAP) || v.kind==DML_DATUM_MULTISET) v.count=dml_read_u32_le(v.payload);
  return v;
}
static dml_bytes packed(dml_datum_view v) { return (dml_bytes){v.record,v.record_len}; }
static dml_bytes payload(dml_datum_view v) { return (dml_bytes){v.payload,v.payload_len}; }
static bool lookup(dml_object_view v,dml_bytes name,dml_object_id *out) {
  for (size_t i=0;i<v.count;i++) {
    dml_dag_binding b; (void)dml_object_view_binding(&v,i,&b,NULL);
    if (name.len==b.name.len && memcmp(name.data,b.name.data,name.len)==0) { *out=b.node; return true; }
  }
  return false;
}
static dml_service_code field(inspection *c,dml_object_view v,const char *name,dml_object_id *out) {
  if (!lookup(v,(dml_bytes){(const uint8_t *)name,strlen(name)},out)) return shape(c->error,"missing builtin profile field");
  return DML_SERVICE_OK;
}
static dml_service_code literal(inspection *c,const dml_object_id *id,dml_object_id *value,dml_datum_view *out) {
  dml_object_view n=object(c,DML_REC_NODE,id);
  if (n.node_kind==DML_NODE_ERROR) return fail(c->error,DML_SERVICE_UNSUPPORTED_PROFILE,DML_OK,
      "builtin.computation","computation-error node is not a builtin literal");
  if (n.node_kind!=DML_NODE_LITERAL) return shape(c->error,"unexpected native node kind in builtin profile");
  *value=n.reference; *out=datum(c,value); return DML_SERVICE_OK;
}
static dml_service_code scalar(inspection *c,dml_object_view v,const char *name,dml_datum_kind kind,dml_datum_view *out) {
  dml_object_id id,value; dml_service_code code=field(c,v,name,&id);
  if (code==DML_SERVICE_OK) code=literal(c,&id,&value,out);
  if (code==DML_SERVICE_OK && out->kind!=kind) code=shape(c->error,"wrong datum kind in builtin profile");
  return code;
}
static dml_service_code profile_link(inspection *c,dml_object_view v,const char *name,dml_object_id *out) {
  dml_object_id id; dml_service_code code=field(c,v,name,&id);
  if (code!=DML_SERVICE_OK) return code;
  dml_object_view n=object(c,DML_REC_NODE,&id);
  if (n.node_kind!=DML_NODE_SUBDAG) return shape(c->error,"builtin link must be a SUBDAG node");
  *out=n.reference; return DML_SERVICE_OK;
}
static dml_service_code charge(inspection *c,const dml_object_id *id) {
  for (size_t i=0;i<c->result.reached_count;i++) if (same(id,&c->result.reached[i])) return DML_SERVICE_OK;
  if (c->result.reached_count>=c->limits.profiles) return bound(c->error,"builtin.profiles","builtin reached profile limit exceeded");
  c->result.reached[c->result.reached_count++]=*id; return DML_SERVICE_OK;
}
static dml_service_code value(inspection *c,dml_object_view v,dml_builtin_profile *p) {
  dml_service_code code=field(c,v,"value",&p->node); dml_datum_view d;
  if (code==DML_SERVICE_OK) code=literal(c,&p->node,&p->datum,&d);
  if (code==DML_SERVICE_OK) { p->node_kind=DML_NODE_LITERAL; code=copy(&p->packed,packed(d),c->error); }
  return code;
}
static dml_service_code inspect_one(inspection *,const dml_object_id *,dml_builtin_role,dml_builtin_profile **);
static dml_service_code apply(inspection *,dml_bytes,const dml_builtin_profile *,const dml_builtin_profile *,dml_buffer *);
static dml_service_code child(inspection *c,dml_object_view v,const char *name,dml_builtin_role role,
    dml_object_id *id,dml_builtin_profile **out) {
  dml_service_code code=profile_link(c,v,name,id);
  return code==DML_SERVICE_OK?inspect_one(c,id,role,out):code;
}
static dml_service_code inspect_one(inspection *c,const dml_object_id *id,dml_builtin_role expected,dml_builtin_profile **out) {
  for (size_t i=0;i<c->result.profile_count;i++) if (same(id,&c->result.profiles[i].dag)) {
    if (c->state[i]==1) return shape(c->error,"cyclic builtin node profile");
    *out=&c->result.profiles[i];
    if (expected && (*out)->role!=expected) return shape(c->error,"unexpected builtin profile role");
    return DML_SERVICE_OK;
  }
  dml_service_code code=charge(c,id); if (code!=DML_SERVICE_OK) return code;
  size_t index=c->result.profile_count++;
  dml_builtin_profile *p=&c->result.profiles[index]; p->dag=*id; c->state[index]=1;
  dml_object_view v=object(c,DML_REC_DAG,id); dml_datum_view role;
  code=scalar(c,v,"role",DML_DATUM_STRING,&role); if (code!=DML_SERVICE_OK) return code;
  for (unsigned i=DML_BUILTIN_BINDING;i<=DML_BUILTIN_RETURN;i++) if (text(payload(role),roles[i])) p->role=(dml_builtin_role)i;
  if (!p->role) return shape(c->error,"unsupported builtin node role");
  if (expected && p->role!=expected) return shape(c->error,"unexpected builtin profile role");
  dml_object_id root; code=field(c,v,p->role==DML_BUILTIN_BINDING || p->role==DML_BUILTIN_TRACE?"role":"value",&root);
  if (code!=DML_SERVICE_OK) return code;
  if (!same(&root,&v.reference)) return shape(c->error,"builtin profile has wrong root");
  size_t count=p->role==DML_BUILTIN_BINDING?5:p->role==DML_BUILTIN_LITERAL?2:
    p->role==DML_BUILTIN_SOURCE?4:p->role==DML_BUILTIN_OPERATION || p->role==DML_BUILTIN_RETURN?5:SIZE_MAX;
  if (count!=SIZE_MAX && v.count!=count) return shape(c->error,"builtin profile has wrong binding count");
  dml_datum_view d; dml_builtin_profile *other=NULL,*args=NULL;
  if (p->role==DML_BUILTIN_BINDING) {
    const char *nulls[]={"adapter","interpreter","timeout-ms"};
    for (size_t i=0;i<3 && code==DML_SERVICE_OK;i++) code=scalar(c,v,nulls[i],DML_DATUM_NULL,&d);
    if (code==DML_SERVICE_OK) code=scalar(c,v,"source",DML_DATUM_URI,&d);
    if (code==DML_SERVICE_OK) code=copy(&p->source_uri,payload(d),c->error);
  } else if (p->role==DML_BUILTIN_TRACE) {
    if (!v.count) return shape(c->error,"invalid builtin trace shape");
    size_t n=v.count-1;
    if (n>c->limits.positions) return bound(c->error,"builtin.positions","invalid builtin trace position count");
    if (n) { p->positions=calloc(n,sizeof(*p->positions)); if (!p->positions) return memory(c->error); }
    p->position_count=n;
    for (size_t i=0;i<n && code==DML_SERVICE_OK;i++) {
      char name[24]; snprintf(name,sizeof(name),"call-%02u",(unsigned)i);
      code=child(c,v,name,DML_BUILTIN_OPERATION,&p->positions[i],&other);
    }
  } else {
    code=value(c,v,p); if (code!=DML_SERVICE_OK) return code;
    if (p->role==DML_BUILTIN_SOURCE) {
      code=profile_link(c,v,"source",&p->source_dag);
      if (code==DML_SERVICE_OK) code=charge(c,&p->source_dag);
      if (code==DML_SERVICE_OK) code=scalar(c,v,"name",DML_DATUM_STRING,&d);
      if (code==DML_SERVICE_OK) code=copy(&p->name,payload(d),c->error);
      if (code==DML_SERVICE_OK && (!lookup(object(c,DML_REC_DAG,&p->source_dag),payload(d),&p->source_node) || !same(&p->node,&p->source_node)))
        code=shape(c->error,"literal source node differs from named native binding");
    } else if (p->role==DML_BUILTIN_ARGUMENTS) {
      if (v.count<2 || (v.count-2)%2) return shape(c->error,"invalid builtin argument shape");
      size_t n=(v.count-2)/2;
      if (n>c->limits.arguments) return bound(c->error,"builtin.arguments.limit","invalid builtin argument count");
      if (n) { p->entries=calloc(n,sizeof(*p->entries)); if (!p->entries) return memory(c->error); }
      p->entry_count=n;
      dml_datum_view map=datum(c,&p->datum);
      if (map.kind!=DML_DATUM_MAP || map.count!=n) return shape(c->error,"argument MAP differs from actual source values");
      for (size_t i=0;i<n && code==DML_SERVICE_OK;i++) {
        char name[24]; dml_object_id key_node,key_id;
        snprintf(name,sizeof(name),"key-%02u",(unsigned)i); code=field(c,v,name,&key_node);
        if (code==DML_SERVICE_OK) code=literal(c,&key_node,&key_id,&d);
        if (code!=DML_SERVICE_OK) break;
        if (d.kind!=DML_DATUM_STRING) return shape(c->error,"builtin argument keys must be STRINGs");
        if (i) {
          dml_buffer previous=p->entries[i-1].key; size_t min=previous.len<d.payload_len?previous.len:d.payload_len;
          int cmp=min?memcmp(previous.data,d.payload,min):0;
          if (cmp>0 || (cmp==0 && previous.len>=d.payload_len)) return shape(c->error,"builtin argument keys must be distinct canonical STRINGs in order");
        }
        code=copy(&p->entries[i].key,payload(d),c->error);
        snprintf(name,sizeof(name),"source-%02u",(unsigned)i);
        if (code==DML_SERVICE_OK) code=child(c,v,name,0,&p->entries[i].source,&other);
        if (code!=DML_SERVICE_OK) break;
        if (!other->packed.data) return shape(c->error,"builtin argument source must be value-bearing");
        bool found=false;
        for (size_t j=0;j<map.count;j++) {
          dml_datum_map_entry pair; (void)dml_datum_view_map_entry(&map,j,&pair,NULL);
          if (same(&pair.key,&key_id) && same(&pair.value,&other->datum)) found=true;
        }
        if (!found) return shape(c->error,"argument MAP differs from actual source values");
      }
    } else if (p->role==DML_BUILTIN_OPERATION) {
      code=scalar(c,v,"func",DML_DATUM_URI,&d);
      if (code==DML_SERVICE_OK) code=copy(&p->func_uri,payload(d),c->error);
      if (code==DML_SERVICE_OK) code=child(c,v,"binding",DML_BUILTIN_BINDING,&p->binding,&other);
      if (code==DML_SERVICE_OK) code=child(c,v,"arguments",DML_BUILTIN_ARGUMENTS,&p->arguments,&args);
      dml_buffer computed={0};
      if (code==DML_SERVICE_OK) code=apply(c,(dml_bytes){p->func_uri.data,p->func_uri.len},other,args,&computed);
      if (code==DML_SERVICE_OK && (computed.len!=p->packed.len || memcmp(computed.data,p->packed.data,computed.len)))
        code=shape(c->error,"builtin operation value differs from fixed semantics");
      dml_buffer_free(&computed);
    } else if (p->role==DML_BUILTIN_RETURN) {
      code=child(c,v,"returned",0,&p->returned,&other);
      if (code==DML_SERVICE_OK && (!other->packed.data || !same(&p->datum,&other->datum))) code=shape(c->error,"builtin return value differs from returned node");
      if (code==DML_SERVICE_OK) code=child(c,v,"trace",DML_BUILTIN_TRACE,&p->trace,&other);
      if (code==DML_SERVICE_OK) code=child(c,v,"inputs",DML_BUILTIN_ARGUMENTS,&p->inputs,&other);
    }
  }
  if (code==DML_SERVICE_OK) { c->state[index]=2; *out=p; }
  return code;
}
static dml_builtin_profile *profile(inspection *c,const dml_object_id *id) {
  for (size_t i=0;i<c->result.profile_count;i++) if (same(id,&c->result.profiles[i].dag)) return &c->result.profiles[i];
  return NULL;
}
static dml_service_code map_members(inspection *c,const dml_builtin_profile *p,dml_datum_view *out) {
  *out=datum(c,&p->datum);
  if (out->kind!=DML_DATUM_MAP) return shape(c->error,"expected a MAP container");
  if (out->count>c->limits.map_entries) return bound(c->error,"builtin.map","builtin MAP entry limit exceeded");
  for (size_t i=0;i<out->count;i++) {
    dml_datum_map_entry pair; (void)dml_datum_view_map_entry(out,i,&pair,NULL);
    if (datum(c,&pair.key).kind!=DML_DATUM_STRING) return shape(c->error,"builtin MAP requires STRING keys");
  }
  return DML_SERVICE_OK;
}
static dml_service_code apply(inspection *c,dml_bytes func,const dml_builtin_profile *binding,
    const dml_builtin_profile *arguments,dml_buffer *out) {
  dml_bytes source={binding->source_uri.data,binding->source_uri.len};
  int h=handler(func,source);
  if (h<0) return fail(c->error,DML_SERVICE_UNSUPPORTED_PROFILE,DML_OK,"builtin.handler","unsupported builtin func/source pairing");
  static const char *const names[4][3]={{NULL,NULL,NULL},{"key","map","value"},{"key","map",NULL},{"index","list",NULL}};
  size_t n=h==0?0:h==1?3:2;
  if (arguments->entry_count!=n) return shape(c->error,"builtin exact argument names differ");
  dml_builtin_profile *a[3]={0};
  for (size_t i=0;i<n;i++) {
    if (!text((dml_bytes){arguments->entries[i].key.data,arguments->entries[i].key.len},names[h][i]))
      return shape(c->error,"builtin exact argument names differ");
    a[i]=profile(c,&arguments->entries[i].source);
  }
  dml_error cause={0}; dml_status status=DML_OK;
  if (h==0) status=dml_datum_encode(&(dml_datum_input){.kind=DML_DATUM_MAP},out,&cause);
  else if (h==1 || h==2) {
    if (datum(c,&a[0]->datum).kind!=DML_DATUM_STRING) return shape(c->error,"builtin key must be STRING");
    dml_datum_view map; dml_service_code code=map_members(c,a[1],&map); if (code!=DML_SERVICE_OK) return code;
    dml_datum_map_entry pairs[DML_BUILTIN_MAX_MAP_ENTRIES+1]; bool found=false; dml_object_id selected={0};
    for (size_t i=0;i<map.count;i++) {
      (void)dml_datum_view_map_entry(&map,i,&pairs[i],NULL);
      if (same(&pairs[i].key,&a[0]->datum)) { found=true; selected=pairs[i].value; }
    }
    if (h==2) {
      if (!found) return fail(c->error,DML_SERVICE_NOT_FOUND,DML_NOT_FOUND,"builtin.computation","missing MAP key");
      return copy(out,packed(datum(c,&selected)),c->error);
    }
    if (found) return fail(c->error,DML_SERVICE_CONFLICT,DML_OK,"builtin.computation","duplicate canonical key");
    if (map.count>=c->limits.map_entries) return bound(c->error,"builtin.map","builtin MAP entry limit exceeded");
    pairs[map.count]=(dml_datum_map_entry){a[0]->datum,a[2]->datum};
    status=dml_datum_encode(&(dml_datum_input){.kind=DML_DATUM_MAP,.value.map={pairs,map.count+1}},out,&cause);
  } else {
    dml_datum_view index=datum(c,&a[0]->datum),list=datum(c,&a[1]->datum);
    if (list.kind!=DML_DATUM_LIST) return shape(c->error,"expected a LIST container");
    if (index.kind!=DML_DATUM_I64) return shape(c->error,"expected an I64 value");
    uint64_t position=dml_read_u64_le(index.payload);
    if (position>=list.count) return bound(c->error,"builtin.computation","LIST index out of range");
    dml_object_id selected; (void)dml_datum_view_id(&list,(size_t)position,&selected,NULL);
    return copy(out,packed(datum(c,&selected)),c->error);
  }
  return status==DML_OK?DML_SERVICE_OK:dml_service_from_core(c->error,&cause,"builtin.evaluate",false);
}
static dml_service_code start(inspection *c,dml_txn *t,const dml_builtin_limits *limits,
    const dml_object_id *prior,size_t n,dml_service_error *e) {
  c->checked.txn=t; c->checked.visit_limit=limits->visits; c->limits=*limits; c->error=e;
  c->result.profiles=calloc(limits->profiles,sizeof(*c->result.profiles));
  c->result.reached=calloc(limits->profiles,sizeof(*c->result.reached));
  if (!c->result.profiles || !c->result.reached) return memory(e);
  for (size_t i=0;i<n;i++) { dml_service_code code=charge(c,&prior[i]); if (code!=DML_SERVICE_OK) return code; }
  return DML_SERVICE_OK;
}
static dml_service_code finish(inspection *c,dml_service_code code) {
  dml_service_error local={0}; dml_service_error *e=c->error?c->error:&local;
  if (c->checked.failure.code!=DML_SERVICE_OK) { code=c->checked.failure.code; *e=c->checked.failure; }
  if (code==DML_SERVICE_INVALID_BOUNDS && strcmp(e->detail,"typed object visit ceiling exceeded")==0)
    snprintf(e->stage,sizeof(e->stage),"builtin.visits");
  if (code==DML_SERVICE_OK) dml_service_error_clear(e);
  int cleanup=dml_checked_dag_close(&c->checked,e);
  if (code==DML_SERVICE_OK && cleanup) {
    e->code=DML_SERVICE_RESOURCE_ERROR; e->cause=DML_STORAGE_ERROR; e->native_code=e->cleanup_native_code;
    snprintf(e->stage,sizeof(e->stage),"builtin.cleanup");
    snprintf(e->detail,sizeof(e->detail),"private builtin scratch cleanup failed"); code=e->code;
  }
  return code;
}
dml_service_code dml_builtin_inspect(dml_txn *t,const dml_object_id *dag,
    const dml_builtin_limits *limits,const dml_object_id *prior,size_t n,
    dml_builtin_graph *out,dml_service_error *e) {
  dml_service_code code=operands(t,dag,NULL,(dml_bytes){0},limits,prior,n,out,sizeof(*out),false,e);
  if (code!=DML_SERVICE_OK) return code;
  inspection c={0}; code=start(&c,t,limits,prior,n,e); dml_builtin_profile *root=NULL;
  if (code==DML_SERVICE_OK) code=dml_checked_dag_require(&c.checked,DML_REC_DAG,dag,e);
  if (code==DML_SERVICE_OK) code=inspect_one(&c,dag,0,&root);
  code=finish(&c,code);
  if (code==DML_SERVICE_OK) { c.result.root=*dag; *out=c.result; c.result=(dml_builtin_graph){0}; }
  dml_builtin_graph_free(&c.result); return code;
}
static dml_service_code publish(dml_txn *t,dml_builtin_value *v,dml_service_error *e) {
  dml_error cause={0}; dml_status status=dml_txn_put_datum(t,v->packed.data,v->packed.len,&v->datum,&cause);
  dml_buffer node={0};
  if (status==DML_OK) status=dml_object_encode(&(dml_object_input){.type=DML_REC_NODE,
      .value.node={DML_NODE_LITERAL,v->datum}},&node,&cause);
  if (status==DML_OK) status=dml_txn_put_object(t,DML_REC_NODE,node.data,node.len,&v->node,&cause);
  dml_buffer_free(&node); v->node_kind=DML_NODE_LITERAL;
  return status==DML_OK?DML_SERVICE_OK:dml_service_from_core(e,&cause,"builtin.write",false);
}
dml_service_code dml_builtin_evaluate(dml_txn *t,dml_bytes func,const dml_object_id *binding,
    const dml_object_id *args,const dml_builtin_limits *limits,dml_builtin_value *out,dml_service_error *e) {
  dml_service_code code=operands(t,binding,args,func,limits,NULL,0,out,sizeof(*out),true,e);
  if (code!=DML_SERVICE_OK) return poison(t,code);
  if (!args || !func.data) return poison(t,invalid(e,"builtin arguments and func bytes required"));
  inspection c={0}; dml_builtin_profile *b=NULL,*a=NULL; dml_builtin_value result={0};
  code=start(&c,t,limits,NULL,0,e);
  if (code==DML_SERVICE_OK) code=dml_checked_dag_require(&c.checked,DML_REC_DAG,binding,e);
  if (code==DML_SERVICE_OK) code=dml_checked_dag_require(&c.checked,DML_REC_DAG,args,e);
  if (code==DML_SERVICE_OK) code=inspect_one(&c,binding,DML_BUILTIN_BINDING,&b);
  if (code==DML_SERVICE_OK) code=inspect_one(&c,args,DML_BUILTIN_ARGUMENTS,&a);
  if (code==DML_SERVICE_OK) code=apply(&c,func,b,a,&result.packed);
  /* Sticky scratch failures and cleanup are checked before the first write. */
  code=finish(&c,code); dml_builtin_graph_free(&c.result);
  if (code==DML_SERVICE_OK) code=publish(t,&result,e);
  if (code==DML_SERVICE_OK) { *out=result; result=(dml_builtin_value){0}; dml_service_error_clear(e); }
  dml_builtin_value_free(&result); return poison(t,code);
}
dml_service_code dml_builtin_recompute(dml_txn *t,const dml_object_id *dag,
    const dml_builtin_limits *limits,dml_builtin_value *out,dml_service_error *e) {
  dml_service_code code=operands(t,dag,NULL,(dml_bytes){0},limits,NULL,0,out,sizeof(*out),true,e);
  if (code!=DML_SERVICE_OK) return poison(t,code);
  dml_builtin_graph graph={0}; code=dml_builtin_inspect(t,dag,limits,NULL,0,&graph,e);
  dml_builtin_value result={0};
  if (code==DML_SERVICE_OK) {
    dml_builtin_profile *p=&graph.profiles[0];
    if (!p->packed.data) code=shape(e,"recomputation requires a value-bearing builtin profile");
    else { result.packed=p->packed; p->packed=(dml_buffer){0}; }
  }
  dml_builtin_graph_free(&graph);
  if (code==DML_SERVICE_OK) code=publish(t,&result,e);
  if (code==DML_SERVICE_OK) { *out=result; result=(dml_builtin_value){0}; dml_service_error_clear(e); }
  dml_builtin_value_free(&result); return poison(t,code);
}
