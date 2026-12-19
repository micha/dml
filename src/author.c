#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#include "dml/author.h"
#include "author_internal.h"
#include "checked_dag.h"
#include "encoding.h"
#include "profile_internal.h"
#include "repo_storage.h"
#include "service_internal.h"

#ifndef DML_AUTHOR_VALUE_LIMIT
#define DML_AUTHOR_VALUE_LIMIT DML_AUTHOR_MAX_VALUES
#endif
#ifndef DML_AUTHOR_MEMBER_LIMIT
#define DML_AUTHOR_MEMBER_LIMIT DML_AUTHOR_MAX_MEMBERS
#endif
#ifndef DML_AUTHOR_DEPTH_LIMIT
#define DML_AUTHOR_DEPTH_LIMIT DML_AUTHOR_MAX_DEPTH
#endif
#ifndef DML_AUTHOR_BYTE_LIMIT
#define DML_AUTHOR_BYTE_LIMIT DML_AUTHOR_MAX_BYTES
#endif
#ifndef DML_AUTHOR_RECORD_LIMIT
#define DML_AUTHOR_RECORD_LIMIT DML_AUTHOR_MAX_RECORD
#endif

typedef struct { dml_object_id id; size_t index; } lookup;
struct dml_author_plan {
  dml_profile_datum_graph graph;
  dml_object_id *ids;
  bool *external, *error_refs;
  size_t count, root, capacity;
  uint64_t bytes;
  lookup *sorted;
};
static bool overlap(const void *a, size_t an, const void *b, size_t bn) {
  if (a == NULL || b == NULL || an == 0 || bn == 0) return false;
  uintptr_t x = (uintptr_t)a, y = (uintptr_t)b;
  return x <= y ? y - x < an : x - y < bn;
}
static size_t span(size_t count, size_t width) {
  return count<=SIZE_MAX/width ? count*width : SIZE_MAX;
}
static bool empty(const void *p, size_t n) {
  const unsigned char *s = p;
  for (size_t i = 0; i < n; i++) if (s[i]) return false;
  return true;
}
static dml_service_code invalid(dml_service_error *e, const char *s) {
  return dml_service_fail(e,DML_SERVICE_INVALID_ARGUMENT,DML_INVALID_ARGUMENT,0,"author.arguments",s);
}
static dml_service_code bounds(dml_service_error *e, const char *s) {
  return dml_service_fail(e,DML_SERVICE_INVALID_BOUNDS,DML_INVALID_BOUNDS,0,"author.bounds",s);
}
static dml_service_code memory(dml_service_error *e) {
  return dml_service_fail(e,DML_SERVICE_RESOURCE_ERROR,DML_OUT_OF_MEMORY,0,"author.allocation","allocating bounded authoring plan");
}
static dml_service_code input_error(dml_service_error *e, const dml_error *c) {
  if (c->code == DML_OUT_OF_MEMORY || c->code == DML_MAP_FULL)
    return dml_service_from_core(e,c,"author.encode",false);
  return dml_service_fail(e,c->code == DML_INVALID_BOUNDS ? DML_SERVICE_INVALID_BOUNDS : DML_SERVICE_INVALID_ARGUMENT,
      c->code,c->native_code,"author.encode",c->detail);
}
void dml_author_plan_free(dml_author_plan *p) {
  if (!p) return;
  dml_profile_datum_graph_free(&p->graph);
  free(p->ids); free(p->external); free(p->error_refs); free(p->sorted); free(p);
}
const dml_object_id *dml_author_plan_root(const dml_author_plan *p) { return p ? &p->ids[p->root] : NULL; }
const dml_profile_datum_graph *dml_author_plan_datums(const dml_author_plan *p) { return p ? &p->graph : NULL; }
const dml_object_id *dml_author_plan_value_id(const dml_author_plan *p, size_t i) { return p && i < p->count ? &p->ids[i] : NULL; }
static const dml_profile_datum *find(const dml_author_plan *p, const dml_object_id *id) {
  size_t lo=0, hi=p->graph.count;
  while (lo < hi) {
    size_t mid=lo+(hi-lo)/2; int cmp=memcmp(id,&p->sorted[mid].id,sizeof(*id));
    if (cmp < 0) hi=mid; else if (cmp > 0) lo=mid+1; else return &p->graph.items[p->sorted[mid].index];
  }
  return NULL;
}
dml_bytes dml_author_plan_value_packed(const dml_author_plan *p, size_t i) {
  const dml_profile_datum *r=p && i < p->count ? find(p,&p->ids[i]) : NULL;
  return r ? (dml_bytes){r->packed.data,r->packed.len} : (dml_bytes){0};
}
static int compare(const void *a, const void *b) {
  const lookup *x=a,*y=b; int cmp=memcmp(&x->id,&y->id,sizeof(x->id));
  return cmp ? cmp : x->index < y->index ? -1 : x->index > y->index;
}
static dml_service_code append(dml_author_plan *p, const dml_datum_input *in,
    dml_object_id *id, dml_service_error *e) {
  if (p->graph.count >= DML_AUTHOR_VALUE_LIMIT) return bounds(e,"constructed record count ceiling exceeded");
  if (DML_AUTHOR_RECORD_LIMIT < 40u) return bounds(e,"record ceiling below fixed datum prefix");
  size_t estimate=in->kind==DML_DATUM_NULL ? 40 : in->kind==DML_DATUM_BOOL ? 41 :
      in->kind==DML_DATUM_I64 || in->kind==DML_DATUM_F64 ? 48 : 56;
  if (in->kind >= DML_DATUM_BYTES && in->kind <= DML_DATUM_URI) {
    if (in->value.bytes.len > DML_AUTHOR_RECORD_LIMIT - 40u) return bounds(e,"scalar record ceiling exceeded");
    estimate=40+in->value.bytes.len;
  } else if (in->kind == DML_DATUM_LIST || in->kind == DML_DATUM_SET || in->kind == DML_DATUM_MULTISET) {
    if (DML_AUTHOR_RECORD_LIMIT < 44u || in->value.ids.count > (DML_AUTHOR_RECORD_LIMIT-44u)/16u) return bounds(e,"collection record ceiling exceeded");
    estimate=44+in->value.ids.count*16;
  } else if (in->kind == DML_DATUM_MAP) {
    if (DML_AUTHOR_RECORD_LIMIT < 44u || in->value.map.count > (DML_AUTHOR_RECORD_LIMIT-44u)/32u) return bounds(e,"map record ceiling exceeded");
    estimate=44+in->value.map.count*32;
  }
  if (estimate > DML_AUTHOR_RECORD_LIMIT || estimate > DML_AUTHOR_BYTE_LIMIT-p->bytes)
    return bounds(e,"constructed byte ceiling exceeded");
  if (p->graph.count == p->capacity) {
    size_t capacity=p->capacity ? p->capacity*2 : 16;
    if (capacity > DML_AUTHOR_VALUE_LIMIT) capacity=DML_AUTHOR_VALUE_LIMIT;
    if (capacity > SIZE_MAX/sizeof(*p->graph.items)) return bounds(e,"record-array arithmetic overflow");
    dml_profile_datum *items=realloc(p->graph.items,capacity*sizeof(*items));
    if (!items) return memory(e);
    p->graph.items=items; p->capacity=capacity;
  }
  dml_profile_datum r={0}; dml_error c={0};
  if (dml_datum_encode(in,&r.packed,&c) != DML_OK) return input_error(e,&c);
  if (r.packed.len > DML_AUTHOR_RECORD_LIMIT || r.packed.len > DML_AUTHOR_BYTE_LIMIT-p->bytes) {
    dml_buffer_free(&r.packed); return bounds(e,"normalized record/byte ceiling exceeded");
  }
  if (dml_datum_id(r.packed.data,r.packed.len,&r.id,&c) != DML_OK) {
    dml_buffer_free(&r.packed); return input_error(e,&c);
  }
  *id=r.id; p->bytes+=r.packed.len; p->graph.items[p->graph.count++]=r;
  return DML_SERVICE_OK;
}
static size_t child_count(const dml_author_value *v) {
  switch(v->kind) {
    case DML_AUTHOR_LIST: case DML_AUTHOR_SET: case DML_AUTHOR_MAP: case DML_AUTHOR_MULTISET: return v->value.children.count;
    case DML_AUTHOR_ERROR: return (v->value.error.cause != DML_AUTHOR_ABSENT)+(v->value.error.context != DML_AUTHOR_ABSENT);
    case DML_AUTHOR_RAW_ERROR: return 1;
    default: return 0;
  }
}
static size_t child(const dml_author_value *v, size_t i) {
  if (v->kind == DML_AUTHOR_ERROR) return v->value.error.cause != DML_AUTHOR_ABSENT && i==0 ? v->value.error.cause : v->value.error.context;
  if (v->kind == DML_AUTHOR_RAW_ERROR) return v->value.raw_error;
  return v->value.children.items[i];
}
static dml_service_code encode_value(dml_author_plan *p, const dml_author_value *v,
    dml_object_id *id, dml_service_error *e) {
  if (v->kind == DML_AUTHOR_ID) { *id=v->value.id; return DML_SERVICE_OK; }
  if (v->kind == DML_AUTHOR_SCALAR) return append(p,&v->value.scalar,id,e);
  dml_datum_input in={0}; dml_service_code code=DML_SERVICE_OK;
  if (v->kind == DML_AUTHOR_ERROR) {
    static const char *names[]={"type","message","traceback","cause","context"};
    dml_bytes strings[]={v->value.error.type,v->value.error.message,v->value.error.traceback};
    dml_datum_map_entry entries[5]; size_t n=3;
    for (size_t i=0; i<5; i++) {
      size_t index=i==3 ? v->value.error.cause : v->value.error.context;
      if (i>=3 && index==DML_AUTHOR_ABSENT) continue;
      dml_datum_input key={.kind=DML_DATUM_STRING,.value.bytes={(const uint8_t *)names[i],strlen(names[i])}};
      size_t pos=i<3 ? i : n++;
      code=append(p,&key,&entries[pos].key,e);
      if (code != DML_SERVICE_OK) return code;
      if (i<3) {
        dml_datum_input value={.kind=DML_DATUM_STRING,.value.bytes=strings[i]};
        code=append(p,&value,&entries[pos].value,e);
        if (code != DML_SERVICE_OK) return code;
      } else entries[pos].value=p->ids[index];
    }
    in=(dml_datum_input){.kind=DML_DATUM_MAP,.value.map={entries,n}};
    dml_object_id payload;
    code=append(p,&in,&payload,e); if (code != DML_SERVICE_OK) return code;
    in=(dml_datum_input){.kind=DML_DATUM_ERROR,.value.target=payload};
    return append(p,&in,id,e);
  }
  if (v->kind == DML_AUTHOR_RAW_ERROR) {
    in=(dml_datum_input){.kind=DML_DATUM_ERROR,.value.target=p->ids[v->value.raw_error]};
    return append(p,&in,id,e);
  }
  size_t count=v->value.children.count;
  dml_object_id *ids=count ? malloc(count*sizeof(*ids)) : NULL;
  if (count && !ids) return memory(e);
  for (size_t i=0; i<count; i++) ids[i]=p->ids[v->value.children.items[i]];
  if (v->kind == DML_AUTHOR_MAP) {
    /* Map entries have precisely two adjacent IDs; avoid host layout casts. */
    dml_datum_map_entry *entries=count ? malloc((count/2)*sizeof(*entries)) : NULL;
    if (count && !entries) { free(ids); return memory(e); }
    for (size_t i=0; i<count/2; i++) entries[i]=(dml_datum_map_entry){ids[2*i],ids[2*i+1]};
    in=(dml_datum_input){.kind=DML_DATUM_MAP,.value.map={entries,count/2}};
    code=append(p,&in,id,e); free(entries);
  } else {
    in=(dml_datum_input){.kind=v->kind==DML_AUTHOR_LIST ? DML_DATUM_LIST :
        v->kind==DML_AUTHOR_MULTISET ? DML_DATUM_MULTISET : DML_DATUM_SET,.value.ids={ids,count}};
    code=append(p,&in,id,e);
  }
  free(ids); return code;
}
static dml_service_code dedup(dml_author_plan *p, dml_service_error *e) {
  if (!p->graph.count) return DML_SERVICE_OK;
  p->sorted=malloc(p->graph.count*sizeof(*p->sorted));
  if (!p->sorted) return memory(e);
  for (size_t i=0; i<p->graph.count; i++) p->sorted[i]=(lookup){p->graph.items[i].id,i};
  qsort(p->sorted,p->graph.count,sizeof(*p->sorted),compare);
  for (size_t i=1; i<p->graph.count; i++)
    if (!memcmp(&p->sorted[i-1].id,&p->sorted[i].id,sizeof(dml_object_id)))
      dml_buffer_free(&p->graph.items[p->sorted[i].index].packed);
  size_t n=0;
  for (size_t i=0; i<p->graph.count; i++) if (p->graph.items[i].packed.data) p->graph.items[n++]=p->graph.items[i];
  p->graph.count=n;
  for (size_t i=0; i<n; i++) p->sorted[i]=(lookup){p->graph.items[i].id,i};
  qsort(p->sorted,n,sizeof(*p->sorted),compare);
  return DML_SERVICE_OK;
}
dml_service_code dml_author_plan_create(const dml_author_value *v, size_t count,
    size_t root, dml_author_plan **out, dml_service_error *e) {
  if (overlap(e,e?sizeof(*e):0,v,span(count,sizeof(*v))) || overlap(e,e?sizeof(*e):0,out,out?sizeof(*out):0)) return DML_SERVICE_INVALID_ARGUMENT;
  if (count > DML_AUTHOR_VALUE_LIMIT || count > SIZE_MAX/sizeof(*v)) return bounds(e,"input value ceiling exceeded");
  if (v) for (size_t i=0;i<count;i++) {
    if (((v[i].kind>=DML_AUTHOR_LIST && v[i].kind<=DML_AUTHOR_MAP) || v[i].kind==DML_AUTHOR_MULTISET) &&
        overlap(e,e?sizeof(*e):0,v[i].value.children.items,span(v[i].value.children.count,sizeof(size_t)))) return DML_SERVICE_INVALID_ARGUMENT;
    if (v[i].kind==DML_AUTHOR_SCALAR && v[i].value.scalar.kind>=DML_DATUM_BYTES && v[i].value.scalar.kind<=DML_DATUM_URI &&
        overlap(e,e?sizeof(*e):0,v[i].value.scalar.value.bytes.data,v[i].value.scalar.value.bytes.len)) return DML_SERVICE_INVALID_ARGUMENT;
    if (v[i].kind==DML_AUTHOR_ERROR) {
      dml_bytes b[]={v[i].value.error.type,v[i].value.error.message,v[i].value.error.traceback};
      for (size_t j=0;j<3;j++) if (overlap(e,e?sizeof(*e):0,b[j].data,b[j].len)) return DML_SERVICE_INVALID_ARGUMENT;
    }
  }
  if (!v || !count || root>=count || !out || *out || overlap(v,count*sizeof(*v),out,sizeof(*out))) return invalid(e,"values, root and empty separate plan output required");
  uint64_t edges=0;
  for (size_t i=0; i<count; i++) {
    if (v[i].kind < DML_AUTHOR_SCALAR || v[i].kind > DML_AUTHOR_MULTISET) return invalid(e,"unknown author value kind");
    size_t n=child_count(&v[i]);
    if (n > DML_AUTHOR_MEMBER_LIMIT-edges || n > SIZE_MAX/sizeof(size_t)) return bounds(e,"plan member ceiling exceeded");
    edges+=n;
    if ((v[i].kind>=DML_AUTHOR_LIST && v[i].kind<=DML_AUTHOR_MAP) || v[i].kind==DML_AUTHOR_MULTISET) {
      if ((n && !v[i].value.children.items) || (v[i].kind==DML_AUTHOR_MAP && n%2)) return invalid(e,"invalid container child array");
      if (overlap(e,e?sizeof(*e):0,v[i].value.children.items,n*sizeof(size_t))) return DML_SERVICE_INVALID_ARGUMENT;
      if (overlap(out,sizeof(*out),v[i].value.children.items,n*sizeof(size_t))) return invalid(e,"plan output overlaps children");
    }
    if (v[i].kind==DML_AUTHOR_SCALAR) {
      const dml_datum_input *s=&v[i].value.scalar;
      if (s->kind<DML_DATUM_NULL || s->kind>DML_DATUM_URI) return invalid(e,"scalar plan requires scalar datum kind");
      if (s->kind>=DML_DATUM_BYTES) {
        if (s->value.bytes.len && !s->value.bytes.data) return invalid(e,"invalid scalar byte span");
        if (overlap(e,e?sizeof(*e):0,s->value.bytes.data,s->value.bytes.len)) return DML_SERVICE_INVALID_ARGUMENT;
        if (overlap(out,sizeof(*out),s->value.bytes.data,s->value.bytes.len)) return invalid(e,"output overlaps scalar bytes");
      }
    }
    if (v[i].kind==DML_AUTHOR_ERROR) {
      dml_bytes b[]={v[i].value.error.type,v[i].value.error.message,v[i].value.error.traceback};
      for (size_t j=0;j<3;j++) {
        if (b[j].len && !b[j].data) return invalid(e,"invalid Error string span");
        if (overlap(e,e?sizeof(*e):0,b[j].data,b[j].len)) return DML_SERVICE_INVALID_ARGUMENT;
        if (overlap(out,sizeof(*out),b[j].data,b[j].len)) return invalid(e,"output overlaps Error string");
      }
    }
    for (size_t j=0;j<n;j++) {
      size_t index=child(&v[i],j);
      if (index>=count) return invalid(e,"child index outside frozen plan");
      if (v[i].kind==DML_AUTHOR_ERROR && v[index].kind!=DML_AUTHOR_ERROR && v[index].kind!=DML_AUTHOR_RAW_ERROR && v[index].kind!=DML_AUTHOR_ID)
        return invalid(e,"Error cause/context must be Error values");
    }
  }
  dml_author_plan *p=calloc(1,sizeof(*p));
  if (!p) return memory(e);
  p->count=count; p->root=root;
  p->ids=calloc(count,sizeof(*p->ids)); p->external=calloc(count,sizeof(*p->external));
  p->error_refs=calloc(count,sizeof(*p->error_refs));
  unsigned char *state=calloc(count,1); size_t *heights=calloc(count,sizeof(*heights));
  typedef struct { size_t index,next; } frame;
  frame *stack=malloc((DML_AUTHOR_DEPTH_LIMIT+1u)*sizeof(*stack));
  dml_service_code code=DML_SERVICE_OK;
  if (!p->ids || !p->external || !p->error_refs || !state || !heights || !stack) code=memory(e);
  size_t depth=0, visited=0;
  if (code==DML_SERVICE_OK) { stack[depth++]=(frame){root,0}; state[root]=1; }
  while (code==DML_SERVICE_OK && depth) {
    frame *f=&stack[depth-1]; const dml_author_value *current=&v[f->index];
    size_t n=child_count(current);
    if (f->next<n) {
      size_t next=child(current,f->next++);
      if (state[next]==1) { code=invalid(e,"cycle in frozen datum plan"); break; }
      if (state[next]==2) continue;
      if (depth>=DML_AUTHOR_DEPTH_LIMIT+1u) { code=bounds(e,"datum nesting ceiling exceeded"); break; }
      stack[depth++]=(frame){next,0}; state[next]=1; continue;
    }
    size_t height=1;
    for (size_t j=0;j<n;j++) if (height<heights[child(current,j)]+1) height=heights[child(current,j)]+1;
    /* Canonical ERROR adds the payload MAP and its STRING leaves. */
    if (current->kind==DML_AUTHOR_ERROR) height=height<2 ? 3 : height+1;
    if (height>DML_AUTHOR_DEPTH_LIMIT) { code=bounds(e,"datum nesting ceiling exceeded"); break; }
    code=encode_value(p,current,&p->ids[f->index],e);
    heights[f->index]=height; state[f->index]=2; p->external[f->index]=current->kind==DML_AUTHOR_ID; visited++; depth--;
  }
  if (code==DML_SERVICE_OK && visited!=count) code=invalid(e,"unreachable operands in frozen datum plan");
  if (code==DML_SERVICE_OK) code=dedup(p,e);
  /* Check optional external ERROR identities once their records become known. */
  if (code==DML_SERVICE_OK) for (size_t i=0;i<count;i++) if (v[i].kind==DML_AUTHOR_ERROR) {
    size_t n=child_count(&v[i]);
    for (size_t j=0;j<n;j++) {
      size_t index=child(&v[i],j); p->error_refs[index]=true;
      const dml_profile_datum *r=find(p,&p->ids[index]);
      if (r && dml_read_u32_le(r->packed.data+20)!=DML_DATUM_ERROR) code=invalid(e,"Error cause/context ID is not an ERROR datum");
    }
  }
  free(state); free(heights); free(stack);
  if (code!=DML_SERVICE_OK) { dml_author_plan_free(p); return code; }
  *out=p; dml_service_error_clear(e); return DML_SERVICE_OK;
}
static dml_service_code poison(dml_txn *t,dml_service_code code) {
  if (t && t->mode==DML_TXN_WRITE && code!=DML_SERVICE_OK) t->poisoned=1;
  return code;
}
static dml_service_code close_graph(dml_checked_dag *g,dml_service_code code,dml_service_error *e) {
  if (g->failure.code!=DML_SERVICE_OK) { code=g->failure.code; if (e) *e=g->failure; }
  dml_service_error local={0}; dml_service_error *target=e?e:&local;
  if (code==DML_SERVICE_OK) dml_service_error_clear(target);
  int cleanup=dml_checked_dag_close(g,target);
  if (code==DML_SERVICE_OK && cleanup) {
    target->code=DML_SERVICE_RESOURCE_ERROR; target->cause=DML_STORAGE_ERROR;
    target->native_code=cleanup;
    snprintf(target->stage,sizeof(target->stage),"author.cleanup");
    snprintf(target->detail,sizeof(target->detail),"private author scratch cleanup failed");
    code=target->code; /* Preserve secondary cleanup code/detail. */
  }
  return code;
}
bool dml_author_plan_aliases(const dml_author_plan *p,const void *ptr,size_t size) {
  if (!p) return false;
  if (overlap(ptr,size,p,sizeof(*p)) || overlap(ptr,size,p->ids,p->count*sizeof(*p->ids)) ||
      overlap(ptr,size,p->external,p->count*sizeof(*p->external)) || overlap(ptr,size,p->error_refs,p->count*sizeof(*p->error_refs)) ||
      overlap(ptr,size,p->graph.items,p->capacity*sizeof(*p->graph.items)) || overlap(ptr,size,p->sorted,p->graph.count*sizeof(*p->sorted))) return true;
  for (size_t i=0;i<p->graph.count;i++) if (overlap(ptr,size,p->graph.items[i].packed.data,p->graph.items[i].packed.len)) return true;
  return false;
}
size_t dml_author_plan_value_count(const dml_author_plan *p) { return p?p->count:0; }
const dml_object_id *dml_author_plan_external(const dml_author_plan *p,size_t i,bool *require_error) {
  if (!p || i>=p->count || !p->external[i]) return NULL;
  if (require_error) *require_error=p->error_refs[i];
  return &p->ids[i];
}
dml_service_code dml_author_plan_write(dml_txn *t,const dml_author_plan *p,
    dml_object_id *out,dml_service_error *e) {
  if (overlap(e,e?sizeof(*e):0,out,out?sizeof(*out):0) || overlap(e,e?sizeof(*e):0,t,t?sizeof(*t):0) ||
      overlap(e,e?sizeof(*e):0,t?t->repo:NULL,t?sizeof(*t->repo):0) || dml_author_plan_aliases(p,e,e?sizeof(*e):0)) return poison(t,DML_SERVICE_INVALID_ARGUMENT);
  if (!t || t->mode!=DML_TXN_WRITE || t->poisoned || !p || !out || !empty(out,sizeof(*out)) ||
      overlap(out,sizeof(*out),t,sizeof(*t)) || overlap(out,sizeof(*out),t->repo,sizeof(*t->repo)) ||
      dml_author_plan_aliases(p,out,sizeof(*out)))
    return poison(t,invalid(e,"unpoisoned caller writer, plan and separate output required"));
  dml_checked_dag g={.txn=t}; dml_service_code code=DML_SERVICE_OK; bool external=false;
  for (size_t i=0;i<p->count && code==DML_SERVICE_OK;i++) if (p->external[i]) {
    external=true;
    code=dml_checked_dag_require(&g,DML_REC_DATUM,&p->ids[i],e);
    if (code==DML_SERVICE_OK && p->error_refs[i]) {
      const dml_checked_row *r=dml_checked_dag_row(&g,DML_REC_DATUM,&p->ids[i]);
      if (g.failure.code==DML_SERVICE_OK && dml_read_u32_le(r->packed.data+20)!=DML_DATUM_ERROR)
        code=invalid(e,"Error cause/context ID is not an ERROR datum");
    }
  }
  code=close_graph(&g,code,e);
  dml_error c={0};
  for (size_t i=0;i<p->graph.count && code==DML_SERVICE_OK;i++) {
    const dml_profile_datum *r=&p->graph.items[i]; dml_object_id id;
    if (dml_txn_put_datum(t,r->packed.data,r->packed.len,&id,&c)!=DML_OK) code=dml_service_from_core(e,&c,"author.write",false);
  }
  if (code==DML_SERVICE_OK && external && p->graph.count) {
    /* External closures and newly constructed parents must fit together. Never
     * retain borrowed writer pages from the pre-write check across puts. */
    dml_checked_dag combined={.txn=t};
    code=dml_checked_dag_require(&combined,DML_REC_DATUM,&p->ids[p->root],e);
    code=close_graph(&combined,code,e);
  }
  if (code==DML_SERVICE_OK) { *out=p->ids[p->root]; dml_service_error_clear(e); }
  return poison(t,code);
}
bool dml_author_profile_source_name(dml_profile_role role,size_t i,char out[DML_NAME_MAX_SIZE+1]) {
  if (!out || role<=DML_PROFILE_NONE || role>DML_PROFILE_MULTISET_GET || i>=DML_AUTHOR_MEMBER_LIMIT) return false;
  if (role<=DML_PROFILE_MAP || role==DML_PROFILE_MULTISET) snprintf(out,DML_NAME_MAX_SIZE+1,role==DML_PROFILE_MAP ? (i%2?"item.%zu":"key.%zu") : "member.%zu",role==DML_PROFILE_MAP ? i/2 : i);
  else if (role==DML_PROFILE_WIP) snprintf(out,DML_NAME_MAX_SIZE+1,"pin.%zu",i);
  else if (role==DML_PROFILE_MAP_INSERT) {
    if (i>2) return false;
    snprintf(out,DML_NAME_MAX_SIZE+1,"%s",i==0?"container":i==1?"key":"item");
  }
  else { if (i>1) return false; snprintf(out,DML_NAME_MAX_SIZE+1,"%s",i==0?"container":role==DML_PROFILE_LIST_GET?"index":role==DML_PROFILE_MULTISET_GET?"occurrence":"key"); }
  return true;
}
static dml_service_code put_object(dml_txn *t,const dml_object_input *in,dml_object_id *id,dml_service_error *e) {
  dml_buffer b={0}; dml_error c={0}; dml_status s=dml_object_encode(in,&b,&c);
  if (s==DML_OK && b.len>DML_AUTHOR_RECORD_LIMIT) {
    dml_buffer_free(&b); return bounds(e,"profile record ceiling exceeded");
  }
  if (s==DML_OK) s=dml_txn_put_object(t,in->type,b.data,b.len,id,&c);
  dml_buffer_free(&b);
  return s==DML_OK ? DML_SERVICE_OK : dml_service_from_core(e,&c,"author.profile",false);
}
static dml_service_code profile_construct(dml_txn *t,dml_profile_role role,
    uint32_t node_kind,const dml_object_id *value,const dml_object_id *sources,size_t n,
    dml_author_profile_result *out,dml_service_error *e);
dml_service_code dml_author_profile_build(dml_txn *t,dml_profile_role role,
    uint32_t node_kind,const dml_object_id *value,const dml_object_id *sources,size_t n,
    dml_author_profile_result *out,dml_service_error *e) {
  if (overlap(e,e?sizeof(*e):0,t,t?sizeof(*t):0) ||
      overlap(e,e?sizeof(*e):0,t?t->repo:NULL,t?sizeof(*t->repo):0) ||
      overlap(e,e?sizeof(*e):0,value,value?sizeof(*value):0) ||
      overlap(e,e?sizeof(*e):0,sources,span(n,sizeof(*sources))) ||
      overlap(e,e?sizeof(*e):0,out,out?sizeof(*out):0)) return poison(t,DML_SERVICE_INVALID_ARGUMENT);
  if (n>DML_AUTHOR_MEMBER_LIMIT || n>SIZE_MAX/sizeof(*sources)) return poison(t,bounds(e,"profile source ceiling exceeded"));
  const void *ptr[]={t,t?t->repo:NULL,value,sources,out};
  size_t len[]={t?sizeof(*t):0,t?sizeof(*t->repo):0,value?sizeof(*value):0,n*sizeof(*sources),out?sizeof(*out):0};
  for (size_t i=0;i<5;i++) if (overlap(e,e?sizeof(*e):0,ptr[i],len[i])) return poison(t,DML_SERVICE_INVALID_ARGUMENT);
  for (size_t i=0;i<4;i++) if (overlap(out,out?sizeof(*out):0,ptr[i],len[i])) return poison(t,invalid(e,"profile output overlaps input"));
  for (size_t i=0;i<2;i++) for (size_t j=2;j<4;j++)
    if (overlap(ptr[i],len[i],ptr[j],len[j])) return poison(t,invalid(e,"profile input overlaps transaction state"));
  if (!t || t->mode!=DML_TXN_WRITE || t->poisoned || !value || !out || !empty(out,sizeof(*out)) || (n && !sources) ||
      role<=DML_PROFILE_NONE || role>DML_PROFILE_MULTISET_GET || (node_kind!=DML_NODE_LITERAL && node_kind!=DML_NODE_ERROR) ||
      (role==DML_PROFILE_MAP && n%2) || (role>DML_PROFILE_MAP && role<DML_PROFILE_WIP && n!=2) ||
      (role==DML_PROFILE_MAP_INSERT && n!=3) || (role==DML_PROFILE_MULTISET_GET && n!=2))
    return poison(t,invalid(e,"invalid typed profile operands or caller writer"));
  dml_author_profile_result result={0};
  dml_service_code code=profile_construct(t,role,node_kind,value,sources,n,&result,e);
  if (code==DML_SERVICE_OK) code=dml_profile_validate_authored(t,&result.dag_id,role,e);
  if (code==DML_SERVICE_OK) *out=result;
  return poison(t,code);
}
static int compare_source_bindings(const void *a,const void *b) {
  return memcmp(&((const dml_dag_binding *)a)->node,&((const dml_dag_binding *)b)->node,sizeof(dml_object_id));
}
/* Exact assembly. Public callers validate immediately; staged batch authoring
 * validates every assembled profile together after its final put. */
static dml_service_code profile_construct(dml_txn *t,dml_profile_role role,
    uint32_t node_kind,const dml_object_id *value,const dml_object_id *sources,size_t n,
    dml_author_profile_result *out,dml_service_error *e) {
  size_t record_bytes=89; /* DAG prefix plus role/value bindings. */
  for (size_t i=0;i<n;i++) {
    char name[DML_NAME_MAX_SIZE+1];
    (void)dml_author_profile_source_name(role,i,name);
    size_t add=20+strlen(name);
    if (record_bytes>DML_AUTHOR_RECORD_LIMIT || add>DML_AUTHOR_RECORD_LIMIT-record_bytes)
      return poison(t,bounds(e,"profile record ceiling exceeded"));
    record_bytes+=add;
  }
  const char *text=dml_profile_role_name(role);
  if (record_bytes>DML_AUTHOR_RECORD_LIMIT || record_bytes+160u+strlen(text)>DML_AUTHOR_BYTE_LIMIT)
    return poison(t,bounds(e,"profile record/byte ceiling exceeded"));
  dml_author_profile_result r={0}; dml_service_code code=DML_SERVICE_OK;
  dml_dag_binding *bindings=calloc(n+2,sizeof(*bindings));
  char (*names)[DML_NAME_MAX_SIZE+1]=n?calloc(n,sizeof(*names)):NULL;
  if (!bindings || (n && !names)) code=memory(e);
  dml_object_id role_id;
  dml_datum_input datum={.kind=DML_DATUM_STRING,.value.bytes={(const uint8_t *)text,strlen(text)}};
  dml_buffer packed={0}; dml_error cause={0};
  if (code==DML_SERVICE_OK && dml_datum_encode(&datum,&packed,&cause)!=DML_OK) code=dml_service_from_core(e,&cause,"author.profile",false);
  if (code==DML_SERVICE_OK) {
    dml_status status=dml_txn_put_datum(t,packed.data,packed.len,&role_id,&cause);
    if (status!=DML_OK) code=dml_service_from_core(e,&cause,"author.profile",false);
  }
  dml_buffer_free(&packed);
  dml_object_id role_node,value_node;
  if (code==DML_SERVICE_OK) code=put_object(t,&(dml_object_input){.type=DML_REC_NODE,.value.node={DML_NODE_LITERAL,role_id}},&role_node,e);
  if (code==DML_SERVICE_OK) code=put_object(t,&(dml_object_input){.type=DML_REC_NODE,.value.node={node_kind,*value}},&value_node,e);
  if (code==DML_SERVICE_OK) {
    bindings[0]=(dml_dag_binding){{(const uint8_t *)"role",4},role_node};
    bindings[1]=(dml_dag_binding){{(const uint8_t *)"value",5},value_node};
    for (size_t i=0;i<n;i++) bindings[i+2].node=sources[i];
    if (role==DML_PROFILE_MULTISET && n>1) qsort(bindings+2,n,sizeof(*bindings),compare_source_bindings);
    for (size_t i=0;i<n;i++) {
      (void)dml_author_profile_source_name(role,i,names[i]);
      bindings[i+2].name=(dml_bytes){(const uint8_t *)names[i],strlen(names[i])};
    }
    code=put_object(t,&(dml_object_input){.type=DML_REC_DAG,.value.dag={value_node,bindings,n+2}},&r.dag_id,e);
  }
  if (code==DML_SERVICE_OK) code=put_object(t,&(dml_object_input){.type=DML_REC_NODE,.value.node={DML_NODE_SUBDAG,r.dag_id}},&r.node_id,e);
  free(bindings); free(names);
  if (code==DML_SERVICE_OK) { *out=r; dml_service_error_clear(e); }
  return code;
}
dml_service_code dml_author_private_profile_build(dml_txn *t,dml_profile_role role,
    uint32_t node_kind,const dml_object_id *value,const dml_object_id *sources,size_t n,
    dml_author_profile_result *out,dml_service_error *e) {
  return profile_construct(t,role,node_kind,value,sources,n,out,e);
}
void dml_author_error_result_free(dml_author_error_result *r) {
  if (!r) return;
  dml_buffer_free(&r->type); dml_buffer_free(&r->message); dml_buffer_free(&r->traceback);
  *r=(dml_author_error_result){0};
}
static dml_service_code graph_view(const dml_profile_datum_graph *g,const dml_object_id *id,
    dml_datum_view *out,dml_service_error *e) {
  for (size_t i=0;i<g->count;i++) if (!memcmp(&g->items[i].id,id,sizeof(*id))) {
    dml_error c={0}; dml_object_id actual; const dml_buffer *b=&g->items[i].packed;
    if (b->len>DML_AUTHOR_RECORD_LIMIT) return bounds(e,"Error inspection record ceiling exceeded");
    dml_status s=dml_datum_decode(b->data,b->len,out,&c);
    if (s==DML_OK) s=dml_datum_id(b->data,b->len,&actual,&c);
    if (s!=DML_OK) return dml_service_from_core(e,&c,"author.error",true);
    if (memcmp(&actual,id,sizeof(actual))) return dml_service_fail(e,DML_SERVICE_INTEGRITY_ERROR,DML_INTEGRITY_ERROR,0,"author.error","datum row identity mismatch");
    return DML_SERVICE_OK;
  }
  return dml_service_fail(e,DML_SERVICE_INTEGRITY_ERROR,DML_NOT_FOUND,0,"author.error","missing Error payload dependency");
}
dml_service_code dml_author_error_inspect(const dml_profile_datum_graph *g,
    const dml_object_id *id,dml_author_error_result *out,dml_service_error *e) {
  if (overlap(e,e?sizeof(*e):0,g,g?sizeof(*g):0) || overlap(e,e?sizeof(*e):0,id,id?sizeof(*id):0) || overlap(e,e?sizeof(*e):0,out,out?sizeof(*out):0) ||
      (g && overlap(e,e?sizeof(*e):0,g->items,span(g->count,sizeof(*g->items))))) return DML_SERVICE_INVALID_ARGUMENT;
  if (g && g->items && g->count<=DML_AUTHOR_VALUE_LIMIT) for (size_t i=0;i<g->count;i++)
    if (overlap(e,e?sizeof(*e):0,g->items[i].packed.data,g->items[i].packed.len)) return DML_SERVICE_INVALID_ARGUMENT;
  if (!g || !id || !out || !empty(out,sizeof(*out)) || (g->count && !g->items) ||
      overlap(out,sizeof(*out),g,sizeof(*g)) || overlap(out,sizeof(*out),id,sizeof(*id))) return invalid(e,"Error inspection requires graph, ID and empty separate output");
  if (g->count>DML_AUTHOR_VALUE_LIMIT || g->count>SIZE_MAX/sizeof(*g->items)) return bounds(e,"Error inspection value ceiling exceeded");
  if (overlap(e,e?sizeof(*e):0,g->items,g->count*sizeof(*g->items))) return DML_SERVICE_INVALID_ARGUMENT;
  if (overlap(out,sizeof(*out),g->items,g->count*sizeof(*g->items))) return invalid(e,"Error output overlaps datum rows");
  uint64_t bytes=0;
  for (size_t i=0;i<g->count;i++) {
    const dml_buffer *b=&g->items[i].packed;
    if (overlap(out,sizeof(*out),b->data,b->len)) return invalid(e,"Error output overlaps packed bytes");
    if (b->len>DML_AUTHOR_BYTE_LIMIT-bytes) return bounds(e,"Error inspection byte ceiling exceeded");
    bytes+=b->len;
  }
  dml_datum_view error,payload; dml_service_code code=graph_view(g,id,&error,e);
  if (code!=DML_SERVICE_OK) return code;
  if (error.kind!=DML_DATUM_ERROR) return invalid(e,"Error inspection root must be ERROR datum");
  dml_object_id target; (void)dml_datum_view_id(&error,0,&target,NULL);
  code=graph_view(g,&target,&payload,e);
  if (code!=DML_SERVICE_OK) return code;
  dml_author_error_result r={0}; bool canonical=payload.kind==DML_DATUM_MAP && payload.count>=3 && payload.count<=5;
  unsigned seen=0;
  if (payload.kind==DML_DATUM_MAP) for (size_t i=0;i<payload.count && code==DML_SERVICE_OK;i++) {
    dml_datum_map_entry entry; dml_datum_view key,value;
    (void)dml_datum_view_map_entry(&payload,i,&entry,NULL);
    code=graph_view(g,&entry.key,&key,e); if (code!=DML_SERVICE_OK) break;
    code=graph_view(g,&entry.value,&value,e); if (code!=DML_SERVICE_OK) break;
    static const char *names[]={"type","message","traceback","cause","context"};
    size_t field=5;
    for (size_t j=0;j<5;j++) if (key.kind==DML_DATUM_STRING && key.payload_len==strlen(names[j]) && !memcmp(key.payload,names[j],key.payload_len)) { field=j; break; }
    if (field==5 || (seen & (1u<<field)) || (field<3 ? value.kind!=DML_DATUM_STRING : value.kind!=DML_DATUM_ERROR)) { canonical=false; continue; }
    seen|=1u<<field;
    if (field<3) {
      dml_buffer *b=field==0?&r.type:field==1?&r.message:&r.traceback;
      b->data=malloc(value.payload_len ? value.payload_len : 1);
      if (!b->data) { code=memory(e); break; }
      if (value.payload_len) memcpy(b->data,value.payload,value.payload_len);
      b->len=value.payload_len;
    } else if (field==3) { r.has_cause=true; r.cause=entry.value; }
    else { r.has_context=true; r.context=entry.value; }
  }
  if (code!=DML_SERVICE_OK) { dml_author_error_result_free(&r); return code; }
  if (!canonical || (seen&7u)!=7u) dml_author_error_result_free(&r);
  else r.canonical=true;
  *out=r; dml_service_error_clear(e); return DML_SERVICE_OK;
}
