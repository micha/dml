#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L
#include "dml/cas.h"
#include "dml/operation.h"
#include "cas_internal.h"
#include "commit_graph.h"
#include "service_internal.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#define yyjson_api static
#define YYJSON_DISABLE_INCR_READER 1
#include "../vendor/yyjson/yyjson.c"
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

#ifdef DML_CAS_TEST_ALLOCATOR
extern void *dml_cas_test_malloc(size_t);
extern void *dml_cas_test_realloc(void *,size_t);
#define pub_malloc dml_cas_test_malloc
#define pub_realloc dml_cas_test_realloc
#else
#define pub_malloc malloc
#define pub_realloc realloc
#endif
static void *allocate(void *ctx,size_t n) { (void)ctx; return pub_malloc(n); }
static void *resize(void *ctx,void *p,size_t old,size_t n) { (void)ctx; (void)old; return pub_realloc(p,n); }
static void release(void *ctx,void *p) { (void)ctx; free(p); }
static const yyjson_alc allocator={allocate,resize,release,NULL};

struct dml_cas_publication {
  dml_buffer metadata, etag, target, intent, receipt_intent;
  yyjson_doc *state, *descriptor;
  dml_cas_snapshot *retained, *candidates;
  dml_commit_graph inventory;
  bool inventory_loaded;
  char *parent;
  size_t map_size;
  uint64_t expired;
  bool busy;
  dml_cas_publication_info info;
};
static dml_bytes span(const dml_buffer *b) { return (dml_bytes){b->data,b->len}; }
static dml_bytes text(const char *s) { return (dml_bytes){(const uint8_t *)s,strlen(s)}; }
static dml_service_code fail(dml_service_error *e,dml_service_code c,const char *detail) {
  return dml_service_fail(e,c,c==DML_SERVICE_RESOURCE_ERROR?DML_OUT_OF_MEMORY:
      c==DML_SERVICE_INTEGRITY_ERROR?DML_INTEGRITY_ERROR:DML_OK,0,"cas.publication",detail);
}
static dml_service_code guard_failure(dml_service_error *e,const char *detail) {
  return dml_service_fail(e,DML_SERVICE_CORE_ERROR,DML_INVALID_STATE,0,"cas.publication",detail);
}
static bool overlap(const void *a,size_t an,const void *b,size_t bn) {
  if(!a||!b||!an||!bn)return false;
  uintptr_t x=(uintptr_t)a,y=(uintptr_t)b; return x<=y?y-x<an:x-y<bn;
}
static bool alias(const dml_cas_publication *p,const void *out,size_t n) {
  return overlap(p,p?sizeof(*p):0,out,n)||(p&&(
      overlap(p->metadata.data,p->metadata.len,out,n)||overlap(p->etag.data,p->etag.len,out,n)||
      overlap(p->target.data,p->target.len,out,n)||overlap(p->intent.data,p->intent.len,out,n)||
      overlap(p->receipt_intent.data,p->receipt_intent.len,out,n)||
      overlap(p->parent,p->parent?strlen(p->parent)+1:0,out,n)));
}
static bool zero(const void *p,size_t n) { const uint8_t *b=p; for(size_t i=0;i<n;i++)if(b[i])return false; return true; }
static bool same(dml_bytes a,dml_bytes b) { return a.len==b.len&&(!a.len||!memcmp(a.data,b.data,a.len)); }
static bool equals(yyjson_val *v,const char *s) { return yyjson_is_str(v)&&yyjson_get_len(v)==strlen(s)&&!memcmp(yyjson_get_str(v),s,strlen(s)); }
static yyjson_doc *parse(dml_bytes b) { return yyjson_read_opts((char *)b.data,b.len,YYJSON_READ_NUMBER_AS_RAW,&allocator,NULL); }
static uint64_t number(yyjson_val *v) {
  const char *s=yyjson_get_raw(v); uint64_t out=0;
  if(s)for(size_t i=0;i<yyjson_get_len(v);i++)out=out*10+(unsigned)(s[i]-'0');
  return out;
}
static bool decode(yyjson_val *v,uint8_t *out,size_t count) {
  if(!yyjson_is_str(v)||yyjson_get_len(v)!=count*2)return false;
  const char *s=yyjson_get_str(v);
  for(size_t i=0;i<count;i++) {
    unsigned a=(unsigned char)s[i*2],b=(unsigned char)s[i*2+1];
    if(!((a>='0'&&a<='9')||(a>='a'&&a<='f'))||!((b>='0'&&b<='9')||(b>='a'&&b<='f')))return false;
    out[i]=(uint8_t)((a<='9'?a-'0':a-'a'+10)*16+(b<='9'?b-'0':b-'a'+10));
  }
  return true;
}
static dml_service_code canonical_mut(yyjson_mut_val *v,dml_buffer *out,dml_service_error *e) {
  size_t n=0; char *s=yyjson_mut_val_write_opts(v,0,&allocator,&n,NULL);
  if(!s)return fail(e,DML_SERVICE_RESOURCE_ERROR,"JSON allocation failed");
  dml_structured_options options={DML_CAS_METADATA_MAX_SIZE,DML_CAS_METADATA_MAX_SIZE,false};
  dml_service_code c=dml_structured_canonicalize((dml_bytes){(uint8_t *)s,n},&options,out,e);
  free(s); return c;
}
static dml_service_code canonical_value(yyjson_val *v,dml_buffer *out,dml_service_error *e) {
  yyjson_mut_doc *doc=yyjson_mut_doc_new(&allocator);
  yyjson_mut_val *copy=doc?yyjson_val_mut_copy(doc,v):NULL;
  dml_service_code c=copy?canonical_mut(copy,out,e):fail(e,DML_SERVICE_RESOURCE_ERROR,"JSON allocation failed");
  yyjson_mut_doc_free(doc); return c;
}
static yyjson_val *intent_root(const dml_cas_publication *p) { return yyjson_doc_get_root(p->descriptor); }
static yyjson_val *state_root(const dml_cas_publication *p) { return yyjson_doc_get_root(p->state); }
static const char *operation_id(const dml_cas_publication *p) { return yyjson_get_str(yyjson_obj_get(intent_root(p),"operation_id")); }
static dml_service_code expire(dml_bytes input,uint64_t now,const char *exclude,
    dml_buffer *out,uint64_t *expired,dml_service_error *e) {
  yyjson_doc *doc=parse(input); yyjson_mut_doc *mut=yyjson_mut_doc_new(&allocator);
  yyjson_val *root=doc?yyjson_doc_get_root(doc):NULL;
  yyjson_mut_val *body=mut&&root?yyjson_val_mut_copy(mut,root):NULL;
  dml_service_code c=body?DML_SERVICE_OK:fail(e,DML_SERVICE_RESOURCE_ERROR,"metadata allocation failed");
  uint64_t ttl=number(yyjson_obj_get(root,"receipt_ttl_seconds")),removed=0;
  if(!c&&ttl&&now>ttl) {
    yyjson_val *receipts=yyjson_obj_get(root,"receipts"),*key,*value; size_t i,n;
    yyjson_mut_val *destination=yyjson_mut_obj_get(body,"receipts");
    yyjson_obj_foreach(receipts,i,n,key,value) {
      const char *name=yyjson_get_str(key);
      if((!exclude||strcmp(name,exclude))&&number(yyjson_obj_get(value,"created_at"))<now-ttl) {
        yyjson_mut_obj_remove_keyn(destination,name,yyjson_get_len(key)); removed++;
      }
    }
  }
  if(!c)c=canonical_mut(body,out,e);
  yyjson_doc_free(doc); yyjson_mut_doc_free(mut);
  if(!c)*expired=removed;
  return c;
}
static dml_service_code core(dml_status status,const dml_error *cause,dml_service_error *e,bool old) {
  if(!status)return DML_SERVICE_OK;
  dml_service_code code=status==DML_OUT_OF_MEMORY||status==DML_MAP_FULL||status==DML_STORAGE_ERROR?
      DML_SERVICE_RESOURCE_ERROR:old?DML_SERVICE_INTEGRITY_ERROR:
      status==DML_INVALID_STATE?DML_SERVICE_CORE_ERROR:DML_SERVICE_INTEGRITY_ERROR;
  return dml_service_fail(e,code,status,cause->native_code,"cas.publication",cause->detail);
}
static dml_service_code check_receipt_guard(dml_cas_publication *p,dml_service_error *e) {
  yyjson_val *root=intent_root(p),*state=state_root(p);
  yyjson_val *receipt=yyjson_obj_get(yyjson_obj_get(state,"receipts"),operation_id(p));
  if(receipt) {
    dml_buffer actual={0}; dml_service_code c=canonical_value(yyjson_obj_get(receipt,"intent"),&actual,e);
    if(!c&&!same(span(&actual),span(&p->receipt_intent)))c=guard_failure(e,"operation ID collision");
    dml_buffer_free(&actual); if(!c)p->info.historical=true; return c;
  }
  yyjson_val *updates=yyjson_obj_get(root,"updates"),*row; size_t i,n;
  yyjson_arr_foreach(updates,i,n,row) {
    const char *ns=equals(yyjson_obj_get(row,"kind"),"tag")?"tags":"heads";
    const char *name=yyjson_get_str(yyjson_obj_get(row,"name"));
    yyjson_val *old=yyjson_obj_get(yyjson_obj_get(state,ns),name),*expected=yyjson_obj_get(row,"expected");
    if((old&&yyjson_is_null(expected))||(!old&&!yyjson_is_null(expected))||
        (old&&strcmp(yyjson_get_str(yyjson_obj_get(old,"root")),yyjson_get_str(expected))))
      return guard_failure(e,"original batch ref guard differs");
  }
  return DML_SERVICE_OK;
}
void dml_cas_publication_close(dml_cas_publication *p) {
  if(!p||p->busy)return;
  dml_cas_snapshot_close(p->retained); dml_cas_snapshot_close(p->candidates);
  yyjson_doc_free(p->state); yyjson_doc_free(p->descriptor);
  dml_buffer_free(&p->metadata); dml_buffer_free(&p->etag); dml_buffer_free(&p->target);
  dml_buffer_free(&p->intent); dml_buffer_free(&p->receipt_intent);
  dml_graph_close(&p->inventory,NULL); free(p->parent); free(p);
}
dml_service_code dml_cas_publication_open(const dml_cas_snapshot *snapshot,dml_bytes intent,
    uint64_t now,const char *parent,size_t map_size,dml_cas_publication **out,dml_service_error *e) {
  if(dml_cas_snapshot_alias(snapshot,out,sizeof(*out))||dml_cas_snapshot_alias(snapshot,e,sizeof(*e))||
      overlap(out,sizeof(*out),e,sizeof(*e))||overlap(intent.data,intent.len,out,sizeof(*out))||
      overlap(intent.data,intent.len,e,sizeof(*e))||overlap(parent,parent?strlen(parent)+1:0,e,sizeof(*e))||
      overlap(parent,parent?strlen(parent)+1:0,out,sizeof(*out)))return DML_SERVICE_INVALID_ARGUMENT;
  if(!snapshot||!out||*out||(!intent.data&&intent.len)||(parent&&!*parent))return fail(e,DML_SERVICE_INVALID_ARGUMENT,"snapshot, intent and empty output required");
  if(map_size<1048576)return fail(e,DML_SERVICE_INVALID_BOUNDS,"import map must be at least 1 MiB");
  dml_cas_publication *p=pub_malloc(sizeof(*p));
  if(!p)return fail(e,DML_SERVICE_RESOURCE_ERROR,"publication allocation failed");
  memset(p,0,sizeof(*p)); p->map_size=map_size;
  dml_service_code c=dml_operation_canonicalize(DML_OPERATION_INTENT,intent,true,&p->intent,e);
  if(!c)c=dml_cas_snapshot_metadata(snapshot,&p->metadata,e);
  if(!c)c=dml_cas_snapshot_etag(snapshot,&p->etag,e);
  if(!c)c=dml_cas_snapshot_target(snapshot,&p->target,e);
  if(!c&&parent) { p->parent=pub_malloc(strlen(parent)+1); if(p->parent)strcpy(p->parent,parent); else c=fail(e,DML_SERVICE_RESOURCE_ERROR,"path allocation failed"); }
  if(!c) { p->descriptor=parse(span(&p->intent)); if(!p->descriptor)c=fail(e,DML_SERVICE_RESOURCE_ERROR,"intent allocation failed"); }
  dml_buffer target={0};
  if(!c&&!equals(yyjson_obj_get(intent_root(p),"action"),"push"))c=fail(e,DML_SERVICE_INVALID_ARGUMENT,"push intent required");
  if(!c)c=canonical_value(yyjson_obj_get(intent_root(p),"target"),&target,e);
  if(!c&&!same(span(&target),span(&p->target)))c=fail(e,DML_SERVICE_INVALID_ARGUMENT,"intent target differs");
  dml_buffer_free(&target);
  yyjson_mut_doc *mut=yyjson_mut_doc_new(&allocator);
  yyjson_mut_val *receipt=!c&&mut?yyjson_val_mut_copy(mut,intent_root(p)):NULL;
  /* A NULL value makes obj_put delete the member successfully. Check the
   * allocated JSON null before creating its key, independent of argument order. */
  yyjson_mut_val *local=receipt?yyjson_mut_null(mut):NULL;
  yyjson_mut_val *local_key=local?yyjson_mut_str(mut,"local"):NULL;
  if(!c&&(!local_key||!yyjson_mut_obj_put(receipt,local_key,local)))c=fail(e,DML_SERVICE_RESOURCE_ERROR,"receipt allocation failed");
  if(!c)c=canonical_mut(receipt,&p->receipt_intent,e);
  yyjson_mut_doc_free(mut);
  dml_buffer pruned={0};
  if(!c)c=expire(span(&p->metadata),now,NULL,&pruned,&p->expired,e);
  if(!c) { dml_buffer_free(&p->metadata); p->metadata=pruned; pruned=(dml_buffer){0}; p->state=parse(span(&p->metadata)); if(!p->state)c=fail(e,DML_SERVICE_RESOURCE_ERROR,"metadata allocation failed"); }
  dml_buffer_free(&pruned);
  if(!c)c=check_receipt_guard(p,e);
  if(!c)c=dml_cas_snapshot_open(span(&p->metadata),text("\"\""),span(&p->target),&p->retained,e);
  if(c)dml_cas_publication_close(p); else { *out=p; dml_service_error_clear(e); }
  return c;
}
static dml_service_code enter(dml_cas_publication *p,dml_service_error *e) {
  if(alias(p,e,sizeof(*e)))return DML_SERVICE_INVALID_ARGUMENT;
  if(!p||p->busy||p->info.terminal)return fail(e,DML_SERVICE_INVALID_ARGUMENT,"inactive or reentrant publication");
  p->busy=true; return DML_SERVICE_OK;
}
static dml_service_code leave(dml_cas_publication *p,dml_service_code c,dml_service_error *e) {
  p->busy=false;
  if(c||p->info.terminal) {
    int cleanup=dml_graph_close(&p->inventory,e);
    if(cleanup&&!c)c=dml_service_fail(e,DML_SERVICE_RESOURCE_ERROR,DML_STORAGE_ERROR,cleanup,"cas.publication","stage inventory cleanup failed");
  }
  if(c)p->info.terminal=true; else dml_service_error_clear(e);
  return c;
}
dml_service_code dml_cas_publication_prepare(dml_cas_publication *p,dml_cas_fetch_fn fetch,
    dml_cas_probe_fn probe,void *ctx,dml_service_error *e) {
  if(alias(p,e,sizeof(*e)))return DML_SERVICE_INVALID_ARGUMENT;
  if(!fetch||!probe)return fail(e,DML_SERVICE_INVALID_ARGUMENT,"publication fetch and independent availability probe required");
  if(p&&p->info.prepared)return fail(e,DML_SERVICE_INVALID_ARGUMENT,"publication already prepared");
  dml_service_code c=enter(p,e); if(c)return c;
  c=dml_cas_snapshot_validate(p->retained,fetch,probe,ctx,p->parent,p->map_size,e);
  if(!c)p->info.prepared=true;
  return leave(p,c,e);
}
static dml_service_code stage_inventory(dml_cas_publication *p,const char *path,dml_service_error *e) {
  if(p->inventory_loaded)return DML_SERVICE_OK;
  uint8_t digest[32],stream[32]; yyjson_val *intent=intent_root(p),*roots=yyjson_obj_get(intent,"roots");
  if(!decode(yyjson_obj_get(intent,"manifest_sha256"),digest,32)||!decode(yyjson_obj_get(intent,"stream_sha256"),stream,32))return fail(e,DML_SERVICE_INTEGRITY_ERROR,"captured union identity");
  dml_manifest *m=NULL; dml_manifest_info info={0};
  dml_service_code c=dml_manifest_open(path,digest,&m,e);
  if(!c)c=dml_manifest_get_info(m,&info,e);
  if(!c&&(info.root_count!=yyjson_arr_size(roots)||memcmp(info.stream_sha256,stream,32)))c=fail(e,DML_SERVICE_INTEGRITY_ERROR,"stage union identity differs");
  for(size_t i=0;!c&&i<info.root_count;i++) { uint8_t id[16]; if(!decode(yyjson_arr_get(roots,i),id,16)||memcmp(id,info.roots[i].bytes,16))c=fail(e,DML_SERVICE_INTEGRITY_ERROR,"stage union roots differ"); }
  if(!c)c=dml_graph_open_at(&p->inventory,p->parent,".dml-cas-stage-",e);
  for(uint64_t i=0;!c&&i<info.record_count;i++) {
    bool has=false,found=false; dml_manifest_row row={0},previous={0};
    c=dml_manifest_next(m,&has,&row,e);
    if(!c&&!has)c=fail(e,DML_SERVICE_INTEGRITY_ERROR,"stage union disappeared");
    uint8_t key[33]={'P'}; memcpy(key+1,row.sha256,32);
    if(!c)c=dml_graph_get(&p->inventory,key,sizeof(key),&previous,sizeof(previous),&found,e);
    if(!c&&found&&(previous.kind!=row.kind||previous.size!=row.size||memcmp(previous.id.bytes,row.id.bytes,16)))c=fail(e,DML_SERVICE_INTEGRITY_ERROR,"conflicting stage piece identity");
    if(!c&&!found)c=dml_graph_put(&p->inventory,key,sizeof(key),&row,sizeof(row),e);
  }
  dml_manifest_close(m);
  if(!c)c=dml_graph_flush(&p->inventory,e);
  if(!c)p->inventory_loaded=true;
  return c;
}
static dml_service_code stage_member(dml_cas_publication *p,dml_cas_object object,
    const dml_manifest_row *row,dml_service_error *e) {
  if(object==DML_CAS_PIECE) {
    bool found=false; dml_manifest_row expected={0}; uint8_t key[33]={'P'}; memcpy(key+1,row->sha256,32);
    dml_service_code c=dml_graph_get(&p->inventory,key,sizeof(key),&expected,sizeof(expected),&found,e);
    if(!c&&(!found||expected.kind!=row->kind||expected.size!=row->size||memcmp(expected.id.bytes,row->id.bytes,16)))c=fail(e,DML_SERVICE_INTEGRITY_ERROR,"piece is not a captured union member");
    if(!c)c=dml_graph_flush(&p->inventory,e);
    return c;
  }
  uint8_t digest[32]; decode(yyjson_obj_get(intent_root(p),"manifest_sha256"),digest,32);
  bool found=!memcmp(digest,row->sha256,32);
  yyjson_val *pointers=yyjson_obj_get(intent_root(p),"pointers"),*pointer; size_t i,n;
  yyjson_arr_foreach(pointers,i,n,pointer) {
    decode(yyjson_obj_get(pointer,"manifest_sha256"),digest,32);
    if(!memcmp(digest,row->sha256,32))found=true;
  }
  return found?DML_SERVICE_OK:fail(e,DML_SERVICE_INTEGRITY_ERROR,"manifest is not a captured publication member");
}
dml_service_code dml_cas_publication_stage(dml_cas_publication *p,dml_cas_object object,
    const dml_manifest_row *row,const char *path,const char *manifest_path,dml_cas_available_fn available,
    dml_cas_attempt_fn attempt,dml_cas_put_fn put,void *ctx,dml_service_error *e) {
  if(alias(p,e,sizeof(*e))||alias(p,row,row?sizeof(*row):0)||overlap(row,row?sizeof(*row):0,e,sizeof(*e))||
      overlap(path,path?strlen(path)+1:0,e,sizeof(*e))||
      overlap(manifest_path,manifest_path?strlen(manifest_path)+1:0,e,sizeof(*e)))return DML_SERVICE_INVALID_ARGUMENT;
  if(!p||!p->info.prepared||!row||!path||!manifest_path||!available||!attempt||!put||
      (object!=DML_CAS_MANIFEST&&object!=DML_CAS_PIECE))return fail(e,DML_SERVICE_INVALID_ARGUMENT,"prepared publication and stage callbacks required");
  dml_service_code c=enter(p,e); if(c)return c;
  c=stage_inventory(p,manifest_path,e);
  if(!c)c=stage_member(p,object,row,e);
  if(!c&&object==DML_CAS_PIECE)c=dml_manifest_check_piece(path,row,e);
  else if(!c) {
    dml_manifest *m=NULL; dml_manifest_info info={0};
    c=dml_manifest_open(path,row->sha256,&m,e);
    if(!c)c=dml_manifest_get_info(m,&info,e);
    if(!c&&(row->kind||!zero(&row->id,sizeof(row->id))||info.manifest_bytes!=row->size))c=fail(e,DML_SERVICE_INTEGRITY_ERROR,"stage manifest row differs");
    dml_manifest_close(m);
  }
  bool present=false;
  if(!c)c=available(ctx,object,row,1,&present,e);
  if(!c&&!present)c=attempt(ctx,e);
  if(!c&&!present) {
    p->info.attempted=true;
    c=put(ctx,object,row->sha256,row->size,path,e);
    if(c)p->info.unknown=true;
  }
  return leave(p,c,e);
}

/* Candidate validation is nested only after complete old closure validation.
 * Each validator has its own bounded disk inventory; no graph transaction or
 * repository transaction crosses host callbacks. */
typedef struct {
  dml_cas_publication *p;
  dml_cas_fetch_fn fetch;
  dml_cas_probe_fn probe;
  void *context;
  dml_repo *old_repository;
  const char *old_directory;
} publication_work;
static dml_service_code candidates(dml_cas_publication *p,dml_service_error *e) {
  yyjson_mut_doc *doc=yyjson_mut_doc_new(&allocator);
  yyjson_mut_val *root=doc?yyjson_mut_obj(doc):NULL,*heads=doc?yyjson_mut_obj(doc):NULL,*tags=doc?yyjson_mut_obj(doc):NULL;
  yyjson_mut_val *receipts=doc?yyjson_mut_obj(doc):NULL;
  bool ok=root&&heads&&tags&&receipts&&yyjson_mut_obj_add_str(doc,root,"profile","dml-cas-typed-refs-v1")&&
      yyjson_mut_obj_add_str(doc,root,"inventory_scope","typed-sha256")&&yyjson_mut_obj_add_uint(doc,root,"version",1)&&
      yyjson_mut_obj_add_val(doc,root,"heads",heads)&&yyjson_mut_obj_add_val(doc,root,"tags",tags)&&
      yyjson_mut_obj_add_val(doc,root,"receipts",receipts);
  yyjson_val *pointers=yyjson_obj_get(intent_root(p),"pointers"),*pointer; size_t i,n;
  yyjson_arr_foreach(pointers,i,n,pointer) {
    char name[32]; snprintf(name,sizeof(name),"root%zu",i);
    yyjson_mut_val *copy=ok?yyjson_val_mut_copy(doc,pointer):NULL;
    yyjson_mut_val *key=copy?yyjson_mut_strcpy(doc,name):NULL;
    ok=ok&&key&&yyjson_mut_obj_add(equals(yyjson_obj_get(pointer,"ref_kind"),"tag")?tags:heads,key,copy);
  }
  dml_buffer bytes={0}; dml_service_code c=ok?canonical_mut(root,&bytes,e):fail(e,DML_SERVICE_RESOURCE_ERROR,"candidate plan allocation failed");
  if(!c)c=dml_cas_snapshot_open(span(&bytes),text("\"\""),span(&p->target),&p->candidates,e);
  dml_buffer_free(&bytes); yyjson_mut_doc_free(doc); return c;
}
/* Closure validation is complete before these final availability callbacks.
 * Reuse the checked private files, never payload GET or a repository writer.
 * The union checks candidate pieces once; retained manifests are deduplicated
 * separately so a late old-object fault cannot be hidden by candidate checks. */
static dml_service_code final_probe(publication_work *work,const char *directory,
    const uint8_t digest[32],bool pieces,dml_service_error *e) {
  char *manifests=dml_cas_private_join(directory,"manifests");
  char *path=manifests?dml_cas_private_object_path(manifests,digest):NULL;
  dml_manifest *m=NULL; dml_manifest_info info={0};
  dml_service_code c=path?dml_manifest_open(path,digest,&m,e):fail(e,DML_SERVICE_RESOURCE_ERROR,"availability path allocation failed");
  if(!c)c=dml_manifest_get_info(m,&info,e);
  if(!c) {
    dml_manifest_row row={.size=info.manifest_bytes}; memcpy(row.sha256,digest,32);
    c=work->probe(work->context,DML_CAS_MANIFEST,&row,1,e);
  }
  uint64_t remaining=info.record_count;
  while(!c&&pieces&&remaining) {
    dml_manifest_row rows[DML_REF_BATCH_MAX]; size_t count=0;
    while(!c&&count<DML_REF_BATCH_MAX&&remaining) {
      bool has=false; rows[count]=(dml_manifest_row){0};
      c=dml_manifest_next(m,&has,&rows[count],e);
      if(!c&&!has)c=fail(e,DML_SERVICE_INTEGRITY_ERROR,"availability manifest disappeared");
      if(!c) { count++; remaining--; }
    }
    if(!c)c=work->probe(work->context,DML_CAS_PIECE,rows,count,e);
  }
  dml_manifest_close(m); free(manifests); free(path); return c;
}
static dml_service_code final_availability(publication_work *work,const char *directory,
    const uint8_t union_digest[32],dml_service_error *e) {
  dml_cas_publication *p=work->p;
  dml_service_code c=final_probe(work,directory,union_digest,true,e);
  uint8_t seen[DML_REF_BATCH_MAX+1][32]; size_t count=1; memcpy(seen[0],union_digest,32);
  for(size_t i=0;!c&&i<dml_cas_snapshot_pointer_count(p->candidates);i++) {
    dml_cas_pointer pointer={0}; c=dml_cas_snapshot_pointer(p->candidates,i,&pointer,e);
    bool found=false; for(size_t j=0;j<count;j++)if(!memcmp(seen[j],pointer.manifest_sha256,32))found=true;
    if(!c&&!found) {
      memcpy(seen[count++],pointer.manifest_sha256,32);
      c=final_probe(work,directory,pointer.manifest_sha256,false,e);
    }
  }
  /* Old closure manifests can outnumber candidate pointers. Keep their own
   * bounded set; equality with the candidate union needs no duplicate scan. */
  count=1; memcpy(seen[0],union_digest,32);
  for(size_t i=0;!c&&i<dml_cas_snapshot_pointer_count(p->retained);i++) {
    dml_cas_pointer pointer={0}; c=dml_cas_snapshot_pointer(p->retained,i,&pointer,e);
    bool found=false; for(size_t j=0;j<count;j++)if(!memcmp(seen[j],pointer.manifest_sha256,32))found=true;
    if(!c&&!found) {
      memcpy(seen[count++],pointer.manifest_sha256,32);
      c=final_probe(work,work->old_directory,pointer.manifest_sha256,true,e);
    }
  }
  return c;
}
static dml_service_code candidate_checked(dml_repo *candidate_repo,const char *directory,void *ctx,dml_service_error *e) {
  (void)candidate_repo;
  publication_work *work=ctx; dml_cas_publication *p=work->p;
  uint8_t digest[32],stream_hash[32]; yyjson_val *intent=intent_root(p);
  if(!decode(yyjson_obj_get(intent,"manifest_sha256"),digest,32)||!decode(yyjson_obj_get(intent,"stream_sha256"),stream_hash,32))
    return fail(e,DML_SERVICE_INTEGRITY_ERROR,"candidate union identity");
  char *manifests=dml_cas_private_join(directory,"manifests"),*path=manifests?dml_cas_private_object_path(manifests,digest):NULL;
  char *stream=dml_cas_private_join(directory,"candidate-union"),*scratch=dml_cas_private_join(directory,"candidate-index");
  dml_service_code c=manifests&&path&&stream&&scratch?DML_SERVICE_OK:fail(e,DML_SERVICE_RESOURCE_ERROR,"candidate path allocation failed");
  /* Union can equal a validated per-root manifest. Existing private bytes are
   * safe to reuse; availability is still checked against the remote. */
  if(!c) {
    FILE *present=fopen(path,"rb");
    if(present) { if(fclose(present))c=fail(e,DML_SERVICE_RESOURCE_ERROR,"candidate manifest close failed"); }
    else if(errno!=ENOENT)c=fail(e,DML_SERVICE_RESOURCE_ERROR,"candidate manifest inspect failed");
    else c=work->fetch(work->context,DML_CAS_MANIFEST,digest,0,path,e);
  }
  dml_manifest *manifest=NULL; dml_manifest_info info={0};
  if(!c)c=dml_manifest_open(path,digest,&manifest,e);
  if(!c)c=dml_manifest_get_info(manifest,&info,e);
  yyjson_val *roots=yyjson_obj_get(intent,"roots");
  if(!c&&(info.root_count!=yyjson_arr_size(roots)||memcmp(info.stream_sha256,stream_hash,32)))c=fail(e,DML_SERVICE_INTEGRITY_ERROR,"candidate union pointer differs");
  for(size_t i=0;!c&&i<info.root_count;i++) { uint8_t id[16]; if(!decode(yyjson_arr_get(roots,i),id,16)||memcmp(id,info.roots[i].bytes,16))c=fail(e,DML_SERVICE_INTEGRITY_ERROR,"candidate union roots differ"); }
  if(!c)c=dml_manifest_assemble(manifest,directory,stream,p->parent,e);
  dml_manifest_close(manifest);
  dml_ref_update updates[DML_REF_BATCH_MAX]; dml_object_id expected[DML_REF_BATCH_MAX],target[DML_REF_BATCH_MAX];
  memset(updates,0,sizeof(updates));
  yyjson_val *rows=yyjson_obj_get(intent,"updates"),*row; size_t i,n;
  yyjson_arr_foreach(rows,i,n,row) {
    updates[i].kind=equals(yyjson_obj_get(row,"kind"),"tag")?DML_REF_TAG:DML_REF_HEAD;
    updates[i].name=text(yyjson_get_str(yyjson_obj_get(row,"name")));
    updates[i].op=equals(yyjson_obj_get(row,"op"),"delete")?DML_REF_DELETE:equals(yyjson_obj_get(row,"op"),"force_put")?DML_REF_FORCE_PUT:DML_REF_PUT;
    if(!yyjson_is_null(yyjson_obj_get(row,"expected"))) { decode(yyjson_obj_get(row,"expected"),expected[i].bytes,16); updates[i].expected=&expected[i]; }
    if(!yyjson_is_null(yyjson_obj_get(row,"target"))) { decode(yyjson_obj_get(row,"target"),target[i].bytes,16); updates[i].target=&target[i]; }
  }
  if(!c) { dml_error cause={0}; dml_status s=dml_repo_apply_batch_file_receipt(work->old_repository,stream,scratch,updates,yyjson_arr_size(rows),text(operation_id(p)),0,0,&cause); c=core(s,&cause,e,false); }
  if(!c)c=final_availability(work,directory,digest,e);
  dml_cas_private_remove(stream,false,&c,e);
  free(manifests); free(path); free(stream); free(scratch); return c;
}
static dml_service_code old_checked(dml_repo *repo,const char *directory,void *ctx,dml_service_error *e) {
  publication_work *work=ctx; dml_cas_publication *p=work->p; work->old_repository=repo; work->old_directory=directory;
  dml_txn *tx=NULL; dml_error cause={0};
  dml_status status=dml_txn_begin(repo,DML_TXN_WRITE,&tx,&cause);
  yyjson_val *rows=yyjson_obj_get(intent_root(p),"updates"),*row; size_t i,n;
  yyjson_arr_foreach(rows,i,n,row) {
    if(status)break;
    bool tag=equals(yyjson_obj_get(row,"kind"),"tag");
    const char *name=yyjson_get_str(yyjson_obj_get(row,"name"));
    yyjson_val *old=yyjson_obj_get(yyjson_obj_get(state_root(p),tag?"tags":"heads"),name);
    if(!old)continue;
    dml_object_id root; decode(yyjson_obj_get(old,"root"),root.bytes,16);
    status=tag?dml_txn_tag_create(tx,text(name),&root,&cause):dml_txn_ref_create(tx,text(name),&root,&cause);
  }
  if(!status)status=dml_txn_commit(&tx,&cause);
  dml_txn_abort(&tx);
  dml_service_code c=core(status,&cause,e,true);
  if(!c)c=candidates(p,e);
  if(!c)c=dml_cas_validate_then(p->candidates,work->fetch,NULL,work->context,p->parent,p->map_size,candidate_checked,work,e);
  return c;
}
static dml_service_code publication_metadata(dml_cas_publication *p,uint64_t now,dml_buffer *out,dml_service_error *e) {
  dml_buffer pruned={0}; uint64_t expired=0;
  dml_service_code c=expire(span(&p->metadata),now,p->info.historical?NULL:operation_id(p),&pruned,&expired,e);
  if(c)return c;
  p->expired+=expired;
  if(p->info.historical) { *out=pruned; return DML_SERVICE_OK; }
  yyjson_doc *doc=parse(span(&pruned)); yyjson_mut_doc *mut=yyjson_mut_doc_new(&allocator);
  yyjson_mut_val *root=doc&&mut?yyjson_val_mut_copy(mut,yyjson_doc_get_root(doc)):NULL;
  if(!root)c=fail(e,DML_SERVICE_RESOURCE_ERROR,"publication metadata allocation failed");
  yyjson_val *updates=yyjson_obj_get(intent_root(p),"updates"),*row; size_t i,n;
  yyjson_arr_foreach(updates,i,n,row) {
    if(c)break;
    bool tag=equals(yyjson_obj_get(row,"kind"),"tag");
    const char *name=yyjson_get_str(yyjson_obj_get(row,"name"));
    yyjson_mut_val *refs=yyjson_mut_obj_get(root,tag?"tags":"heads");
    if(equals(yyjson_obj_get(row,"op"),"delete")) { yyjson_mut_obj_remove_key(refs,name); continue; }
    yyjson_val *pointers=yyjson_obj_get(intent_root(p),"pointers"),*pointer; size_t j,m;
    yyjson_val *selected=NULL;
    yyjson_arr_foreach(pointers,j,m,pointer) {
      if(equals(yyjson_obj_get(pointer,"ref_kind"),tag?"tag":"head")&&
          !strcmp(yyjson_get_str(yyjson_obj_get(pointer,"root")),yyjson_get_str(yyjson_obj_get(row,"target"))))selected=pointer;
    }
    yyjson_mut_val *copy=selected?yyjson_val_mut_copy(mut,selected):NULL;
    yyjson_mut_val *key=copy?yyjson_mut_strcpy(mut,name):NULL;
    if(!key||!yyjson_mut_obj_put(refs,key,copy))c=fail(e,DML_SERVICE_RESOURCE_ERROR,"publication pointer allocation failed");
  }
  yyjson_doc *receipt_doc=!c?parse(span(&p->receipt_intent)):NULL;
  yyjson_mut_val *receipt=!c?yyjson_mut_obj(mut):NULL,*receipt_intent=receipt_doc?yyjson_val_mut_copy(mut,yyjson_doc_get_root(receipt_doc)):NULL;
  yyjson_mut_val *receipt_key=!c&&receipt&&receipt_intent?yyjson_mut_strcpy(mut,operation_id(p)):NULL;
  if(!c&&(!receipt_key||!yyjson_mut_obj_add_val(mut,receipt,"intent",receipt_intent)||
      !yyjson_mut_obj_add_uint(mut,receipt,"created_at",now)||
      !yyjson_mut_obj_put(yyjson_mut_obj_get(root,"receipts"),receipt_key,receipt)))c=fail(e,DML_SERVICE_RESOURCE_ERROR,"publication receipt allocation failed");
  if(!c)c=canonical_mut(root,out,e);
  yyjson_doc_free(receipt_doc); yyjson_doc_free(doc); yyjson_mut_doc_free(mut); dml_buffer_free(&pruned); return c;
}
dml_service_code dml_cas_publication_publish(dml_cas_publication *p,dml_cas_fetch_fn fetch,
    dml_cas_probe_fn probe,dml_cas_attempt_fn attempt,dml_cas_metadata_fn metadata_cas,
    void *ctx,uint64_t now,dml_service_error *e) {
  if(alias(p,e,sizeof(*e)))return DML_SERVICE_INVALID_ARGUMENT;
  if(!p||!p->info.prepared||!fetch||!probe||!attempt||!metadata_cas)return fail(e,DML_SERVICE_INVALID_ARGUMENT,"prepared publication and callbacks required");
  dml_service_code c=enter(p,e); if(c)return c;
  int inventory_cleanup=dml_graph_close(&p->inventory,e);
  if(inventory_cleanup)return leave(p,dml_service_fail(e,DML_SERVICE_RESOURCE_ERROR,DML_STORAGE_ERROR,inventory_cleanup,"cas.publication","stage inventory cleanup failed"),e);
  /* Time may cross a strict TTL boundary after preflight. Re-evaluate only
   * the copied original snapshot: never read/adopt newer remote metadata. An
   * expired matching receipt no longer bypasses the captured ref guards. */
  dml_buffer current={0}; uint64_t expired=0;
  c=expire(span(&p->metadata),now,NULL,&current,&expired,e);
  yyjson_doc *state=!c?parse(span(&current)):NULL;
  dml_cas_snapshot *retained=NULL;
  if(!c&&!state)c=fail(e,DML_SERVICE_RESOURCE_ERROR,"metadata allocation failed");
  if(!c)c=dml_cas_snapshot_open(span(&current),text("\"\""),span(&p->target),&retained,e);
  if(!c) {
    dml_buffer_free(&p->metadata); p->metadata=current; current=(dml_buffer){0};
    yyjson_doc_free(p->state); p->state=state; state=NULL;
    dml_cas_snapshot_close(p->retained); p->retained=retained; retained=NULL;
    p->expired+=expired; p->info.historical=false;
    c=check_receipt_guard(p,e);
  }
  yyjson_doc_free(state); dml_cas_snapshot_close(retained); dml_buffer_free(&current);
  publication_work work={p,fetch,probe,ctx,NULL,NULL};
  if(!c&&!p->info.historical)c=dml_cas_validate_then(p->retained,fetch,NULL,ctx,p->parent,p->map_size,old_checked,&work,e);
  dml_buffer metadata={0};
  if(!c)c=publication_metadata(p,now,&metadata,e);
  /* Validate the complete resulting metadata/root bound before any mutation. */
  dml_cas_snapshot *result=NULL;
  if(!c)c=dml_cas_snapshot_open(span(&metadata),text("\"\""),span(&p->target),&result,e);
  dml_cas_snapshot_close(result);
  if(!c&&(p->expired||!p->info.historical)) {
    c=attempt(ctx,e);
    if(!c) {
      bool published=false; p->info.attempted=true;
      c=metadata_cas(ctx,span(&p->etag),span(&metadata),&published,e);
      if(c)p->info.unknown=true;
      else if(!published)c=fail(e,DML_SERVICE_CONFLICT,"original ETag publication lost");
      else p->info.published=true;
    }
  }
  if(!c&&p->info.historical)p->info.published=true;
  p->info.terminal=true; dml_buffer_free(&metadata);
  return leave(p,c,e);
}
dml_service_code dml_cas_publication_inspect(const dml_cas_publication *p,dml_cas_publication_info *out,dml_service_error *e) {
  if(alias(p,out,sizeof(*out))||alias(p,e,sizeof(*e))||overlap(out,sizeof(*out),e,sizeof(*e)))return DML_SERVICE_INVALID_ARGUMENT;
  if(!p||!out||!zero(out,sizeof(*out)))return fail(e,DML_SERVICE_INVALID_ARGUMENT,"publication and zero output required");
  *out=p->info; dml_service_error_clear(e); return DML_SERVICE_OK;
}
