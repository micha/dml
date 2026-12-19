#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include "dml/author.h"
#include "author_internal.h"
#include "checked_dag.h"
#include "profile_internal.h"
#include "repo_internal.h"
#include "repo_storage.h"
#include "service_internal.h"

typedef struct { dml_object_id id; size_t index; } datum_lookup;
typedef struct { dml_object_id id; bool error; } external_datum;
struct dml_author_nodes_plan {
  dml_author_node *nodes;
  size_t count, root, *order;
  dml_profile_datum_graph datums;
  datum_lookup *sorted;
  external_datum *external;
  size_t external_count, *datum_order, datum_order_count, constructed_records;
  uint64_t constructed_bytes;
};
static bool overlap(const void *a,size_t n,const void *b,size_t m) {
  if (!a || !b || !n || !m) return false;
  uintptr_t x=(uintptr_t)a,y=(uintptr_t)b;
  return x<=y ? y-x<n : x-y<m;
}
static size_t span(size_t n,size_t w) { return n<=SIZE_MAX/w?n*w:SIZE_MAX; }
static bool zero(const void *p,size_t n) {
  const uint8_t *b=p; for (size_t i=0;i<n;i++) if (b[i]) return false; return true;
}
static dml_service_code invalid(dml_service_error *e,const char *s) {
  return dml_service_fail(e,DML_SERVICE_INVALID_ARGUMENT,DML_INVALID_ARGUMENT,0,"author.arguments",s);
}
static dml_service_code bounds(dml_service_error *e,const char *s) {
  return dml_service_fail(e,DML_SERVICE_INVALID_BOUNDS,DML_INVALID_BOUNDS,0,"author.bounds",s);
}
static dml_service_code memory(dml_service_error *e) {
  return dml_service_fail(e,DML_SERVICE_RESOURCE_ERROR,DML_OUT_OF_MEMORY,0,"author.allocation","allocating captured authoring state");
}
static dml_service_code core(dml_service_error *e,const dml_error *c,const char *stage,bool stored) {
  if (c->code==DML_INVALID_BOUNDS)
    return dml_service_fail(e,DML_SERVICE_INVALID_BOUNDS,c->code,c->native_code,stage,c->detail);
  if (c->code==DML_INVALID_STATE)
    return dml_service_fail(e,DML_SERVICE_CONFLICT,c->code,c->native_code,stage,c->detail);
  return dml_service_from_core(e,c,stage,stored);
}
static dml_service_code poison(dml_txn *t,dml_service_code c) {
  if (t && t->mode==DML_TXN_WRITE && c!=DML_SERVICE_OK) t->poisoned=1;
  return c;
}
static bool txn_overlap(const dml_txn *t,const void *p,size_t n) {
  return t && (overlap(p,n,t,sizeof(*t)) || overlap(p,n,t->repo,sizeof(*t->repo)));
}
static bool plan_overlap(const dml_author_nodes_plan *p,const void *v,size_t n) {
  if (!p) return false;
  if (overlap(v,n,p,sizeof(*p)) || overlap(v,n,p->nodes,p->count*sizeof(*p->nodes)) ||
      overlap(v,n,p->order,p->count*sizeof(*p->order)) ||
      overlap(v,n,p->datums.items,p->datums.count*sizeof(*p->datums.items)) ||
      overlap(v,n,p->sorted,p->datums.count*sizeof(*p->sorted)) ||
      overlap(v,n,p->external,p->external_count*sizeof(*p->external)) ||
      overlap(v,n,p->datum_order,p->datums.count*sizeof(*p->datum_order))) return true;
  for (size_t i=0;i<p->count;i++) if (overlap(v,n,p->nodes[i].sources,p->nodes[i].source_count*sizeof(size_t))) return true;
  for (size_t i=0;i<p->datums.count;i++) if (overlap(v,n,p->datums.items[i].packed.data,p->datums.items[i].packed.len)) return true;
  return false;
}
static bool capture_overlap(const dml_author_capture *p,const void *v,size_t n) {
  if (!p) return false;
  if (overlap(v,n,p,sizeof(*p)) || overlap(v,n,p->tree.data,p->tree.len) ||
      overlap(v,n,p->bindings,p->binding_count*sizeof(*p->bindings)) ||
      overlap(v,n,p->pins,p->pin_count*sizeof(*p->pins))) return true;
  for (size_t i=0;i<p->binding_count;i++) if (overlap(v,n,p->bindings[i].name.data,p->bindings[i].name.len)) return true;
  return false;
}
void dml_author_nodes_plan_free(dml_author_nodes_plan *p) {
  if (!p) return;
  if (p->nodes) for (size_t i=0;i<p->count;i++) free((void *)p->nodes[i].sources);
  free(p->nodes); free(p->order); free(p->sorted); free(p->external); free(p->datum_order);
  dml_profile_datum_graph_free(&p->datums); free(p);
}
size_t dml_author_nodes_plan_count(const dml_author_nodes_plan *p) { return p?p->count:0; }
void dml_author_nodes_result_free(dml_author_nodes_result *r) {
  if (r) { free(r->ids); *r=(dml_author_nodes_result){0}; }
}
static int datum_compare(const void *a,const void *b) { return memcmp(a,b,sizeof(dml_object_id)); }
static dml_service_code add_external(dml_author_nodes_plan *p,const dml_object_id *id,bool error,dml_service_error *e) {
  datum_lookup *found=p->datums.count?bsearch(id,p->sorted,p->datums.count,sizeof(*p->sorted),datum_compare):NULL;
  if (found) {
    if (error) {
      const dml_buffer *b=&p->datums.items[found->index].packed; dml_datum_view view;
      (void)dml_datum_decode(b->data,b->len,&view,NULL);
      if (view.kind!=DML_DATUM_ERROR) return invalid(e,"Error cause/context identity is not an ERROR datum");
    }
  } else p->external[p->external_count++]=(external_datum){*id,error};
  return DML_SERVICE_OK;
}
static size_t datum_edges(dml_datum_view v) {
  return v.kind==DML_DATUM_ERROR?1:v.kind==DML_DATUM_MAP?v.count*2:
    v.kind==DML_DATUM_LIST || v.kind==DML_DATUM_SET || v.kind==DML_DATUM_MULTISET?v.count:0;
}
static dml_object_id datum_child(dml_datum_view v,size_t i) {
  dml_object_id id;
  if (v.kind==DML_DATUM_MAP) {
    dml_datum_map_entry entry; (void)dml_datum_view_map_entry(&v,i/2,&entry,NULL);
    id=i%2?entry.value:entry.key;
  } else (void)dml_datum_view_id(&v,i,&id,NULL);
  return id;
}
/* Individually valid M08 plans may construct each other's external IDs. Order
 * their union by typed dependencies, not by supplied-plan order. Duplicate rows
 * share one canonical state and are written once. */
static dml_service_code order_datums(dml_author_nodes_plan *p,dml_service_error *e) {
  size_t n=p->datums.count;
  if (!n) return DML_SERVICE_OK;
  typedef struct { size_t index,next; } frame;
  frame *stack=malloc(n*sizeof(*stack)); uint8_t *state=calloc(n,1);
  size_t *height=calloc(n,sizeof(*height)); p->datum_order=malloc(n*sizeof(*p->datum_order));
  dml_datum_view *views=calloc(n,sizeof(*views));
  dml_service_code code=DML_SERVICE_OK;
  if (!stack || !state || !height || !p->datum_order || !views) code=memory(e);
  for (size_t i=0;i<n && code==DML_SERVICE_OK;i++) {
    const dml_buffer *b=&p->datums.items[i].packed;
    (void)dml_datum_decode(b->data,b->len,&views[i],NULL);
    if (i && !memcmp(&p->sorted[i-1].id,&p->sorted[i].id,sizeof(dml_object_id))) {
      const dml_buffer *a=&p->datums.items[p->sorted[i-1].index].packed;
      const dml_buffer *b2=&p->datums.items[p->sorted[i].index].packed;
      if (a->len!=b2->len || memcmp(a->data,b2->data,a->len)) code=invalid(e,"conflicting copied datum identity");
    }
  }
  for (size_t root=0;root<n && code==DML_SERVICE_OK;root++) {
    if (root && !memcmp(&p->sorted[root-1].id,&p->sorted[root].id,sizeof(dml_object_id))) continue;
    datum_lookup *canonical=bsearch(&p->sorted[root].id,p->sorted,n,sizeof(*p->sorted),datum_compare);
    size_t index=canonical->index,depth=0;
    if (state[index]==2) continue;
    stack[depth++]=(frame){index,0}; state[index]=1;
    while (depth && code==DML_SERVICE_OK) {
      frame *f=&stack[depth-1]; dml_datum_view view=views[f->index];
      size_t edges=datum_edges(view);
      if (f->next<edges) {
        dml_object_id id=datum_child(view,f->next++);
        datum_lookup *child=bsearch(&id,p->sorted,n,sizeof(*p->sorted),datum_compare);
        if (!child || state[child->index]==2) continue;
        if (state[child->index]==1) { code=invalid(e,"cycle in combined datum plans"); break; }
        if (depth>=DML_AUTHOR_DEPTH_LIMIT) { code=bounds(e,"combined datum depth ceiling exceeded"); break; }
        stack[depth++]=(frame){child->index,0}; state[child->index]=1;
      } else {
        size_t h=1;
        for (size_t i=0;i<edges;i++) {
          dml_object_id id=datum_child(view,i);
          datum_lookup *child=bsearch(&id,p->sorted,n,sizeof(*p->sorted),datum_compare);
          size_t child_height=child?height[child->index]:1;
          if (child_height>=h) h=child_height+1;
        }
        if (h>DML_AUTHOR_DEPTH_LIMIT) { code=bounds(e,"combined datum depth ceiling exceeded"); break; }
        height[f->index]=h; state[f->index]=2;
        p->datum_order[p->datum_order_count++]=f->index; depth--;
      }
    }
  }
  free(stack); free(state); free(height); free(views); return code;
}
static dml_service_code profile_bytes(dml_profile_role role,size_t sources,uint64_t *out,dml_service_error *e) {
  size_t dag=89;
  for (size_t i=0;i<sources;i++) {
    char label[DML_NAME_MAX_SIZE+1]; (void)dml_author_profile_source_name(role,i,label);
    size_t add=20+strlen(label);
    if (dag>DML_AUTHOR_RECORD_LIMIT || add>DML_AUTHOR_RECORD_LIMIT-dag) return bounds(e,"profile record ceiling exceeded");
    dag+=add;
  }
  if (dag>DML_AUTHOR_RECORD_LIMIT) return bounds(e,"profile record ceiling exceeded");
  *out=(uint64_t)dag+160+strlen(dml_profile_role_name(role));
  return DML_SERVICE_OK;
}
/* Input plans are opaque valid M08 handles. Check all borrowed spans before
 * touching error/output so alias rejection cannot corrupt caller inputs. */
dml_service_code dml_author_nodes_plan_create(const dml_author_node *v,size_t n,
    size_t root,const dml_author_plan *const *datums,size_t dn,
    dml_author_nodes_plan **out,dml_service_error *e) {
  return dml_author_nodes_plan_create_many(v,n,&root,1,datums,dn,out,e);
}
dml_service_code dml_author_nodes_plan_create_many(const dml_author_node *v,size_t n,
    const size_t *roots,size_t rn,const dml_author_plan *const *datums,size_t dn,
    dml_author_nodes_plan **out,dml_service_error *e) {
  if (overlap(e,e?sizeof(*e):0,v,span(n,sizeof(*v))) ||
      overlap(e,e?sizeof(*e):0,datums,span(dn,sizeof(*datums))) ||
      overlap(e,e?sizeof(*e):0,roots,span(rn,sizeof(*roots))) ||
      overlap(e,e?sizeof(*e):0,out,out?sizeof(*out):0)) return DML_SERVICE_INVALID_ARGUMENT;
  if (n>DML_AUTHOR_VALUE_LIMIT || dn>DML_AUTHOR_VALUE_LIMIT || rn>DML_AUTHOR_VALUE_LIMIT ||
      n>SIZE_MAX/sizeof(*v) || dn>SIZE_MAX/sizeof(*datums) || rn>SIZE_MAX/sizeof(*roots))
    return bounds(e,"staged node/datum plan count ceiling exceeded");
  if (v) for (size_t i=0;i<n;i++)
    if (overlap(e,e?sizeof(*e):0,v[i].sources,span(v[i].source_count,sizeof(size_t)))) return DML_SERVICE_INVALID_ARGUMENT;
  if (datums) for (size_t i=0;i<dn;i++) {
    if (dml_author_plan_aliases(datums[i],e,e?sizeof(*e):0)) return DML_SERVICE_INVALID_ARGUMENT;
    const dml_profile_datum_graph *g=dml_author_plan_datums(datums[i]);
    if (g && (overlap(e,e?sizeof(*e):0,g,sizeof(*g)) || overlap(e,e?sizeof(*e):0,g->items,span(g->count,sizeof(*g->items))))) return DML_SERVICE_INVALID_ARGUMENT;
    if (g) for (size_t j=0;j<g->count;j++) if (overlap(e,e?sizeof(*e):0,g->items[j].packed.data,g->items[j].packed.len)) return DML_SERVICE_INVALID_ARGUMENT;
  }
  if (!v || !n || !roots || !rn || !out || *out || (dn && !datums) ||
      overlap(out,sizeof(*out),v,n*sizeof(*v)) || overlap(out,sizeof(*out),datums,dn*sizeof(*datums)) ||
      overlap(out,sizeof(*out),roots,rn*sizeof(*roots)))
    return invalid(e,"frozen reachable nodes and empty separate output required");
  for (size_t i=0;i<rn;i++) if (roots[i]>=n) return invalid(e,"staged root index outside plan");
  size_t members=0,rows=0,external_capacity=n,datum_members=0; uint64_t bytes=0;
  if (external_capacity>DML_AUTHOR_MEMBER_LIMIT) return bounds(e,"staged identity ceiling exceeded");
  for (size_t i=0;i<n;i++) {
    const dml_author_node *x=&v[i];
    if (x->kind<DML_AUTHOR_NODE_STORED || x->kind>DML_AUTHOR_NODE_PROFILE ||
        (x->kind!=DML_AUTHOR_NODE_PROFILE && (x->source_count || x->role!=DML_PROFILE_NONE)) ||
        ((x->kind==DML_AUTHOR_NODE_DATUM || x->kind==DML_AUTHOR_NODE_PROFILE) &&
         x->node_kind!=DML_NODE_LITERAL && x->node_kind!=DML_NODE_ERROR) ||
        (x->kind==DML_AUTHOR_NODE_PROFILE && (x->role<=DML_PROFILE_NONE || x->role>DML_PROFILE_MULTISET_GET ||
          x->role==DML_PROFILE_WIP || (x->role==DML_PROFILE_MAP && x->source_count%2) ||
          (x->role>DML_PROFILE_MAP && x->role<DML_PROFILE_WIP && x->source_count!=2) ||
          (x->role==DML_PROFILE_MAP_INSERT && x->source_count!=3) ||
          (x->role==DML_PROFILE_MULTISET_GET && x->source_count!=2))))
      return invalid(e,"invalid staged node/profile operands");
    if (x->source_count>DML_AUTHOR_MEMBER_LIMIT-members || x->source_count>SIZE_MAX/sizeof(size_t)) return bounds(e,"staged edge ceiling exceeded");
    members+=x->source_count;
    if ((x->source_count && !x->sources) || overlap(out,sizeof(*out),x->sources,x->source_count*sizeof(size_t))) return invalid(e,"invalid or overlapping source array");
    for (size_t j=0;j<x->source_count;j++) if (x->sources[j]>=n) return invalid(e,"staged source index outside plan");
  }
  for (size_t i=0;i<dn;i++) {
    const dml_profile_datum_graph *g=dml_author_plan_datums(datums[i]);
    if (!g) return invalid(e,"null datum plan");
    if (dml_author_plan_aliases(datums[i],out,sizeof(*out))) return invalid(e,"output overlaps datum plan storage");
    size_t value_count=dml_author_plan_value_count(datums[i]);
    if (value_count>DML_AUTHOR_MEMBER_LIMIT-external_capacity) return bounds(e,"copied datum identity ceiling exceeded");
    external_capacity+=value_count;
    if (overlap(out,sizeof(*out),g,sizeof(*g)) || overlap(out,sizeof(*out),g->items,g->count*sizeof(*g->items))) return invalid(e,"output overlaps datum plan");
    if (g->count>DML_AUTHOR_VALUE_LIMIT-rows) return bounds(e,"copied datum row ceiling exceeded");
    rows+=g->count;
    for (size_t j=0;j<g->count;j++) {
      const dml_buffer *b=&g->items[j].packed;
      dml_datum_view view; (void)dml_datum_decode(b->data,b->len,&view,NULL);
      size_t edges=datum_edges(view);
      if (edges>DML_AUTHOR_MEMBER_LIMIT-datum_members) return bounds(e,"combined datum edge ceiling exceeded");
      datum_members+=edges;
      if (overlap(out,sizeof(*out),b->data,b->len)) return invalid(e,"output overlaps datum bytes");
      if (b->len>DML_AUTHOR_RECORD_LIMIT || b->len>DML_AUTHOR_BYTE_LIMIT-bytes) return bounds(e,"copied datum byte ceiling exceeded");
      bytes+=b->len;
    }
  }
  uint64_t constructed_bytes=bytes; size_t constructed_records=rows;
  for (size_t i=0;i<n;i++) {
    if (v[i].kind==DML_AUTHOR_NODE_STORED) continue;
    uint64_t add=40; size_t records=1;
    if (v[i].kind==DML_AUTHOR_NODE_PROFILE) {
      dml_service_code code=profile_bytes(v[i].role,v[i].source_count,&add,e);
      if (code!=DML_SERVICE_OK) return code;
      records=5;
    } else if (DML_AUTHOR_RECORD_LIMIT<40) return bounds(e,"node record ceiling exceeded");
    if (records>DML_AUTHOR_VALUE_LIMIT-constructed_records) return bounds(e,"constructed staged record ceiling exceeded");
    constructed_records+=records;
    if (add>DML_AUTHOR_BYTE_LIMIT-constructed_bytes) return bounds(e,"constructed staged byte ceiling exceeded");
    constructed_bytes+=add;
  }
  /* Account for all copied plan arrays, including topology, before allocation. */
  uint64_t metadata=(uint64_t)n*(sizeof(*v)+4*sizeof(size_t)+1)+(uint64_t)members*sizeof(size_t)+
    (uint64_t)rows*(sizeof(dml_profile_datum)+sizeof(datum_lookup)+sizeof(dml_datum_view)+4*sizeof(size_t)+1)+(uint64_t)external_capacity*sizeof(external_datum);
  if (metadata>DML_AUTHOR_BYTE_LIMIT-bytes) return bounds(e,"staged plan byte ceiling exceeded");
  dml_author_nodes_plan *p=calloc(1,sizeof(*p));
  if (!p) return memory(e);
  p->count=n; p->root=roots[0]; p->constructed_bytes=constructed_bytes; p->constructed_records=constructed_records;
  p->nodes=calloc(n,sizeof(*p->nodes)); p->order=malloc(n*sizeof(*p->order));
  uint8_t *state=calloc(n,1); size_t *height=calloc(n,sizeof(*height));
  typedef struct { size_t i,next; } frame;
  frame *stack=malloc(n*sizeof(*stack));
  dml_service_code code=DML_SERVICE_OK;
  if (!p->nodes || !p->order || !state || !height || !stack) code=memory(e);
  for (size_t i=0;i<n && code==DML_SERVICE_OK;i++) {
    p->nodes[i]=v[i]; p->nodes[i].sources=NULL;
    if (v[i].source_count) {
      size_t *copy=malloc(v[i].source_count*sizeof(*copy));
      if (!copy) { code=memory(e); break; }
      memcpy(copy,v[i].sources,v[i].source_count*sizeof(*copy)); p->nodes[i].sources=copy;
    }
  }
  size_t depth=0,done=0,next_root=0;
  while (code==DML_SERVICE_OK && (depth || next_root<rn)) {
    if (!depth) {
      size_t root=roots[next_root++];
      if (state[root]==2) continue;
      stack[depth++]=(frame){root,0}; state[root]=1;
    }
    frame *f=&stack[depth-1]; const dml_author_node *x=&p->nodes[f->i];
    if (f->next<x->source_count) {
      size_t next=x->sources[f->next++];
      if (state[next]==1) { code=invalid(e,"cycle in staged provenance"); break; }
      if (state[next]==2) continue;
      if (depth>=DML_AUTHOR_DEPTH_LIMIT) { code=bounds(e,"staged provenance depth ceiling exceeded"); break; }
      stack[depth++]=(frame){next,0}; state[next]=1;
    } else {
      size_t h=1;
      for (size_t j=0;j<x->source_count;j++) if (height[x->sources[j]]>=h) h=height[x->sources[j]]+1;
      if (h>DML_AUTHOR_DEPTH_LIMIT) { code=bounds(e,"staged provenance depth ceiling exceeded"); break; }
      height[f->i]=h; p->order[done++]=f->i; state[f->i]=2; depth--;
    }
  }
  if (code==DML_SERVICE_OK && done!=n) code=invalid(e,"unreachable staged node rows");
  if (code==DML_SERVICE_OK && rows) {
    p->datums.items=calloc(rows,sizeof(*p->datums.items));
    if (!p->datums.items) code=memory(e);
  }
  for (size_t i=0;i<dn && code==DML_SERVICE_OK;i++) {
    const dml_profile_datum_graph *g=dml_author_plan_datums(datums[i]);
    for (size_t j=0;j<g->count && code==DML_SERVICE_OK;j++) {
      dml_profile_datum *r=&p->datums.items[p->datums.count];
      r->id=g->items[j].id; r->packed.len=g->items[j].packed.len;
      r->packed.data=malloc(r->packed.len);
      if (!r->packed.data) { code=memory(e); break; }
      memcpy(r->packed.data,g->items[j].packed.data,r->packed.len); p->datums.count++;
    }
  }
  if (code==DML_SERVICE_OK && rows) {
    p->sorted=malloc(rows*sizeof(*p->sorted));
    if (!p->sorted) code=memory(e);
    else {
      for (size_t i=0;i<rows;i++) p->sorted[i]=(datum_lookup){p->datums.items[i].id,i};
      qsort(p->sorted,rows,sizeof(*p->sorted),datum_compare);
    }
  }
  if (code==DML_SERVICE_OK) code=order_datums(p,e);
  if (code==DML_SERVICE_OK) {
    p->external=calloc(external_capacity,sizeof(*p->external));
    if (!p->external) code=memory(e);
  }
  for (size_t i=0;i<dn && code==DML_SERVICE_OK;i++) {
    size_t count=dml_author_plan_value_count(datums[i]);
    for (size_t j=0;j<count && code==DML_SERVICE_OK;j++) {
      bool error=false; const dml_object_id *id=dml_author_plan_external(datums[i],j,&error);
      if (id) code=add_external(p,id,error,e);
    }
  }
  for (size_t i=0;i<n && code==DML_SERVICE_OK;i++)
    if (v[i].kind==DML_AUTHOR_NODE_DATUM || v[i].kind==DML_AUTHOR_NODE_PROFILE)
      code=add_external(p,&v[i].target,false,e);
  free(state); free(height); free(stack);
  if (code!=DML_SERVICE_OK) { dml_author_nodes_plan_free(p); return code; }
  *out=p; dml_service_error_clear(e); return DML_SERVICE_OK;
}
static dml_service_code put(dml_txn *t,const dml_object_input *in,dml_object_id *out,dml_service_error *e) {
  size_t bytes=in->type==DML_REC_NODE?40:in->type==DML_REC_TREE?24:40;
  size_t n=in->type==DML_REC_TREE?in->value.tree.count:in->type==DML_REC_DAG?in->value.dag.count:in->type==DML_REC_COMMIT?in->value.commit.parents.count:0;
  for (size_t i=0;i<n;i++) {
    size_t add=in->type==DML_REC_TREE?20+in->value.tree.items[i].name.len:
      in->type==DML_REC_DAG?20+in->value.dag.items[i].name.len:16;
    if (bytes>DML_AUTHOR_RECORD_LIMIT || add>DML_AUTHOR_RECORD_LIMIT-bytes) return bounds(e,"authored object record ceiling exceeded");
    bytes+=add;
  }
  if (bytes>DML_AUTHOR_RECORD_LIMIT || bytes>DML_AUTHOR_BYTE_LIMIT) return bounds(e,"authored object byte ceiling exceeded");
  dml_buffer b={0}; dml_error c={0}; dml_status s=dml_object_encode(in,&b,&c);
  if (s==DML_OK && b.len>DML_AUTHOR_RECORD_LIMIT) { dml_buffer_free(&b); return bounds(e,"authored object record ceiling exceeded"); }
  if (s==DML_OK) s=dml_txn_put_object(t,in->type,b.data,b.len,out,&c);
  dml_buffer_free(&b); return s==DML_OK?DML_SERVICE_OK:core(e,&c,"author.write",false);
}
dml_service_code dml_author_nodes_write(dml_txn *t,const dml_author_nodes_plan *p,
    dml_author_nodes_result *out,dml_service_error *e) {
  if (txn_overlap(t,e,e?sizeof(*e):0) || plan_overlap(p,e,e?sizeof(*e):0) ||
      overlap(e,e?sizeof(*e):0,out,out?sizeof(*out):0)) return poison(t,DML_SERVICE_INVALID_ARGUMENT);
  if (!t || t->mode!=DML_TXN_WRITE || t->poisoned || !p || !out || !zero(out,sizeof(*out)) ||
      txn_overlap(t,out,sizeof(*out)) || plan_overlap(p,out,sizeof(*out)))
    return poison(t,invalid(e,"caller writer, staged plan and empty separate result required"));
  dml_author_nodes_result r={.count=p->count}; r.ids=calloc(p->count,sizeof(*r.ids));
  if (!r.ids) return poison(t,memory(e));
  dml_service_code code=DML_SERVICE_OK; dml_error c={0};
  /* All external datum constraints copied from M08 are checked before puts,
   * including Error cause/context kinds and external-only root plans. */
  dml_checked_dag graph={.txn=t};
  for (size_t i=0;i<p->external_count && code==DML_SERVICE_OK;i++) {
    const external_datum *x=&p->external[i];
    code=dml_checked_dag_require(&graph,DML_REC_DATUM,&x->id,e);
    if (code==DML_SERVICE_OK && x->error) {
      const dml_checked_row *row=dml_checked_dag_row(&graph,DML_REC_DATUM,&x->id);
      dml_datum_view datum={0};
      if (graph.failure.code==DML_SERVICE_OK) (void)dml_datum_decode(row->packed.data,row->packed.len,&datum,NULL);
      if (graph.failure.code!=DML_SERVICE_OK) { code=graph.failure.code; if (e) *e=graph.failure; }
      else if (datum.kind!=DML_DATUM_ERROR) code=invalid(e,"Error cause/context identity is not an ERROR datum");
    }
  }
  /* Share source validation before any put, then release all borrowed pages. */
  for (size_t i=0;i<p->count && code==DML_SERVICE_OK;i++) {
    const dml_author_node *n=&p->nodes[i];
    if (n->kind==DML_AUTHOR_NODE_STORED || n->kind==DML_AUTHOR_NODE_DAG)
      code=dml_profile_validate_checked_source(&graph,n->kind==DML_AUTHOR_NODE_DAG?DML_REC_DAG:DML_REC_NODE,&n->target,e);
  }
  if (graph.failure.code!=DML_SERVICE_OK) { code=graph.failure.code; if (e) *e=graph.failure; }
  dml_service_error cleanup={0}; dml_service_error *diagnostic=e?e:&cleanup;
  if (code==DML_SERVICE_OK) dml_service_error_clear(diagnostic);
  int cleanup_code=dml_checked_dag_close(&graph,diagnostic);
  if (code==DML_SERVICE_OK && cleanup_code) {
    diagnostic->code=DML_SERVICE_RESOURCE_ERROR; diagnostic->cause=DML_STORAGE_ERROR;
    diagnostic->native_code=cleanup_code;
    snprintf(diagnostic->stage,sizeof(diagnostic->stage),"author.cleanup");
    snprintf(diagnostic->detail,sizeof(diagnostic->detail),"private author scratch cleanup failed");
    code=diagnostic->code;
  }
  for (size_t i=0;i<p->datum_order_count && code==DML_SERVICE_OK;i++) {
    const dml_profile_datum *d=&p->datums.items[p->datum_order[i]]; dml_object_id id;
    if (dml_txn_put_datum(t,d->packed.data,d->packed.len,&id,&c)!=DML_OK) code=core(e,&c,"author.datums",false);
  }
  for (size_t j=0;j<p->count && code==DML_SERVICE_OK;j++) {
    size_t i=p->order[j]; const dml_author_node *n=&p->nodes[i];
    if (n->kind==DML_AUTHOR_NODE_STORED) { r.ids[i]=n->target; continue; }
    if (n->kind!=DML_AUTHOR_NODE_PROFILE) {
      code=put(t,&(dml_object_input){.type=DML_REC_NODE,.value.node={n->kind==DML_AUTHOR_NODE_DAG?DML_NODE_SUBDAG:n->node_kind,n->target}},&r.ids[i],e);
    } else {
      dml_object_id *sources=n->source_count?malloc(n->source_count*sizeof(*sources)):NULL;
      if (n->source_count && !sources) { code=memory(e); break; }
      for (size_t k=0;k<n->source_count;k++) sources[k]=r.ids[n->sources[k]];
      dml_author_profile_result profile={0};
      code=dml_author_private_profile_build(t,n->role,n->node_kind,&n->target,sources,n->source_count,&profile,e);
      free(sources); if (code==DML_SERVICE_OK) r.ids[i]=profile.node_id;
    }
  }
  if (code==DML_SERVICE_OK) {
    dml_profile_role *roles=calloc(p->count,sizeof(*roles));
    if (!roles) code=memory(e);
    else {
      for (size_t i=0;i<p->count;i++) roles[i]=p->nodes[i].role;
      code=dml_profile_validate_roots(t,r.ids,roles,p->count,e);
      free(roles);
    }
    r.root=r.ids[p->root];
  }
  if (code==DML_SERVICE_OK) { *out=r; dml_service_error_clear(e); }
  else dml_author_nodes_result_free(&r);
  return poison(t,code);
}
void dml_author_capture_free(dml_author_capture *p) {
  if (!p) return;
  for (size_t i=0;i<p->binding_count;i++) free((void *)p->bindings[i].name.data);
  free(p->bindings); free(p->pins); dml_buffer_free(&p->tree); free(p);
}
const dml_object_id *dml_author_capture_base(const dml_author_capture *p) { return p?&p->base:NULL; }
const dml_object_id *dml_author_capture_wip(const dml_author_capture *p) { return p && p->started?&p->wip:NULL; }
const dml_object_id *dml_author_capture_pins(const dml_author_capture *p,size_t *n) {
  if (n && !capture_overlap(p,n,sizeof(*n))) *n=p?p->pin_count:0;
  return p?p->pins:NULL;
}
const dml_dag_binding *dml_author_capture_bindings(const dml_author_capture *p,size_t *n) {
  if (n && !capture_overlap(p,n,sizeof(*n))) *n=p?p->binding_count:0;
  return p?p->bindings:NULL;
}
static dml_service_code name(dml_bytes b,dml_service_error *e) {
  dml_error c={0};
  return dml_name_validate(b,&c)==DML_OK?DML_SERVICE_OK:
    dml_service_fail(e,DML_SERVICE_INVALID_ARGUMENT,c.code,c.native_code,"author.name",c.detail);
}
dml_service_code dml_author_private_guards(dml_txn *t,const dml_author_capture *p,bool check_head,dml_service_error *e) {
  bool has_head=false,has_index=false; dml_object_id head={{0}},index={{0}}; dml_error c={0};
  /* Validate BOTH selected row shapes before comparing original expectations.
   * Explicit abort/retention intentionally do not inspect HEAD at all. */
  if (check_head && dml_txn_ref_read_raw(t,DML_REF_HEAD,NULL,(dml_bytes){p->head,p->head_len},&has_head,&head,&c)!=DML_OK)
    return core(e,&c,"author.head_guard",true);
  if (dml_txn_ref_read_raw(t,DML_REF_INDEX,NULL,(dml_bytes){p->index,p->index_len},&has_index,&index,&c)!=DML_OK)
    return core(e,&c,"author.index_guard",true);
  if (check_head && (!has_head || memcmp(&head,&p->base,sizeof(head))))
    return dml_service_fail(e,DML_SERVICE_CONFLICT,DML_INVALID_STATE,0,"author.head_guard","HEAD no longer matches captured base");
  if (has_index!=p->started || (has_index && memcmp(&index,&p->wip,sizeof(index))))
    return dml_service_fail(e,DML_SERVICE_CONFLICT,DML_INVALID_STATE,0,"author.index_guard","INDEX no longer matches captured WIP");
  return DML_SERVICE_OK;
}
dml_service_code dml_author_capture_create(dml_txn *t,dml_bytes head,
    const dml_object_id *base,dml_bytes dag,dml_bytes index,dml_author_capture **out,dml_service_error *e) {
  const void *ptr[]={base,head.data,dag.data,index.data,out};
  size_t len[]={base?sizeof(*base):0,head.len,dag.len,index.len,out?sizeof(*out):0};
  if (txn_overlap(t,e,e?sizeof(*e):0)) return DML_SERVICE_INVALID_ARGUMENT;
  for (size_t i=0;i<5;i++) if (overlap(e,e?sizeof(*e):0,ptr[i],len[i])) return DML_SERVICE_INVALID_ARGUMENT;
  if (!t || (t->mode!=DML_TXN_READ && t->mode!=DML_TXN_WRITE) || t->poisoned || !base || !out || *out || txn_overlap(t,out,sizeof(*out))) return invalid(e,"snapshot, base and empty capture output required");
  for (size_t i=0;i<4;i++) if (txn_overlap(t,ptr[i],len[i]) || overlap(out,sizeof(*out),ptr[i],len[i])) return invalid(e,"capture inputs overlap transaction/output");
  dml_service_code code=name(head,e);
  if (code==DML_SERVICE_OK) code=name(dag,e);
  if (code==DML_SERVICE_OK) code=name(index,e);
  if (code!=DML_SERVICE_OK) return code;
  dml_author_capture initial={.repository=t->repo->instance_id,.base=*base,
    .head_len=head.len,.dag_len=dag.len,.index_len=index.len};
  memcpy(initial.head,head.data,head.len); memcpy(initial.dag,dag.data,dag.len); memcpy(initial.index,index.data,index.len);
  code=dml_author_private_guards(t,&initial,true,e);
  dml_bytes packed={0}; dml_error c={0}; dml_object_view commit;
  if (code==DML_SERVICE_OK && dml_txn_borrow_object(t,DML_REC_COMMIT,base,DML_AUTHOR_RECORD_LIMIT,&packed,&c)!=DML_OK) code=core(e,&c,"author.base",true);
  if (code==DML_SERVICE_OK) {
    (void)dml_object_decode(packed.data,packed.len,&commit,NULL);
    if (dml_txn_borrow_object(t,DML_REC_TREE,&commit.reference,DML_AUTHOR_RECORD_LIMIT,&packed,&c)!=DML_OK) code=core(e,&c,"author.base_tree",true);
  }
  if (code==DML_SERVICE_OK) {
    dml_object_view tree; (void)dml_object_decode(packed.data,packed.len,&tree,NULL);
    if (tree.count>DML_AUTHOR_VALUE_LIMIT) code=bounds(e,"captured base tree entry ceiling exceeded");
    if (packed.len>DML_AUTHOR_BYTE_LIMIT) code=bounds(e,"captured base tree byte ceiling exceeded");
  }
  if (code!=DML_SERVICE_OK) return code;
  dml_author_capture *p=malloc(sizeof(*p));
  if (!p) return memory(e);
  *p=initial; p->tree.data=malloc(packed.len);
  if (!p->tree.data) { free(p); return memory(e); }
  memcpy(p->tree.data,packed.data,packed.len); p->tree.len=packed.len;
  *out=p; dml_service_error_clear(e); return DML_SERVICE_OK;
}
static dml_service_code clone(const dml_author_capture *p,dml_author_capture **out,dml_service_error *e) {
  dml_author_capture *r=malloc(sizeof(*r));
  if (!r) return memory(e);
  *r=*p; r->tree=(dml_buffer){0}; r->pins=NULL; r->bindings=NULL; r->binding_count=0;
  r->tree.data=malloc(p->tree.len);
  if (!r->tree.data) goto oom;
  memcpy(r->tree.data,p->tree.data,p->tree.len); r->tree.len=p->tree.len;
  if (p->pin_count) {
    r->pins=malloc(p->pin_count*sizeof(*r->pins));
    if (!r->pins) goto oom;
    memcpy(r->pins,p->pins,p->pin_count*sizeof(*r->pins));
  }
  if (p->binding_count) {
    r->bindings=calloc(p->binding_count,sizeof(*r->bindings));
    if (!r->bindings) goto oom;
    for (size_t i=0;i<p->binding_count;i++) {
      uint8_t *text=malloc(p->bindings[i].name.len);
      if (!text) goto oom;
      memcpy(text,p->bindings[i].name.data,p->bindings[i].name.len);
      r->bindings[i]=p->bindings[i]; r->bindings[i].name.data=text; r->binding_count++;
    }
  }
  *out=r; return DML_SERVICE_OK;
oom:
  dml_author_capture_free(r); return memory(e);
}
static int id_compare(const void *a,const void *b) { return memcmp(a,b,sizeof(dml_object_id)); }
static dml_service_code retained_budget(const dml_author_capture *p,size_t pins,
    size_t extra_name,dml_service_error *e) {
  uint64_t bytes=p->tree.len;
  uint64_t add=(uint64_t)pins*sizeof(dml_object_id)+(uint64_t)p->binding_count*sizeof(dml_dag_binding);
  if (add>DML_AUTHOR_BYTE_LIMIT-bytes) return bounds(e,"captured identity/binding byte ceiling exceeded");
  bytes+=add;
  for (size_t i=0;i<p->binding_count;i++) {
    if (p->bindings[i].name.len>DML_AUTHOR_BYTE_LIMIT-bytes) return bounds(e,"captured binding-name byte ceiling exceeded");
    bytes+=p->bindings[i].name.len;
  }
  if (extra_name && (uint64_t)extra_name+sizeof(dml_dag_binding)>DML_AUTHOR_BYTE_LIMIT-bytes)
    return bounds(e,"captured binding byte ceiling exceeded");
  return DML_SERVICE_OK;
}
static dml_service_code retain(dml_author_capture *p,const dml_author_nodes_result *nodes,
    const dml_bytes *binding,dml_service_error *e) {
  if (nodes->count>SIZE_MAX/sizeof(dml_object_id)-p->pin_count)
    return bounds(e,"retained staged identity arithmetic overflow");
  size_t n=p->pin_count+nodes->count,extra_name=binding?binding->len:0;
  if (binding) for (size_t i=0;i<p->binding_count;i++)
    if (p->bindings[i].name.len==binding->len && !memcmp(p->bindings[i].name.data,binding->data,binding->len)) { extra_name=0; break; }
  dml_service_code budget=retained_budget(p,n,extra_name,e);
  if (budget!=DML_SERVICE_OK) return budget;
  dml_object_id *pins=realloc(p->pins,n*sizeof(*pins));
  if (!pins) return memory(e);
  p->pins=pins; memcpy(pins+p->pin_count,nodes->ids,nodes->count*sizeof(*pins));
  qsort(pins,n,sizeof(*pins),id_compare);
  size_t used=0;
  for (size_t i=0;i<n;i++) if (!used || memcmp(&pins[i],&pins[used-1],sizeof(*pins))) pins[used++]=pins[i];
  if (used>DML_AUTHOR_PIN_LIMIT) return bounds(e,"retained unique identity ceiling exceeded");
  p->pin_count=used;
  if (!binding) return DML_SERVICE_OK;
  for (size_t i=0;i<p->binding_count;i++) if (p->bindings[i].name.len==binding->len && !memcmp(p->bindings[i].name.data,binding->data,binding->len)) {
    p->bindings[i].node=nodes->root; return DML_SERVICE_OK;
  }
  if (p->binding_count>=DML_AUTHOR_VALUE_LIMIT || p->binding_count>=SIZE_MAX/sizeof(*p->bindings)-1) return bounds(e,"author binding ceiling exceeded");
  dml_dag_binding *rows=realloc(p->bindings,(p->binding_count+1)*sizeof(*rows));
  if (!rows) return memory(e);
  p->bindings=rows; uint8_t *text=malloc(binding->len);
  if (!text) return memory(e);
  memcpy(text,binding->data,binding->len);
  rows[p->binding_count++]=(dml_dag_binding){{text,binding->len},nodes->root}; return DML_SERVICE_OK;
}
dml_service_code dml_author_private_snapshot(dml_txn *t,const dml_author_capture *p,
    const dml_object_id *root,uint64_t previous_bytes,size_t previous_records,
    dml_object_id *dag_out,dml_object_id *commit_out,dml_service_error *e) {
  if (DML_AUTHOR_PARENT_LIMIT<1) return bounds(e,"author parent ceiling exceeded");
  if (DML_AUTHOR_VALUE_LIMIT<3 || previous_records>DML_AUTHOR_VALUE_LIMIT-3) return bounds(e,"snapshot constructed record ceiling exceeded");
  uint64_t bytes=40+56; /* Outer DAG prefix and one-parent COMMIT. */
  size_t outer=40;
  for (size_t i=0;i<p->binding_count;i++) {
    size_t add=20+p->bindings[i].name.len;
    if (outer>DML_AUTHOR_RECORD_LIMIT || add>DML_AUTHOR_RECORD_LIMIT-outer) return bounds(e,"snapshot binding record ceiling exceeded");
    outer+=add; bytes+=add;
  }
  if (DML_AUTHOR_RECORD_LIMIT<56) return bounds(e,"snapshot fixed record ceiling exceeded");
  dml_object_view base_tree={0}; (void)dml_object_decode(p->tree.data,p->tree.len,&base_tree,NULL);
  bool found=false;
  for (size_t i=0;i<base_tree.count;i++) {
    dml_tree_entry entry; (void)dml_object_view_entry(&base_tree,i,&entry,NULL);
    if (entry.name.len==p->dag_len && !memcmp(entry.name.data,p->dag,p->dag_len)) found=true;
  }
  size_t extra=found?0:1,tree_extra=extra?(20+p->dag_len):0;
  if (p->tree.len>DML_AUTHOR_RECORD_LIMIT || tree_extra>DML_AUTHOR_RECORD_LIMIT-p->tree.len) return bounds(e,"snapshot tree record ceiling exceeded");
  bytes+=p->tree.len+tree_extra;
  if (previous_bytes>DML_AUTHOR_BYTE_LIMIT || bytes>DML_AUTHOR_BYTE_LIMIT-previous_bytes) return bounds(e,"snapshot constructed byte ceiling exceeded");
  size_t count=base_tree.count;
  if (count>DML_AUTHOR_VALUE_LIMIT-extra || count>SIZE_MAX/sizeof(dml_tree_entry)-extra) return bounds(e,"captured tree entry ceiling exceeded");
  dml_tree_entry *entries=calloc(count+extra,sizeof(*entries));
  if (!entries) return memory(e);
  dml_object_id dag,tree,commit;
  dml_service_code code=put(t,&(dml_object_input){.type=DML_REC_DAG,.value.dag={*root,p->bindings,p->binding_count}},&dag,e);
  for (size_t i=0;i<count && code==DML_SERVICE_OK;i++) {
    (void)dml_object_view_entry(&base_tree,i,&entries[i],NULL);
    if (entries[i].name.len==p->dag_len && !memcmp(entries[i].name.data,p->dag,p->dag_len)) entries[i].dag=dag;
  }
  if (code==DML_SERVICE_OK) {
    if (!found) entries[count++]=(dml_tree_entry){{p->dag,p->dag_len},dag};
    code=put(t,&(dml_object_input){.type=DML_REC_TREE,.value.tree={entries,count}},&tree,e);
  }
  free(entries);
  if (code==DML_SERVICE_OK) code=put(t,&(dml_object_input){.type=DML_REC_COMMIT,.value.commit={tree,{&p->base,1}}},&commit,e);
  if (code==DML_SERVICE_OK) { *dag_out=dag; *commit_out=commit; }
  return code;
}
dml_service_code dml_author_private_write_wip(dml_txn *t,dml_author_capture *p,
    uint64_t previous_bytes,size_t previous_records,const dml_object_id *error_value,
    dml_object_id *dag_out,dml_service_error *e) {
  if (DML_AUTHOR_VALUE_LIMIT<9 || previous_records>DML_AUTHOR_VALUE_LIMIT-9) return bounds(e,"WIP constructed record ceiling exceeded");
  uint64_t bytes=0; dml_service_code budget=profile_bytes(DML_PROFILE_WIP,p->pin_count,&bytes,e);
  if (budget!=DML_SERVICE_OK) return budget;
  bytes+=40+40+56; /* NULL datum, outer DAG prefix and one-parent COMMIT. */
  size_t outer=40;
  for (size_t i=0;i<p->binding_count;i++) {
    size_t add=20+p->bindings[i].name.len;
    if (outer>DML_AUTHOR_RECORD_LIMIT || add>DML_AUTHOR_RECORD_LIMIT-outer) return bounds(e,"WIP binding record ceiling exceeded");
    outer+=add; bytes+=add;
  }
  if (DML_AUTHOR_RECORD_LIMIT<56) return bounds(e,"WIP fixed record ceiling exceeded");
  dml_object_view captured_tree; (void)dml_object_decode(p->tree.data,p->tree.len,&captured_tree,NULL);
  bool replacing=false;
  for (size_t i=0;i<captured_tree.count;i++) {
    dml_tree_entry entry; (void)dml_object_view_entry(&captured_tree,i,&entry,NULL);
    if (entry.name.len==p->dag_len && !memcmp(entry.name.data,p->dag,p->dag_len)) replacing=true;
  }
  size_t tree_extra=replacing?0:20+p->dag_len;
  if (p->tree.len>DML_AUTHOR_RECORD_LIMIT || tree_extra>DML_AUTHOR_RECORD_LIMIT-p->tree.len) return bounds(e,"WIP tree record ceiling exceeded");
  bytes+=p->tree.len+tree_extra;
  if (previous_bytes>DML_AUTHOR_BYTE_LIMIT || bytes>DML_AUTHOR_BYTE_LIMIT-previous_bytes) return bounds(e,"WIP constructed byte ceiling exceeded");
  dml_buffer packed={0}; dml_error c={0}; dml_object_id value={{0}};
  dml_status s=DML_OK;
  if (error_value) value=*error_value;
  else {
    dml_datum_input null={.kind=DML_DATUM_NULL};
    s=dml_datum_encode(&null,&packed,&c);
    if (s==DML_OK) s=dml_txn_put_datum(t,packed.data,packed.len,&value,&c);
    dml_buffer_free(&packed);
  }
  if (s!=DML_OK) return core(e,&c,"author.wip",false);
  dml_author_profile_result envelope={0};
  dml_service_code code=dml_author_profile_build(t,DML_PROFILE_WIP,error_value?DML_NODE_ERROR:DML_NODE_LITERAL,&value,p->pins,p->pin_count,&envelope,e);
  dml_object_id dag,commit;
  uint64_t profile_size=0;
  if (code==DML_SERVICE_OK) code=profile_bytes(DML_PROFILE_WIP,p->pin_count,&profile_size,e);
  if (code==DML_SERVICE_OK) code=dml_author_private_snapshot(t,p,&envelope.node_id,
      previous_bytes+profile_size+(error_value?0:40),previous_records+(error_value?5:6),&dag,&commit,e);
  if (code==DML_SERVICE_OK) {
    dml_ref_expected expected={.present=p->started,.id=p->wip};
    if (dml_txn_ref_update_expected(t,DML_REF_INDEX,(dml_bytes){p->index,p->index_len},&commit,&expected,&c)!=DML_OK)
      code=core(e,&c,"author.index",true);
  }
  if (code==DML_SERVICE_OK) { p->wip=commit; p->started=true; if (dag_out) *dag_out=dag; }
  return code;
}
static dml_service_code writer_arguments(dml_txn *t,const dml_author_capture *p,
    dml_author_capture **next,dml_service_error *e) {
  if (txn_overlap(t,e,e?sizeof(*e):0) || capture_overlap(p,e,e?sizeof(*e):0) ||
      overlap(e,e?sizeof(*e):0,next,next?sizeof(*next):0)) return DML_SERVICE_INVALID_ARGUMENT;
  if (!t || t->mode!=DML_TXN_WRITE || t->poisoned || !p || !next || *next ||
      txn_overlap(t,next,sizeof(*next)) || capture_overlap(p,next,sizeof(*next)))
    return invalid(e,"caller writer, immutable capture and separate empty successor required");
  if (p->repository!=t->repo->instance_id) return invalid(e,"author capture belongs to another repository instance");
  return DML_SERVICE_OK;
}
dml_service_code dml_author_wip_start(dml_txn *t,const dml_author_capture *p,
    dml_author_capture **next,dml_service_error *e) {
  dml_service_code code=writer_arguments(t,p,next,e);
  if (code==DML_SERVICE_OK && (p->started || p->terminal)) code=invalid(e,"author capture already started or terminal");
  if (code==DML_SERVICE_OK) code=dml_author_private_guards(t,p,true,e);
  dml_author_capture *r=NULL;
  if (code==DML_SERVICE_OK) code=clone(p,&r,e);
  if (code==DML_SERVICE_OK) code=dml_author_private_write_wip(t,r,0,0,NULL,NULL,e);
  if (code==DML_SERVICE_OK) { *next=r; dml_service_error_clear(e); }
  else dml_author_capture_free(r);
  return poison(t,code);
}
bool dml_author_capture_terminal(const dml_author_capture *p) { return p && p->terminal; }
bool dml_author_private_capture_aliases(const dml_author_capture *p,const void *v,size_t n) { return capture_overlap(p,v,n); }
bool dml_author_private_nodes_aliases(const dml_author_nodes_plan *p,const void *v,size_t n) { return plan_overlap(p,v,n); }
dml_service_code dml_author_private_arguments(dml_txn *t,const dml_author_capture *p,dml_author_capture **next,dml_service_error *e) {
  return writer_arguments(t,p,next,e);
}
dml_service_code dml_author_private_clone(const dml_author_capture *p,dml_author_capture **out,dml_service_error *e) { return clone(p,out,e); }
dml_service_code dml_author_private_retain(dml_author_capture *p,const dml_author_nodes_result *r,dml_service_error *e) { return retain(p,r,NULL,e); }
void dml_author_private_nodes_budget(const dml_author_nodes_plan *p,uint64_t *bytes,size_t *records) {
  *bytes=p->constructed_bytes; *records=p->constructed_records;
}
dml_service_code dml_author_wip_append(dml_txn *t,const dml_author_capture *p,
    const dml_author_nodes_plan *nodes,const dml_bytes *binding,dml_author_capture **next,
    dml_author_nodes_result *out,dml_service_error *e) {
  if (txn_overlap(t,e,e?sizeof(*e):0) || capture_overlap(p,e,e?sizeof(*e):0) ||
      overlap(e,e?sizeof(*e):0,next,next?sizeof(*next):0) ||
      plan_overlap(nodes,e,e?sizeof(*e):0) || overlap(e,e?sizeof(*e):0,out,out?sizeof(*out):0) ||
      overlap(e,e?sizeof(*e):0,binding,binding?sizeof(*binding):0) ||
      (binding && overlap(e,e?sizeof(*e):0,binding->data,binding->len))) return poison(t,DML_SERVICE_INVALID_ARGUMENT);
  /* Check output aliases before writer_arguments can write its diagnostic. */
  if (capture_overlap(p,out,out?sizeof(*out):0) || plan_overlap(nodes,out,out?sizeof(*out):0) ||
      plan_overlap(nodes,next,next?sizeof(*next):0) || txn_overlap(t,out,out?sizeof(*out):0) ||
      overlap(next,next?sizeof(*next):0,out,out?sizeof(*out):0) ||
      (binding && (overlap(next,next?sizeof(*next):0,binding,sizeof(*binding)) || overlap(out,out?sizeof(*out):0,binding,sizeof(*binding)) ||
       overlap(next,next?sizeof(*next):0,binding->data,binding->len) || overlap(out,out?sizeof(*out):0,binding->data,binding->len))))
    return poison(t,invalid(e,"append inputs and outputs must be separate"));
  dml_service_code code=writer_arguments(t,p,next,e);
  if (code==DML_SERVICE_OK && (!p->started || p->terminal || !nodes || !out || !zero(out,sizeof(*out)))) code=invalid(e,"active started capture, nodes and empty node result required");
  if (code==DML_SERVICE_OK && binding && (txn_overlap(t,binding,sizeof(*binding)) || txn_overlap(t,binding->data,binding->len)))
    code=invalid(e,"binding overlaps transaction state");
  if (code==DML_SERVICE_OK && binding) code=name(*binding,e);
  if (code==DML_SERVICE_OK) code=dml_author_private_guards(t,p,true,e);
  dml_author_capture *r=NULL; dml_author_nodes_result written={0};
  if (code==DML_SERVICE_OK) code=clone(p,&r,e);
  if (code==DML_SERVICE_OK) code=dml_author_nodes_write(t,nodes,&written,e);
  if (code==DML_SERVICE_OK) code=retain(r,&written,binding,e);
  if (code==DML_SERVICE_OK) code=dml_author_private_write_wip(t,r,nodes->constructed_bytes,nodes->constructed_records,NULL,NULL,e);
  if (code==DML_SERVICE_OK) { *next=r; *out=written; dml_service_error_clear(e); }
  else { dml_author_capture_free(r); dml_author_nodes_result_free(&written); }
  return poison(t,code);
}
