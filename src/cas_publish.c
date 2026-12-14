#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64
#include "dml/cas.h"
#include "dml/operation.h"
#include "cas_internal.h"
#include "cas_pack_internal.h"
#include "repo_internal.h"
#include "repo_storage.h"
#include "fs_identity.h"
#include "encoding.h"
#include "sha256.h"
#include "service_internal.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <direct.h>
#include <io.h>
#define pub_mkdir(p) _mkdir(p)
#define pub_sync _commit
#define pub_fileno _fileno
#else
#include <sys/stat.h>
#include <unistd.h>
#define pub_mkdir(p) mkdir(p,0700)
#define pub_sync fsync
#define pub_fileno fileno
#endif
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
typedef struct { dml_cas_pack_info pack; bool staged,resumed; } planned_pack;
struct dml_cas_publication {
  dml_cas_snapshot *snapshot;
  dml_buffer metadata,etag,target,intent,receipt_intent,candidate;
  yyjson_doc *state,*descriptor;
  dml_cas_catalog catalog;
  dml_commit_graph plan;
  dml_repo *repository;
  char *directory,*cache,*parent,*imported_path;
  dml_cas_fetch_fn fetch;
  void *fetch_context;
  size_t map_size,count;
  uint64_t now;
  bool busy,owned_repository,storage_loaded,saved_found,saved_complete,from_plan;
  dml_cas_publication_info info;
};
static dml_bytes span(const dml_buffer *b) { return (dml_bytes){b->data,b->len}; }
static dml_bytes text(const char *s) { return (dml_bytes){(const uint8_t *)s,strlen(s)}; }
static dml_service_code fail(dml_service_error *e,dml_service_code c,const char *s) {
  return dml_service_fail(e,c,c==DML_SERVICE_RESOURCE_ERROR?DML_OUT_OF_MEMORY:
      c==DML_SERVICE_INTEGRITY_ERROR?DML_INTEGRITY_ERROR:DML_OK,0,"cas.publication",s);
}
static dml_service_code io(dml_service_error *e,const char *s) {
  return dml_service_fail(e,DML_SERVICE_RESOURCE_ERROR,DML_STORAGE_ERROR,errno,"cas.publication",s);
}
static dml_service_code stale(dml_service_error *e,const char *s) {
  return dml_service_fail(e,DML_SERVICE_CORE_ERROR,DML_INVALID_STATE,0,"cas.publication",s);
}
static dml_service_code native(dml_status s,const dml_error *cause,dml_service_error *e) {
  return s?dml_service_from_core(e,cause,"cas.publication",false):DML_SERVICE_OK;
}
static bool overlap(const void *a,size_t an,const void *b,size_t bn) {
  if (!a || !b || !an || !bn) return false;
  uintptr_t x=(uintptr_t)a,y=(uintptr_t)b; return x<=y?y-x<an:x-y<bn;
}
static bool zero(const void *p,size_t n) { const uint8_t *b=p; for (size_t i=0;i<n;i++) if (b[i]) return false; return true; }
static bool alias(const dml_cas_publication *p,const void *out,size_t n) {
  if (overlap(p,p?sizeof(*p):0,out,n)) return true;
  if (p) {
    const dml_buffer *b[]={&p->metadata,&p->etag,&p->target,&p->intent,&p->receipt_intent,&p->candidate};
    for (size_t i=0;i<6;i++) if (overlap(b[i]->data,b[i]->len,out,n)) return true;
  }
  return false;
}
static bool equals(yyjson_val *v,const char *s) { return yyjson_is_str(v)&&yyjson_get_len(v)==strlen(s)&&!memcmp(yyjson_get_str(v),s,strlen(s)); }
static yyjson_doc *parse(dml_bytes b) { return yyjson_read_opts((char *)b.data,b.len,YYJSON_READ_NUMBER_AS_RAW,&allocator,NULL); }
static uint64_t number(yyjson_val *v) {
  const char *s=yyjson_get_raw(v); uint64_t n=0;
  if (s) for (size_t i=0;i<yyjson_get_len(v);i++) n=n*10+(unsigned)(s[i]-'0');
  return n;
}
static bool decode(yyjson_val *v,uint8_t *out,size_t n) {
  if (!yyjson_is_str(v)||yyjson_get_len(v)!=n*2) return false;
  const char *s=yyjson_get_str(v);
  for (size_t i=0;i<n;i++) {
    unsigned a=s[i*2],b=s[i*2+1];
    if (!((a>='0'&&a<='9')||(a>='a'&&a<='f'))||!((b>='0'&&b<='9')||(b>='a'&&b<='f'))) return false;
    out[i]=(uint8_t)((a<='9'?a-'0':a-'a'+10)*16+(b<='9'?b-'0':b-'a'+10));
  }
  return true;
}
static void hex(const uint8_t *b,size_t n,char *out) {
  const char *digits="0123456789abcdef";
  for (size_t i=0;i<n;i++) { out[i*2]=digits[b[i]>>4]; out[i*2+1]=digits[b[i]&15]; }
  out[n*2]=0;
}
static char *copy_string(const char *s) {
  if (!s) return NULL;
  char *p=pub_malloc(strlen(s)+1); if (p) strcpy(p,s); return p;
}
static dml_service_code canonical(yyjson_mut_val *v,dml_buffer *out,dml_service_error *e) {
  size_t n=0; char *bytes=yyjson_mut_val_write_opts(v,0,&allocator,&n,NULL);
  if (!bytes) return fail(e,DML_SERVICE_RESOURCE_ERROR,"JSON allocation failed");
  dml_structured_options options={DML_CAS_METADATA_MAX_SIZE,DML_CAS_METADATA_MAX_SIZE,false};
  dml_service_code code=dml_structured_canonicalize((dml_bytes){(uint8_t *)bytes,n},&options,out,e);
  free(bytes); return code;
}
static yyjson_val *intent_root(const dml_cas_publication *p) { return yyjson_doc_get_root(p->descriptor); }
static yyjson_val *state_root(const dml_cas_publication *p) { return yyjson_doc_get_root(p->state); }
static const char *operation_id(const dml_cas_publication *p) { return yyjson_get_str(yyjson_obj_get(intent_root(p),"operation_id")); }
static char *pack_path(const dml_cas_publication *p,const dml_cas_pack_info *pack) {
  char *directory=dml_cas_private_join(p->directory,"packs");
  char *path=directory?dml_cas_private_object_path(directory,pack->sha256):NULL;
  free(directory); return path;
}
static dml_service_code guards(dml_cas_publication *p,dml_service_error *e) {
  yyjson_val *updates=yyjson_obj_get(intent_root(p),"updates"),*row; size_t i,n;
  yyjson_arr_foreach(updates,i,n,row) {
    const char *ns=equals(yyjson_obj_get(row,"kind"),"tag")?"tags":"heads";
    yyjson_val *old=yyjson_obj_get(yyjson_obj_get(state_root(p),ns),yyjson_get_str(yyjson_obj_get(row,"name")));
    yyjson_val *expected=yyjson_obj_get(row,"expected");
    if ((old&&yyjson_is_null(expected))||(!old&&!yyjson_is_null(expected))||(old&&!yyjson_equals(old,expected)))
      return stale(e,"original batch ref guard differs");
  }
  return DML_SERVICE_OK;
}
void dml_cas_publication_close(dml_cas_publication *p) {
  if (!p || p->busy) return;
  if (p->owned_repository) (void)dml_repo_close(&p->repository,NULL);
  dml_service_code cleanup=DML_SERVICE_OK;
  if (p->imported_path) dml_cas_private_clean(p->imported_path,&cleanup,NULL);
  (void)dml_cas_catalog_close(&p->catalog,NULL);
  (void)dml_graph_close(&p->plan,NULL);
  dml_cas_snapshot_close(p->snapshot); yyjson_doc_free(p->state); yyjson_doc_free(p->descriptor);
  dml_buffer_free(&p->metadata); dml_buffer_free(&p->etag); dml_buffer_free(&p->target);
  dml_buffer_free(&p->intent); dml_buffer_free(&p->receipt_intent); dml_buffer_free(&p->candidate);
  free(p->directory); free(p->cache); free(p->parent); free(p->imported_path); free(p);
}
dml_service_code dml_cas_publication_open(const dml_cas_snapshot *s,dml_bytes intent,
    const dml_cas_publication_options *o,dml_cas_publication **out,dml_service_error *e) {
  if (dml_cas_snapshot_alias(s,out,sizeof(*out))||dml_cas_snapshot_alias(s,e,sizeof(*e))||
      overlap(out,sizeof(*out),e,sizeof(*e))||overlap(intent.data,intent.len,out,sizeof(*out))||
      overlap(intent.data,intent.len,e,sizeof(*e))||overlap(o,o?sizeof(*o):0,out,sizeof(*out))||
      overlap(o,o?sizeof(*o):0,e,sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!s || !o || !out || *out) return fail(e,DML_SERVICE_INVALID_ARGUMENT,"snapshot, options and fresh output required");
  const char *paths[]={o->directory,o->pack_cache,o->scratch_parent};
  for (size_t i=0;i<3;i++) {
    if (paths[i] && (overlap(paths[i],strlen(paths[i])+1,out,sizeof(*out))||overlap(paths[i],strlen(paths[i])+1,e,sizeof(*e)))) return DML_SERVICE_INVALID_ARGUMENT;
    if (paths[i] && !*paths[i]) return fail(e,DML_SERVICE_INVALID_ARGUMENT,"empty path");
  }
  if (o->import_map_size<1048576) return fail(e,DML_SERVICE_INVALID_BOUNDS,"import map must be at least 1 MiB");
  dml_cas_publication *p=pub_malloc(sizeof(*p));
  if (!p) return fail(e,DML_SERVICE_RESOURCE_ERROR,"publication allocation failed");
  memset(p,0,sizeof(*p)); p->repository=o->repository; p->map_size=o->import_map_size; p->now=o->now_epoch_s;
  dml_service_code code=dml_operation_canonicalize(DML_OPERATION_INTENT,intent,true,&p->intent,e);
  if (!code) code=dml_cas_snapshot_metadata(s,&p->metadata,e);
  if (!code) code=dml_cas_snapshot_etag(s,&p->etag,e);
  if (!code) code=dml_cas_snapshot_target(s,&p->target,e);
  if (!code) code=dml_cas_receipt_lookup_validate(span(&p->intent),span(&p->target),e);
  if (!code) {
    p->state=parse(span(&p->metadata)); p->descriptor=parse(span(&p->intent));
    if (!p->state || !p->descriptor) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"publication JSON allocation failed");
  }
  yyjson_mut_doc *mut=!code?yyjson_mut_doc_new(&allocator):NULL;
  yyjson_mut_val *receipt=mut?yyjson_val_mut_copy(mut,intent_root(p)):NULL;
  yyjson_mut_val *null=receipt?yyjson_mut_null(mut):NULL,*key=null?yyjson_mut_str(mut,"local"):NULL;
  if (!code && (!key || !yyjson_mut_obj_put(receipt,key,null))) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"receipt allocation failed");
  if (!code) code=canonical(receipt,&p->receipt_intent,e);
  yyjson_mut_doc_free(mut);
  /* Receipt identity precedes source, directory/cache IO, guards and TTL. */
  dml_buffer historical={0};
  if (!code) {
    code=dml_cas_receipt_lookup(s,span(&p->intent),&historical,e);
    if (!code) p->info.historical=true;
    else if (code==DML_SERVICE_NOT_FOUND) { code=DML_SERVICE_OK; dml_service_error_clear(e); }
  }
  dml_buffer_free(&historical);
  if (!code && !p->info.historical) code=guards(p,e);
  if (!code && !p->info.historical && !o->directory) code=fail(e,DML_SERVICE_INVALID_ARGUMENT,"new publication requires a data directory");
  if (!code) {
    p->directory=copy_string(o->directory); p->cache=copy_string(o->pack_cache); p->parent=copy_string(o->scratch_parent);
    if ((o->directory&&!p->directory)||(o->pack_cache&&!p->cache)||(o->scratch_parent&&!p->parent)) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"path allocation failed");
  }
  if (!code) code=dml_cas_snapshot_open(span(&p->metadata),p->etag.len?span(&p->etag):text("\"\""),span(&p->target),&p->snapshot,e);
  if (code) dml_cas_publication_close(p); else { *out=p; dml_service_error_clear(e); }
  return code;
}
static dml_service_code source_identity(dml_cas_publication *p,dml_service_error *e) {
  yyjson_val *local=yyjson_obj_get(intent_root(p),"local");
  if (!yyjson_is_null(local)) {
    const char *path=yyjson_get_str(yyjson_obj_get(local,"repository"));
    dml_fs_handle captured; dml_fs_init(&captured);
    dml_service_code code=dml_fs_open(path,true,&captured,e);
    if (!code && strcmp(captured.identity,yyjson_get_str(yyjson_obj_get(local,"repository_identity")))) code=fail(e,DML_SERVICE_CONFLICT,"captured source identity differs");
    if (!code && p->repository) {
      dml_fs_handle actual; dml_fs_init(&actual); code=dml_fs_open(p->repository->path,true,&actual,e);
      if (code==DML_SERVICE_NOT_FOUND) code=fail(e,DML_SERVICE_CONFLICT,"runtime source no longer names the captured source");
      if (!code && strcmp(actual.identity,captured.identity)) code=fail(e,DML_SERVICE_CONFLICT,"runtime source differs from captured source");
      dml_fs_close(&actual);
    }
    dml_fs_close(&captured); if (code) return code;
  }
  return DML_SERVICE_OK;
}
static dml_service_code source(dml_cas_publication *p,dml_service_error *e) {
  dml_service_code code=source_identity(p,e); if (code) return code;
  yyjson_val *local=yyjson_obj_get(intent_root(p),"local"); dml_error cause={0};
  if (!yyjson_is_null(local)) {
    const char *path=yyjson_get_str(yyjson_obj_get(local,"repository"));
    if (!p->repository) {
      dml_status status=dml_repo_open_readonly(path,&p->repository,&cause);
      if (status) return native(status,&cause,e);
      p->owned_repository=true;
    }
  }
  if (!p->repository) return stale(e,"receipt absent and no captured source or complete verified plan");
  return native(dml_repo_transfer_ready(p->repository,&cause),&cause,e);
}
/* Local all-parent ancestry, never a remote-old-closure preflight. */
static dml_service_code ancestry(dml_cas_publication *p,dml_service_error *e) {
  dml_txn *txn=NULL; dml_error cause={0};
  dml_service_code code=native(dml_txn_begin(p->repository,DML_TXN_READ,&txn,&cause),&cause,e);
  yyjson_val *row,*updates=yyjson_obj_get(intent_root(p),"updates"); size_t i,n;
  yyjson_arr_foreach(updates,i,n,row) {
    if (code) break;
    if (!equals(yyjson_obj_get(row,"kind"),"head") || !equals(yyjson_obj_get(row,"op"),"put") || yyjson_is_null(yyjson_obj_get(row,"expected"))) continue;
    dml_object_id expected={0},target={0}; (void)decode(yyjson_obj_get(row,"expected"),expected.bytes,16); (void)decode(yyjson_obj_get(row,"target"),target.bytes,16);
    dml_commit_graph graph={0}; code=dml_graph_open_at(&graph,p->parent,".dml-cas-ancestry-",e);
    if (!code) code=dml_graph_push(&graph,(dml_graph_task){target,0},e);
    bool reached=false; uint64_t edges=0,visited=0;
    while (!code && graph.pending && !reached) {
      dml_graph_task task={0}; code=dml_graph_pop(&graph,&task,e); uint8_t state=0;
      if (!code) code=dml_graph_state(&graph,&task.id,&state,e);
      if (code || state) continue;
      if (!memcmp(task.id.bytes,expected.bytes,16)) { reached=true; break; }
      if (++visited>DML_GRAPH_MAX_COUNT) { code=fail(e,DML_SERVICE_INVALID_BOUNDS,"ancestry record limit"); break; }
      code=dml_graph_mark(&graph,&task.id,1,e); dml_bytes bytes={0};
      if (!code) code=native(dml_txn_borrow_object(txn,DML_REC_COMMIT,&task.id,16u<<20,&bytes,&cause),&cause,e);
      dml_dependency_cursor *cursor=NULL;
      if (!code) code=native(dml_dependencies_open(bytes,&cursor,&cause),&cause,e);
      while (!code) {
        bool found=false; dml_record_type type=0; dml_object_id id={0};
        code=native(dml_dependencies_next(cursor,&found,&type,&id,&cause),&cause,e);
        if (code || !found) break;
        if (type!=DML_REC_COMMIT) continue;
        if (++edges>DML_GRAPH_MAX_COUNT) { code=fail(e,DML_SERVICE_INVALID_BOUNDS,"ancestry edge limit"); break; }
        code=dml_graph_push(&graph,(dml_graph_task){id,0},e);
      }
      dml_dependencies_close(cursor);
    }
    int cleanup=dml_graph_close(&graph,e);
    if (!code && cleanup) code=dml_service_fail(e,DML_SERVICE_RESOURCE_ERROR,DML_STORAGE_ERROR,cleanup,"cas.publication","ancestry scratch cleanup failed");
    if (!code && !reached) code=stale(e,"head replacement is not a local all-parent fast-forward");
  }
  dml_txn_abort(&txn); return code;
}
static dml_service_code add_pack(dml_cas_publication *p,const dml_cas_pack_info *pack,dml_service_error *e) {
  if (p->count==DML_GRAPH_MAX_COUNT) return fail(e,DML_SERVICE_INVALID_BOUNDS,"planned pack limit");
  uint8_t key[33]={'p'}; memcpy(key+1,pack->sha256,32); planned_pack row={.pack=*pack},old={0}; bool found=false;
  dml_service_code code=dml_graph_get(&p->plan,key,sizeof(key),&old,sizeof(old),&found,e);
  if (!code && !found) code=dml_graph_put(&p->plan,key,sizeof(key),&row,sizeof(row),e);
  if (!code) { key[0]='q'; code=dml_graph_put(&p->plan,key,sizeof(key),pack,sizeof(*pack),e); }
  if (!code && !found) p->count++;
  return code;
}
static dml_service_code build_one(dml_cas_publication *p,const char *frames,uint64_t count,dml_service_error *e) {
  FILE *f=fopen(frames,"r+b"); if (!f) return io(e,"opening pack DMLF count failed");
  uint8_t header[16]={'D','M','L','F',1,0,0,0}; dml_write_u64_le(header+8,count);
  dml_service_code code=fwrite(header,1,16,f)==16?DML_SERVICE_OK:io(e,"writing pack DMLF count failed");
  if (fclose(f) && !code) code=io(e,"closing pack DMLF failed");
  char *temp=dml_cas_private_join(p->plan.directory,"built.pack"); dml_cas_pack_info pack={0};
  if (!code && !temp) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"pack temporary path allocation failed");
  if (!code) code=dml_cas_pack_build(frames,temp,p->parent,&pack,e);
  char *destination=!code?pack_path(p,&pack):NULL;
  if (!code && !destination) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"pack destination allocation failed");
  if (!code) code=dml_cas_pack_install(temp,destination,&pack,p->parent,e);
  if (!code) code=add_pack(p,&pack,e);
  dml_cas_private_remove(temp,false,&code,e); free(temp); free(destination); return code;
}
static dml_service_code split(dml_cas_publication *p,const char *delta,dml_service_error *e) {
  FILE *input=fopen(delta,"rb"),*output=NULL; dml_service_code code=input?DML_SERVICE_OK:io(e,"opening delta DMLF failed");
  uint8_t header[24],*frame=NULL; uint64_t remaining=0,count=0,bytes=0;
  char *path=dml_cas_private_join(p->plan.directory,"one.dmlf");
  if (!code && !path) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"split path allocation failed");
  if (!code && fread(header,1,16,input)!=16) code=io(e,"reading delta DMLF header failed");
  if (!code) { remaining=dml_read_u64_le(header+8); frame=pub_malloc((16u<<20)+24u); if (!frame) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"split frame allocation failed"); }
  while (!code && remaining) {
    if (fread(frame,1,24,input)!=24) { code=io(e,"reading delta frame failed"); break; }
    uint32_t packed=dml_read_u32_le(frame+4),length=packed+24;
    if (packed<20 || packed>(16u<<20)) { code=fail(e,DML_SERVICE_INTEGRITY_ERROR,"native delta frame bounds"); break; }
    if (output && ((packed>=(1u<<20)) || bytes+length>(16u<<20))) {
      if (fclose(output)) code=io(e,"closing split DMLF failed");
      output=NULL;
      if (!code) code=build_one(p,path,count,e);
      dml_cas_private_remove(path,false,&code,e); count=bytes=0;
    }
    if (!code && !output) {
      output=fopen(path,"wbx"); if (!output) code=io(e,"creating split DMLF failed");
      else { memset(header,0,16); memcpy(header,"DMLF",4); dml_write_u32_le(header+4,1); if (fwrite(header,1,16,output)!=16) code=io(e,"writing split header failed"); }
    }
    if (!code && fread(frame+24,1,packed,input)!=packed) code=io(e,"reading delta record failed");
    if (!code && fwrite(frame,1,length,output)!=length) code=io(e,"writing split frame failed");
    if (!code) { count++; bytes+=length; remaining--; }
    if (!code && packed>=(1u<<20)) {
      if (fclose(output)) code=io(e,"closing singleton DMLF failed");
      output=NULL;
      if (!code) code=build_one(p,path,count,e);
      dml_cas_private_remove(path,false,&code,e); count=bytes=0;
    }
  }
  if (output) { if (fclose(output)&&!code) code=io(e,"closing final split failed"); if (!code) code=build_one(p,path,count,e); }
  if (input && fclose(input)&&!code) code=io(e,"closing delta DMLF failed");
  dml_cas_private_remove(path,false,&code,e); free(path); free(frame); return code;
}
static yyjson_mut_val *descriptor(yyjson_mut_doc *doc,const dml_cas_pack_info *pack,bool sha) {
  char whole[65],index[65]; hex(pack->sha256,32,whole); hex(pack->index_sha256,32,index);
  yyjson_mut_val *row=yyjson_mut_obj(doc);
  if (!row || (sha&&!yyjson_mut_obj_add_strcpy(doc,row,"sha256",whole)) ||
      !yyjson_mut_obj_add_uint(doc,row,"size",pack->size) || !yyjson_mut_obj_add_uint(doc,row,"index_offset",pack->index_offset) ||
      !yyjson_mut_obj_add_strcpy(doc,row,"index_sha256",index) || !yyjson_mut_obj_add_uint(doc,row,"records",pack->records)) return NULL;
  return row;
}
static dml_service_code candidate(dml_cas_publication *p,uint64_t now,dml_buffer *out,dml_service_error *e) {
  yyjson_mut_doc *doc=yyjson_mut_doc_new(&allocator);
  yyjson_mut_val *root=doc?yyjson_val_mut_copy(doc,state_root(p)):NULL;
  dml_service_code code=root?DML_SERVICE_OK:fail(e,DML_SERVICE_RESOURCE_ERROR,"candidate allocation failed");
  uint64_t ttl=number(yyjson_obj_get(state_root(p),"receipt_ttl_seconds"));
  if (!code && ttl && now>ttl) {
    yyjson_val *key,*value; size_t i,n;
    yyjson_obj_foreach(yyjson_obj_get(state_root(p),"receipts"),i,n,key,value) {
      if (strcmp(yyjson_get_str(key),operation_id(p)) && number(yyjson_obj_get(value,"created_at"))<now-ttl)
        yyjson_mut_obj_remove_keyn(yyjson_mut_obj_get(root,"receipts"),yyjson_get_str(key),yyjson_get_len(key));
    }
  }
  uint8_t key[33]={0}; size_t len=0;
  while (!code) {
    planned_pack pack={0}; bool found=false;
    code=dml_graph_scan(&p->plan,'p',key,&len,sizeof(key),&pack,sizeof(pack),&found,e);
    if (code || !found) break;
    char sha[65]; hex(pack.pack.sha256,32,sha);
    yyjson_mut_val *row=descriptor(doc,&pack.pack,false),*name=row?yyjson_mut_strcpy(doc,sha):NULL;
    if (!name || !yyjson_mut_obj_put(yyjson_mut_obj_get(root,"packs"),name,row)) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"candidate pack allocation failed");
  }
  yyjson_val *row,*updates=yyjson_obj_get(intent_root(p),"updates"); size_t i,n;
  yyjson_arr_foreach(updates,i,n,row) {
    if (code) break;
    yyjson_mut_val *map=yyjson_mut_obj_get(root,equals(yyjson_obj_get(row,"kind"),"tag")?"tags":"heads");
    const char *name=yyjson_get_str(yyjson_obj_get(row,"name"));
    if (equals(yyjson_obj_get(row,"op"),"delete")) yyjson_mut_obj_remove_key(map,name);
    else {
      yyjson_mut_val *value=yyjson_val_mut_copy(doc,yyjson_obj_get(row,"target")),*k=value?yyjson_mut_strcpy(doc,name):NULL;
      if (!k || !yyjson_mut_obj_put(map,k,value)) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"candidate ref allocation failed");
    }
  }
  yyjson_doc *receipt_doc=!code?parse(span(&p->receipt_intent)):NULL;
  yyjson_mut_val *receipt=receipt_doc?yyjson_mut_obj(doc):NULL;
  yyjson_mut_val *intent=receipt?yyjson_val_mut_copy(doc,yyjson_doc_get_root(receipt_doc)):NULL;
  yyjson_mut_val *name=intent?yyjson_mut_strcpy(doc,operation_id(p)):NULL;
  if (!code && (!name || !yyjson_mut_obj_add_uint(doc,receipt,"created_at",now) ||
      !yyjson_mut_obj_add_val(doc,receipt,"intent",intent) ||
      !yyjson_mut_obj_put(yyjson_mut_obj_get(root,"receipts"),name,receipt))) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"candidate receipt allocation failed");
  if (!code) code=canonical(root,out,e);
  dml_cas_snapshot *checked=NULL;
  if (!code) code=dml_cas_snapshot_open(span(out),text("\"\""),span(&p->target),&checked,e);
  dml_cas_snapshot_close(checked); yyjson_doc_free(receipt_doc); yyjson_mut_doc_free(doc);
  if (code) dml_buffer_free(out);
  return code;
}
static dml_service_code save_plan(dml_cas_publication *p,dml_service_error *e) {
  return dml_cas_plan_save(p->directory,span(&p->intent),span(&p->metadata),true,&p->plan,'q',e);
}
static dml_service_code prepare_storage(dml_cas_publication *p,dml_service_error *e) {
  if (p->storage_loaded) return DML_SERVICE_OK;
  dml_service_code code=dml_graph_open_at(&p->plan,p->parent,".dml-cas-plan-",e);
  if (!code) code=dml_cas_plan_load(p->directory,span(&p->intent),true,p->parent,&p->plan,'q',&p->saved_found,&p->saved_complete,e);
  uint8_t key[33]={0}; size_t len=0;
  while (!code) {
    dml_cas_pack_info pack={0}; bool found=false;
    code=dml_graph_scan(&p->plan,'q',key,&len,sizeof(key),&pack,sizeof(pack),&found,e);
    if (code||!found) break;
    code=add_pack(p,&pack,e);
    if (!code) {
      uint8_t planned[33]={'p'}; memcpy(planned+1,pack.sha256,32);
      planned_pack value={.pack=pack,.resumed=true};
      code=dml_graph_put(&p->plan,planned,sizeof(planned),&value,sizeof(value),e);
    }
  }
  if (!code) code=dml_graph_flush(&p->plan,e);
  if (!code) p->storage_loaded=true;
  return code;
}
static dml_service_code recovery_fetch(void *context,const uint8_t digest[32],uint64_t size,bool ranged,
    uint64_t start,uint64_t end,const char *destination,dml_service_error *e) {
  dml_cas_publication *p=context; uint8_t key[33]={'q'}; memcpy(key+1,digest,32);
  dml_cas_pack_info pack={0}; bool found=false;
  dml_service_code code=dml_graph_get(&p->plan,key,sizeof(key),&pack,sizeof(pack),&found,e);
  if (!code) code=dml_graph_flush(&p->plan,e);
  if (code) return code;
  if (!found) return p->fetch(p->fetch_context,digest,size,ranged,start,end,destination,e);
  if (ranged||size!=pack.size) return fail(e,DML_SERVICE_INTEGRITY_ERROR,"saved pack request differs from verified descriptor");
  char *source=pack_path(p,&pack); FILE *input=source?fopen(source,"rb"):NULL,*output=NULL;
  if (!source) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"recovery path allocation failed");
  else if (!input) code=io(e,"opening verified saved pack failed");
  bool owned=false;
  if (!code) { output=fopen(destination,"wbx"); if (!output) code=io(e,"creating recovery copy failed"); else owned=true; }
  uint8_t bytes[65536]; uint64_t remaining=size;
  while (!code&&remaining) {
    size_t n=remaining>sizeof(bytes)?sizeof(bytes):(size_t)remaining;
    if (fread(bytes,1,n,input)!=n) code=io(e,"reading recovery pack failed");
    if (!code&&fwrite(bytes,1,n,output)!=n) code=io(e,"writing recovery pack failed");
    remaining-=n;
  }
  if (input&&fclose(input)&&!code) code=io(e,"closing recovery source failed");
  if (output&&fclose(output)&&!code) code=io(e,"closing recovery output failed");
  if (code&&owned) dml_cas_private_remove(destination,false,&code,e);
  free(source); return code;
}
static dml_service_code add_saved_indexes(dml_cas_publication *p,dml_service_error *e) {
  uint8_t key[33]={0}; size_t len=0; dml_service_code code=DML_SERVICE_OK;
  while (!code) {
    dml_cas_pack_info pack={0}; bool found=false;
    code=dml_graph_scan(&p->plan,'q',key,&len,sizeof(key),&pack,sizeof(pack),&found,e);
    if (code||!found) break;
    char *path=pack_path(p,&pack);
    if (!path) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"saved index path allocation failed");
    if (!code) code=dml_cas_catalog_add_pack(&p->catalog,&pack,path,e);
    free(path);
  }
  return code;
}
static dml_service_code recover_source(dml_cas_publication *p,const dml_object_id *roots,size_t count,dml_service_error *e) {
  char *frames=dml_cas_private_join(p->plan.directory,"recovered.dmlf");
  p->imported_path=dml_cas_private_join(p->plan.directory,"recovered-repository");
  dml_service_code code=frames&&p->imported_path?DML_SERVICE_OK:fail(e,DML_SERVICE_RESOURCE_ERROR,"recovered source path allocation failed");
  if (!code) code=dml_cas_catalog_frames(&p->catalog,NULL,roots,count,false,recovery_fetch,p,frames,e);
  dml_error cause={0}; dml_txn *txn=NULL;
  if (!code) { dml_repo_options options={.create=true,.map_size=p->map_size}; p->owned_repository=true; code=native(dml_repo_open(p->imported_path,&options,&p->repository,&cause),&cause,e); }
  if (!code) code=native(dml_txn_begin(p->repository,DML_TXN_WRITE,&txn,&cause),&cause,e);
  if (!code) code=native(dml_txn_import_frames_file(txn,frames,&cause),&cause,e);
  if (!code) code=native(dml_txn_commit(&txn,&cause),&cause,e);
  dml_txn_abort(&txn);
  if (!code) code=ancestry(p,e);
  dml_cas_private_remove(frames,false,&code,e); free(frames); return code;
}
dml_bytes dml_cas_publication_candidate_bytes(const dml_cas_publication *p) {
  return p&&p->info.prepared&&!p->info.historical?span(&p->candidate):(dml_bytes){0};
}
dml_service_code dml_cas_publication_preflight(dml_cas_publication *p,dml_service_error *e) {
  if (!p || p->info.terminal) return fail(e,DML_SERVICE_INVALID_ARGUMENT,"active publication required");
  if (p->info.historical) return DML_SERVICE_OK;
  yyjson_val *roots=yyjson_obj_get(intent_root(p),"roots"); size_t count=yyjson_arr_size(roots);
  dml_object_id ids[DML_REF_BATCH_MAX];
  for (size_t i=0;i<count;i++) (void)decode(yyjson_arr_get(roots,i),ids[i].bytes,16);
  /* Source attachment is not a load/lookup requirement. After receipt absence,
   * reject a bad existing source before even inspecting saved payload bytes.
   * Only genuine captured-path absence may proceed to complete-plan proof. */
  dml_service_error missing={0};
  dml_service_code code=source_identity(p,e);bool absent=code==DML_SERVICE_NOT_FOUND;
  if (absent) {if(e)missing=*e;code=DML_SERVICE_OK;dml_service_error_clear(e);}
  if (!code) code=prepare_storage(p,e);
  if (!code&&absent) {
    if (!p->saved_found||!p->saved_complete) {if(e)*e=missing;return DML_SERVICE_NOT_FOUND;}
    if (p->owned_repository) (void)dml_repo_close(&p->repository,NULL);
    p->repository=NULL;p->owned_repository=false;p->from_plan=true;
  }
  if (!code && p->from_plan) return DML_SERVICE_OK;
  if (!code && count && !p->repository && yyjson_is_null(yyjson_obj_get(intent_root(p),"local")) && p->saved_found && p->saved_complete) {
    p->from_plan=true; dml_service_error_clear(e); return DML_SERVICE_OK;
  }
  if (!code && count) code=source(p,e);
  if (code==DML_SERVICE_NOT_FOUND && p->saved_found && p->saved_complete) {
    if (p->owned_repository) (void)dml_repo_close(&p->repository,NULL);
    p->repository=NULL; p->owned_repository=false; p->from_plan=true;
    dml_service_error_clear(e); return DML_SERVICE_OK;
  }
  if (!code && count) {
    dml_txn *txn=NULL; dml_error cause={0};
    code=native(dml_txn_begin(p->repository,DML_TXN_READ,&txn,&cause),&cause,e);
    if (!code) code=dml_cas_source_validate(txn,ids,count,p->parent,e);
    dml_txn_abort(&txn);
    if ((code==DML_SERVICE_INTEGRITY_ERROR||code==DML_SERVICE_NOT_FOUND)&&p->saved_found&&p->saved_complete) {
      if (p->owned_repository) (void)dml_repo_close(&p->repository,NULL);
      p->repository=NULL; p->owned_repository=false; p->from_plan=true;
      dml_service_error_clear(e); return DML_SERVICE_OK;
    }
  }
  if (!code && count) code=ancestry(p,e);
  return code;
}
bool dml_cas_publication_has_source(const dml_cas_publication *p) {
  return p && p->repository;
}
dml_service_code dml_cas_publication_prepare(dml_cas_publication *p,dml_cas_fetch_fn fetch,void *context,dml_service_error *e) {
  if (alias(p,e,sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!p || p->busy || p->info.terminal || p->info.prepared || !fetch) return fail(e,DML_SERVICE_INVALID_ARGUMENT,"active unprepared publication and fetch required");
  p->busy=true; dml_service_code code=DML_SERVICE_OK;
  if (p->info.historical) { p->info.prepared=true; p->busy=false; dml_service_error_clear(e); return DML_SERVICE_OK; }
  dml_fs_handle directory; dml_fs_init(&directory); code=dml_fs_open(p->directory,false,&directory,e); dml_fs_close(&directory);
  yyjson_val *roots=yyjson_obj_get(intent_root(p),"roots"); size_t count=yyjson_arr_size(roots); dml_object_id ids[DML_REF_BATCH_MAX];
  for (size_t i=0;i<count;i++) (void)decode(yyjson_arr_get(roots,i),ids[i].bytes,16);
  if (!code) code=dml_cas_publication_preflight(p,e);
  p->fetch=fetch; p->fetch_context=context;
  if (!code) code=dml_cas_catalog_open(&p->catalog,p->snapshot,p->repository?p->repository->path:NULL,p->cache,p->parent,e);
  if (!code) code=dml_graph_flush(&p->plan,e);
  if (!code) code=dml_cas_catalog_load(&p->catalog,fetch,context,e);
  if (!code) code=add_saved_indexes(p,e);
  if (!code) code=dml_graph_flush(&p->plan,e);
  if (!code && p->from_plan && count) code=recover_source(p,ids,count,e);
  char *packs=!code?dml_cas_private_join(p->directory,"packs"):NULL;
  if (!code && !packs) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"packs path allocation failed");
  if (!code && pub_mkdir(packs) && errno!=EEXIST) code=io(e,"creating packs directory failed");
  if (!code) { dml_fs_init(&directory); code=dml_fs_open(packs,false,&directory,e); dml_fs_close(&directory); }
  char *delta=!code?dml_cas_private_join(p->plan.directory,"delta.dmlf"):NULL;
  if (!code && !delta) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"delta path allocation failed");
  if (!code && count) code=dml_cas_catalog_source_frames(&p->catalog,p->repository,ids,count,delta,e);
  if (!code && count) code=split(p,delta,e);
  dml_cas_private_remove(delta,false,&code,e); free(delta); free(packs);
  if (!code) code=candidate(p,p->now,&p->candidate,e);
  if (!code) code=save_plan(p,e);
  if (!code) code=dml_graph_flush(&p->plan,e);
  if (!code) p->info.prepared=true;
  else {
    p->info.terminal=true;
    (void)dml_cas_catalog_close(&p->catalog,e);
  }
  p->busy=false; if (!code) dml_service_error_clear(e); return code;
}
size_t dml_cas_publication_pack_count(const dml_cas_publication *p) { return p&&p->info.prepared&&!p->info.historical?p->count:0; }
dml_service_code dml_cas_publication_pack(const dml_cas_publication *p,size_t index,dml_cas_pack_info *out,dml_buffer *path,dml_service_error *e) {
  if (alias(p,out,sizeof(*out))||alias(p,path,sizeof(*path))||alias(p,e,sizeof(*e))||overlap(out,sizeof(*out),path,sizeof(*path))||
      overlap(out,sizeof(*out),e,sizeof(*e))||overlap(path,sizeof(*path),e,sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!p || !out || !path || !zero(out,sizeof(*out)) || path->data || path->len) return fail(e,DML_SERVICE_INVALID_ARGUMENT,"zero pack and empty path outputs required");
  if (!p->info.prepared) return stale(e,"publication not prepared");
  if (index>=dml_cas_publication_pack_count(p)) return fail(e,DML_SERVICE_INVALID_BOUNDS,"pack position outside plan");
  uint8_t key[33]={0}; size_t len=0; planned_pack row={0}; dml_service_code code=DML_SERVICE_OK;
  for (size_t i=0;!code&&i<=index;i++) { bool found=false; code=dml_graph_scan((dml_commit_graph *)&p->plan,'p',key,&len,sizeof(key),&row,sizeof(row),&found,e); if (!code&&!found) code=fail(e,DML_SERVICE_INTEGRITY_ERROR,"planned pack row disappeared"); }
  char *name=!code?pack_path(p,&row.pack):NULL;
  if (!code && !name) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"planned path allocation failed");
  if (!code) code=dml_graph_flush((dml_commit_graph *)&p->plan,e);
  if (!code) { *out=row.pack; path->data=(uint8_t *)name; path->len=strlen(name); name=NULL; dml_service_error_clear(e); }
  free(name); return code;
}
dml_service_code dml_cas_publication_stage(dml_cas_publication *p,const dml_cas_pack_info *pack,const char *path,
    dml_cas_available_fn available,dml_cas_attempt_fn attempt,dml_cas_put_fn put,void *context,dml_service_error *e) {
  if (alias(p,e,sizeof(*e))||overlap(pack,pack?sizeof(*pack):0,e,sizeof(*e))||overlap(path,path?strlen(path)+1:0,e,sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!p || p->busy || !p->info.prepared || p->info.terminal || p->info.historical || !pack || !path || !available || !attempt || !put)
    return fail(e,DML_SERVICE_INVALID_ARGUMENT,"prepared plan, exact pack/path and stage callbacks required");
  p->busy=true; uint8_t key[33]={'p'}; memcpy(key+1,pack->sha256,32); planned_pack row={0}; bool found=false;
  dml_service_code code=dml_graph_get(&p->plan,key,sizeof(key),&row,sizeof(row),&found,e);
  char *expected=!code&&found?pack_path(p,&row.pack):NULL;
  if (!code && (!found || !expected || strcmp(path,expected) || memcmp(pack->sha256,row.pack.sha256,32) || memcmp(pack->index_sha256,row.pack.index_sha256,32) || pack->size!=row.pack.size || pack->index_offset!=row.pack.index_offset || pack->records!=row.pack.records || pack->chunks!=row.pack.chunks))
    code=fail(e,DML_SERVICE_INTEGRITY_ERROR,"stage pack/path is not native planned pair");
  if (!code) code=dml_cas_pack_validate(path,pack,p->parent,e);
  if (!code) code=dml_graph_flush(&p->plan,e);
  if (!code) code=dml_graph_flush(&p->catalog.graph,e);
  if (!code && !row.staged && row.resumed) {
    bool present=false; code=available(context,pack,1,&present,e);
    if (!code&&present) { row.staged=true; code=dml_graph_put(&p->plan,key,sizeof(key),&row,sizeof(row),e); }
    if (!code) code=dml_graph_flush(&p->plan,e);
  }
  if (!code && !row.staged) code=attempt(context,e);
  bool created=false;
  if (!code && !row.staged) { p->info.attempted=true; code=put(context,pack,path,&created,e); if (code) p->info.unknown=true; }
  if (!code && !row.staged && !created) { bool present=false; code=available(context,pack,1,&present,e); if (!code&&!present) code=fail(e,DML_SERVICE_INTEGRITY_ERROR,"conditional existing pack absent or damaged"); }
  if (!code && !row.staged) { row.staged=true; code=dml_graph_put(&p->plan,key,sizeof(key),&row,sizeof(row),e); }
  if (!code) code=dml_graph_flush(&p->plan,e);
  free(expected); p->busy=false; if (code) p->info.terminal=true; else dml_service_error_clear(e); return code;
}
dml_service_code dml_cas_publication_publish(dml_cas_publication *p,dml_cas_attempt_fn attempt,dml_cas_metadata_fn metadata_cas,
    void *context,uint64_t now,dml_service_error *e) {
  if (alias(p,e,sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!p || p->busy || !p->info.prepared || p->info.terminal || !attempt || !metadata_cas) return fail(e,DML_SERVICE_INVALID_ARGUMENT,"prepared one-shot plan and publication callbacks required");
  p->busy=true; dml_service_code code=DML_SERVICE_OK;
  if (p->info.historical) p->info.published=true;
  else {
    uint8_t key[33]={0}; size_t len=0;
    while (!code) {
      planned_pack row={0}; bool found=false; code=dml_graph_scan(&p->plan,'p',key,&len,sizeof(key),&row,sizeof(row),&found,e);
      if (code||!found) break;
      if (!row.staged) code=stale(e,"planned pack has not been staged/verified");
    }
    dml_buffer bytes={0}; if (!code) code=candidate(p,now,&bytes,e);
    if (!code) code=dml_graph_flush(&p->plan,e);
    if (!code) code=dml_graph_flush(&p->catalog.graph,e);
    if (!code) code=attempt(context,e);
    if (!code) {
      bool published=false; p->info.attempted=true; code=metadata_cas(context,span(&p->etag),span(&bytes),&published,e);
      if (code) p->info.unknown=true;
      else if (!published) code=fail(e,DML_SERVICE_CONFLICT,"original ETag publication lost");
      else p->info.published=true;
    }
    dml_buffer_free(&bytes);
  }
  p->busy=false; p->info.terminal=true; if (!code) dml_service_error_clear(e); return code;
}
dml_service_code dml_cas_publication_continue_prepare(dml_cas_publication *p,dml_service_error *e) {
  if (!p || p->busy || p->info.prepared || p->info.attempted || !p->from_plan)
    return fail(e,DML_SERVICE_INVALID_ARGUMENT,"only unfinished source-plan reads may continue");
  dml_service_code code=DML_SERVICE_OK; bool imported_owned=p->owned_repository;
  if (p->owned_repository&&p->repository) {
    dml_error cause={0}; code=native(dml_repo_close(&p->repository,&cause),&cause,e);
  }
  p->owned_repository=false;
  if (p->imported_path) {
    if (imported_owned) dml_cas_private_clean(p->imported_path,&code,e);
    free(p->imported_path); p->imported_path=NULL;
  }
  int cleanup=dml_cas_catalog_close(&p->catalog,e);
  if (!code&&cleanup) code=dml_service_fail(e,DML_SERVICE_RESOURCE_ERROR,DML_STORAGE_ERROR,cleanup,"cas.publication","read continuation cleanup failed");
  if (!code) { p->info.terminal=false; dml_service_error_clear(e); }
  return code;
}
dml_service_code dml_cas_publication_pack_resumed(dml_cas_publication *p,
    const dml_cas_pack_info *pack,bool *out,dml_service_error *e) {
  uint8_t key[33]={'p'}; memcpy(key+1,pack->sha256,32); planned_pack row={0}; bool found=false;
  dml_service_code code=dml_graph_get(&p->plan,key,sizeof(key),&row,sizeof(row),&found,e);
  if (!code&&!found) code=fail(e,DML_SERVICE_INTEGRITY_ERROR,"pack is not a planned member");
  if (!code) code=dml_graph_flush(&p->plan,e);
  if (!code) *out=row.resumed;
  return code;
}
dml_service_code dml_cas_publication_inspect(const dml_cas_publication *p,dml_cas_publication_info *out,dml_service_error *e) {
  if (alias(p,out,sizeof(*out))||alias(p,e,sizeof(*e))||overlap(out,sizeof(*out),e,sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!p || p->busy || !out || !zero(out,sizeof(*out))) return fail(e,DML_SERVICE_INVALID_ARGUMENT,"inactive plan and zero info required");
  *out=p->info; dml_service_error_clear(e); return DML_SERVICE_OK;
}
