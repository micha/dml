#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64
#include "sync_packed_internal.h"
#include "cas_internal.h"
#include "cas_pack_internal.h"
#include "repo_storage.h"
#include "fs_identity.h"
#include "service_internal.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef DML_DRIVER_TEST_ALLOCATOR
extern void *dml_driver_test_malloc(size_t);
#define malloc dml_driver_test_malloc
static void *packed_calloc(size_t count,size_t size) {
  if (size&&count>SIZE_MAX/size) return NULL;
  size_t n=count*size; void *p=malloc(n); if (p) memset(p,0,n); return p;
}
#define calloc packed_calloc
#endif
#ifdef _WIN32
#include <direct.h>
#define packed_mkdir(p) _mkdir(p)
#else
#include <sys/stat.h>
#define packed_mkdir(p) mkdir(p,0700)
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
typedef enum { NEGOTIATE,LOOKUP,SNAPSHOT,SELECT,INDEXES,PLANNING,STAGING,
  RESUME_PROBE,VERIFY_EXISTING,FETCHING,PUBLISHING,RECHECK,CLOSING,READY,PAUSED,DONE } phase;
struct dml_packed_sync {
  dml_sync_options options;
  dml_buffer intent,target,destination,selection,result,etag;
  char *directory,*state_directory,*parent,*cache,*cache_repository,*path,*frames;
  dml_operation_handle *operation;
  dml_sync_outcome *outcome;
  dml_cas_snapshot *snapshot;
  dml_cas_publication *publication;
  dml_repo *receiver;
  dml_cas_catalog catalog;
  dml_commit_graph scratch;
  dml_cas_pack_info pack;
  size_t index,stage;
  uint64_t transferred,sequence;
  phase phase;
  dml_sync_action action;
  dml_service_code failure;
  bool pending,push,historical,attempted,stage_attempted,publication_ack;
  bool closed,finished,paused,need_body,local_attempted,stage_probed;
};
static dml_service_code fail(dml_service_error *e,dml_service_code code,const char *s) {
  return dml_service_fail(e,code,code==DML_SERVICE_RESOURCE_ERROR?DML_OUT_OF_MEMORY:
      code==DML_SERVICE_INTEGRITY_ERROR?DML_INTEGRITY_ERROR:DML_OK,0,"sync.packed",s);
}
static dml_service_code io(dml_service_error *e,const char *s) {
  return dml_service_fail(e,DML_SERVICE_RESOURCE_ERROR,DML_STORAGE_ERROR,errno,"sync.packed",s);
}
static dml_service_code stale(dml_service_error *e,const char *s) {
  return dml_service_fail(e,DML_SERVICE_CORE_ERROR,DML_INVALID_STATE,0,"sync.packed",s);
}
static dml_bytes span(const dml_buffer *b) { return (dml_bytes){b->data,b->len}; }
static bool same(dml_bytes a,dml_bytes b) { return a.len==b.len&&(!a.len||!memcmp(a.data,b.data,a.len)); }
static bool overlap(const void *a,size_t an,const void *b,size_t bn) {
  if (!a || !b || !an || !bn) return false;
  uintptr_t x=(uintptr_t)a,y=(uintptr_t)b; return x<=y?y-x<an:x-y<bn;
}
static bool zero(const void *p,size_t n) { const uint8_t *b=p; for (size_t i=0;i<n;i++) if (b[i]) return false; return true; }
static bool alias(const dml_packed_sync *h,const void *out,size_t n) {
  if (overlap(h,h?sizeof(*h):0,out,n)) return true;
  if (!h) return false;
  const dml_buffer *buffers[]={&h->intent,&h->target,&h->destination,&h->selection,&h->result,&h->etag};
  for (size_t i=0;i<6;i++) if (overlap(buffers[i]->data,buffers[i]->len,out,n)) return true;
  const char *paths[]={h->directory,h->state_directory,h->parent,h->cache,h->cache_repository,h->path,h->frames};
  for (size_t i=0;i<7;i++) if (overlap(paths[i],paths[i]?strlen(paths[i])+1:0,out,n)) return true;
  return false;
}
static char *copy_string(const char *s) { if (!s) return NULL; char *p=malloc(strlen(s)+1); if (p) strcpy(p,s); return p; }
static dml_service_code copy(dml_bytes b,dml_buffer *out,dml_service_error *e) {
  dml_buffer result={0};
  if (b.len) { result.data=malloc(b.len); if (!result.data) return fail(e,DML_SERVICE_RESOURCE_ERROR,"copy allocation failed"); memcpy(result.data,b.data,b.len); result.len=b.len; }
  *out=result; return DML_SERVICE_OK;
}
static yyjson_doc *parse(dml_bytes b) { return yyjson_read_opts((char *)b.data,b.len,YYJSON_READ_NUMBER_AS_RAW,NULL,NULL); }
static bool equals(yyjson_val *v,const char *s) { return yyjson_is_str(v)&&yyjson_get_len(v)==strlen(s)&&!memcmp(yyjson_get_str(v),s,strlen(s)); }
static bool decode(yyjson_val *v,uint8_t *out,size_t n) {
  if (!yyjson_is_str(v)||yyjson_get_len(v)!=n*2) return false;
  const char *s=yyjson_get_str(v);
  for (size_t i=0;i<n;i++) { unsigned a=s[i*2],b=s[i*2+1]; if (!((a>='0'&&a<='9')||(a>='a'&&a<='f'))||!((b>='0'&&b<='9')||(b>='a'&&b<='f'))) return false; out[i]=(uint8_t)((a<='9'?a-'0':a-'a'+10)*16+(b<='9'?b-'0':b-'a'+10)); }
  return true;
}
static dml_service_code check_operation(dml_packed_sync *h,dml_service_error *e) {
  dml_operation_info info={0}; return h->operation?dml_operation_inspect(h->operation,&info,e):DML_SERVICE_OK;
}
static char *tail_path(dml_packed_sync *h,const uint8_t digest[32]) {
  char *base=dml_cas_private_object_path(h->scratch.directory,digest);
  if (!base) return NULL;
  size_t n=strlen(base); char *p=malloc(n+5); if (p) { memcpy(p,base,n); memcpy(p+n,".idx",5); } free(base); return p;
}
static char *body_path(dml_packed_sync *h,const uint8_t digest[32]) {
  char *base=dml_cas_private_object_path(h->scratch.directory,digest);
  if (!base) return NULL;
  size_t n=strlen(base); char *path=malloc(n+6);
  if (path) { memcpy(path,base,n); memcpy(path+n,".body",6); }
  free(base); return path;
}
static char *download_path(dml_packed_sync *h,const uint8_t digest[32]) {
  if (h->push) return body_path(h,digest);
  char *directory=dml_cas_private_join(h->directory,"downloads");
  char *path=directory?dml_cas_private_object_path(directory,digest):NULL; free(directory); return path;
}
static dml_service_code set_path(dml_packed_sync *h,char *path,dml_service_error *e) {
  if (!path) return fail(e,DML_SERVICE_RESOURCE_ERROR,"action path allocation failed");
  free(h->path); h->path=path; return DML_SERVICE_OK;
}
static dml_service_code copy_file(const char *source,const char *destination,uint64_t size,dml_service_error *e) {
  FILE *in=fopen(source,"rb"),*out=NULL; dml_service_code code=in?DML_SERVICE_OK:io(e,"opening verified local bytes failed");
  bool owned=false; uint8_t bytes[65536];
  if (!code) { out=fopen(destination,"wbx"); if (!out) code=io(e,"creating native local copy failed"); else owned=true; }
  while (!code && size) {
    size_t n=size>sizeof(bytes)?sizeof(bytes):(size_t)size;
    if (fread(bytes,1,n,in)!=n) code=io(e,"reading native local copy failed");
    if (!code && fwrite(bytes,1,n,out)!=n) code=io(e,"writing native local copy failed");
    size-=n;
  }
  if (!code && fgetc(in)!=EOF) code=fail(e,DML_SERVICE_INTEGRITY_ERROR,"verified local source has trailing bytes");
  if (in && fclose(in)&&!code) code=io(e,"closing local source failed");
  if (out && fclose(out)&&!code) code=io(e,"closing local destination failed");
  if (code&&owned) dml_cas_private_remove(destination,false,&code,e);
  return code;
}
/* Synchronous native services read only already-verified driver files. Missing
 * bodies request one typed action; no host planner, callback transaction or IO
 * retry is hidden behind this continuation. The private CANCELLED + need_body
 * pair suspends planning; NOT_FOUND is reserved for actual transport absence. */
static dml_service_code local_fetch(void *context,const uint8_t digest[32],uint64_t size,bool ranged,
    uint64_t start,uint64_t end,const char *destination,dml_service_error *e) {
  dml_packed_sync *h=context;
  if (ranged) {
    char *path=tail_path(h,digest);
    dml_service_code code=path?copy_file(path,destination,end-start+1,e):fail(e,DML_SERVICE_RESOURCE_ERROR,"tail path allocation failed");
    free(path); return code;
  }
  dml_cas_pack_info pack={0}; bool found=false;
  for (size_t i=0;i<dml_cas_snapshot_pack_count(h->snapshot);i++) {
    dml_cas_pack_info row={0}; dml_service_code code=dml_cas_snapshot_pack(h->snapshot,i,&row,e); if (code) return code;
    if (!memcmp(row.sha256,digest,32)) { pack=row; found=true; break; }
  }
  if (!found || pack.size!=size) return fail(e,DML_SERVICE_INTEGRITY_ERROR,"requested body is not catalogued");
  char *path=download_path(h,digest); if (!path) return fail(e,DML_SERVICE_RESOURCE_ERROR,"download path allocation failed");
  FILE *present=fopen(path,"rb");
  if (!present && errno==ENOENT) { h->pack=pack; h->need_body=true; free(path); return DML_SERVICE_CANCELLED; }
  dml_service_code code=present?DML_SERVICE_OK:io(e,"opening saved download failed");
  if (present && fclose(present)) code=io(e,"closing saved download failed");
  dml_cas_pack_info complete={0};
  if (!code) code=dml_cas_pack_complete_descriptor(path,&pack,&complete,e);
  if (!code) code=dml_cas_pack_validate(path,&complete,h->parent,e);
  if (!code) code=copy_file(path,destination,size,e);
  free(path); return code;
}
void dml_packed_sync_destroy(dml_packed_sync *h) {
  if (!h) return;
  dml_cas_publication_close(h->publication); (void)dml_cas_catalog_close(&h->catalog,NULL);
  if (h->receiver) (void)dml_repo_close(&h->receiver,NULL);
  for (size_t i=0;h->snapshot&&i<dml_cas_snapshot_pack_count(h->snapshot);i++) {
    dml_cas_pack_info pack={0}; if (!dml_cas_snapshot_pack(h->snapshot,i,&pack,NULL)) {
      char *path=tail_path(h,pack.sha256); dml_service_code code=DML_SERVICE_OK; dml_cas_private_remove(path,false,&code,NULL); free(path);
      path=body_path(h,pack.sha256); dml_cas_private_remove(path,false,&code,NULL); free(path);
    }
  }
  dml_service_code code=DML_SERVICE_OK; dml_cas_private_remove(h->frames,false,&code,NULL);
  (void)dml_graph_close(&h->scratch,NULL);
  dml_cas_snapshot_close(h->snapshot); dml_operation_destroy(h->operation); dml_sync_outcome_destroy(h->outcome);
  dml_buffer_free(&h->intent); dml_buffer_free(&h->target); dml_buffer_free(&h->destination);
  dml_buffer_free(&h->selection); dml_buffer_free(&h->result); dml_buffer_free(&h->etag);
  free(h->directory); free(h->state_directory); free(h->parent); free(h->cache); free(h->cache_repository); free(h->path); free(h->frames); free(h);
}
dml_service_code dml_packed_sync_create(const dml_sync_options *o,dml_packed_sync **out,dml_service_error *e) {
  if (!o || !out || *out || !o->directory || !*o->directory || o->protocol!=DML_ENDPOINT_CAS_STORE || o->transfer_only || o->manifest_path ||
      o->probe_max>DML_ENDPOINT_BATCH_MAX || (o->select_only?(o->intent.len||!o->selection.len||!o->target.len||o->lookup_only||o->state_directory):(!o->intent.len||o->selection.len||o->target.len)))
    return fail(e,DML_SERVICE_INVALID_ARGUMENT,"invalid packed driver options");
  if (o->import_map_size && o->import_map_size<1048576)
    return fail(e,DML_SERVICE_INVALID_BOUNDS,"packed import map must be at least 1 MiB");
  const char *paths[]={o->directory,o->state_directory,o->scratch_parent,o->pack_cache};
  for (size_t i=0;i<4;i++) {
    if (paths[i]&&(!*paths[i]||strlen(paths[i])>32768)) return fail(e,DML_SERVICE_INVALID_BOUNDS,"packed driver path bound");
    if (paths[i]&&(overlap(paths[i],strlen(paths[i])+1,out,sizeof(*out))||overlap(paths[i],strlen(paths[i])+1,e,sizeof(*e)))) return DML_SERVICE_INVALID_ARGUMENT;
  }
  dml_packed_sync *h=calloc(1,sizeof(*h)); if (!h) return fail(e,DML_SERVICE_RESOURCE_ERROR,"packed driver allocation failed");
  h->options=*o; h->options.import_map_size=o->import_map_size?o->import_map_size:(64u<<20);
  h->directory=copy_string(o->directory); h->state_directory=copy_string(o->state_directory); h->parent=copy_string(o->scratch_parent); h->cache=copy_string(o->pack_cache);
  dml_service_code code=!h->directory||(o->state_directory&&!h->state_directory)||(o->scratch_parent&&!h->parent)||(o->pack_cache&&!h->cache)?fail(e,DML_SERVICE_RESOURCE_ERROR,"driver path allocation failed"):DML_SERVICE_OK;
  if (!code) code=copy(o->destination_identity,&h->destination,e);
  yyjson_doc *doc=NULL;
  if (!code && !o->select_only) code=dml_operation_canonicalize(DML_OPERATION_INTENT,o->intent,true,&h->intent,e);
  if (!code && !o->select_only) { doc=parse(span(&h->intent)); if (!doc) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"intent allocation failed"); }
  if (!code && doc) {
    yyjson_val *root=yyjson_doc_get_root(doc); h->push=equals(yyjson_obj_get(root,"action"),"push");
    if (!yyjson_is_null(yyjson_obj_get(root,"stream_sha256"))||!yyjson_is_null(yyjson_obj_get(root,"manifest_sha256"))||yyjson_arr_size(yyjson_obj_get(root,"pointers"))) code=fail(e,DML_SERVICE_UNSUPPORTED_PROFILE,"packed driver rejects repository payload mode");
    yyjson_val *target=yyjson_obj_get(root,"target"); size_t n=0; char *bytes=yyjson_val_write(target,0,&n);
    if (!code && !bytes) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"target allocation failed");
    if (!code) code=copy((dml_bytes){(uint8_t *)bytes,n},&h->target,e);
    free(bytes);
    yyjson_val *local=yyjson_obj_get(root,"local"),*identity=yyjson_obj_get(local,"repository_identity");
    if (!code && !h->push && !same(span(&h->destination),(dml_bytes){(const uint8_t *)yyjson_get_str(identity),yyjson_get_len(identity)})) code=fail(e,DML_SERVICE_CONFLICT,"receiving identity differs from captured repository");
    if (!code && h->push && h->destination.len) code=fail(e,DML_SERVICE_INVALID_ARGUMENT,"push has no receiving identity");
    const char *repository=o->repository?o->repository->path:yyjson_get_str(yyjson_obj_get(local,"repository"));
    h->cache_repository=copy_string(repository);
    if (!code && repository&&!h->cache_repository) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"cache repository path allocation failed");
  }
  yyjson_doc_free(doc);
  if (!code && o->select_only) code=dml_endpoint_validate_request(DML_ENDPOINT_SSH,o->selection,e);
  if (!code && o->select_only) { doc=parse(o->selection); if (!doc) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"selection allocation failed"); else if (!equals(yyjson_obj_get(yyjson_doc_get_root(doc),"op"),"select_batch")) code=fail(e,DML_SERVICE_INVALID_ARGUMENT,"select_batch required"); yyjson_doc_free(doc); }
  if (!code && o->select_only) code=copy(o->selection,&h->selection,e);
  if (!code && o->select_only) code=copy(o->target,&h->target,e);
  dml_cas_snapshot *checked=NULL;
  if (!code) code=dml_cas_snapshot_open((dml_bytes){0},(dml_bytes){0},span(&h->target),&checked,e);
  dml_cas_snapshot_close(checked);
  if (!code && o->lookup_only && !h->push) code=fail(e,DML_SERVICE_INVALID_ARGUMENT,"lookup requires a push intent");
  if (!code && h->state_directory) code=dml_operation_load(h->state_directory,&h->operation,e);
  if (!code && h->operation) {
    dml_buffer saved={0}; code=dml_operation_intent_copy(h->operation,&saved,e);
    if (!code && !same(span(&saved),span(&h->intent))) code=fail(e,DML_SERVICE_CONFLICT,"saved and driver intents differ");
    dml_buffer_free(&saved);
  }
  if (!code&&h->operation) {
    yyjson_doc *saved=parse(span(&h->intent));
    if (!saved) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"saved source identity allocation failed");
    else if (yyjson_is_null(yyjson_obj_get(yyjson_doc_get_root(saved),"local"))) { free(h->cache_repository); h->cache_repository=NULL; }
    yyjson_doc_free(saved);
  }
  if (!code) code=dml_sync_outcome_create(&h->outcome,e);
  if (!code) code=dml_graph_open_at(&h->scratch,h->parent,".dml-packed-sync-",e);
  if (!code) code=dml_graph_flush(&h->scratch,e);
  if (code) dml_packed_sync_destroy(h); else { h->phase=NEGOTIATE; *out=h; dml_service_error_clear(e); }
  return code;
}
static dml_service_code emit(dml_packed_sync *h,dml_sync_action_kind kind,dml_service_error *e) {
  dml_service_code code=dml_graph_flush(&h->scratch,e);
  if (!code && h->catalog.graph.env) code=dml_graph_flush(&h->catalog.graph,e);
  if (code) return code;
  memset(&h->action,0,sizeof(h->action)); h->action.kind=kind; h->action.sequence=++h->sequence;
  h->action.intent=span(&h->intent); h->action.etag=span(&h->etag); h->action.path=h->path; h->action.push=h->push;
  h->action.selection=kind==DML_SYNC_ACTION_LOCAL_READY||kind==DML_SYNC_ACTION_DONE?span(&h->result):span(&h->selection);
  h->action.attempted=h->attempted; h->action.failure=h->failure;
  dml_sync_outcome_info info={0}; code=dml_sync_outcome_inspect(h->outcome,&info,e);
  h->action.outcome=info.outcome;
  if (h->finished && info.outcome==DML_SYNC_ACKNOWLEDGED && !h->historical && !h->publication_ack)
    h->action.outcome=h->attempted?DML_SYNC_REJECTED:DML_SYNC_NOT_ATTEMPTED;
  h->action.acknowledged=h->finished&&(h->historical||(h->publication_ack&&info.outcome==DML_SYNC_ACKNOWLEDGED));
  if (!code) h->pending=true;
  return code;
}
static dml_service_code selection(dml_packed_sync *h,dml_service_error *e) {
  dml_buffer bytes={0}; dml_service_code code=dml_cas_snapshot_metadata(h->snapshot,&bytes,e);
  yyjson_doc *metadata=!code?parse(span(&bytes)):NULL,*request=!code?parse(span(&h->selection)):NULL;
  yyjson_mut_doc *doc=!code?yyjson_mut_doc_new(NULL):NULL;
  yyjson_mut_val *root=doc?yyjson_mut_obj(doc):NULL,*roots=doc?yyjson_mut_arr(doc):NULL,*pointers=doc?yyjson_mut_arr(doc):NULL;
  if (!code && (!metadata||!request||!root||!roots||!pointers)) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"selection allocation failed");
  dml_object_id ids[DML_REF_BATCH_MAX]; size_t count=0;
  yyjson_val *rows=request?yyjson_obj_get(yyjson_doc_get_root(request),"updates"):NULL,*row; size_t i,n;
  yyjson_arr_foreach(rows,i,n,row) {
    if (code) break;
    yyjson_val *map=yyjson_obj_get(yyjson_doc_get_root(metadata),equals(yyjson_obj_get(row,"kind"),"tag")?"tags":"heads");
    yyjson_val *id=yyjson_obj_get(map,yyjson_get_str(yyjson_obj_get(row,"name")));
    if (!id) { code=fail(e,DML_SERVICE_NOT_FOUND,"selected packed ref absent"); break; }
    if (!yyjson_equals(id,yyjson_obj_get(row,"target"))) { code=fail(e,DML_SERVICE_CONFLICT,"selected ref differs from fixed target"); break; }
    dml_object_id value={0}; (void)decode(id,value.bytes,16); bool duplicate=false;
    for (size_t j=0;j<count;j++) duplicate|=!memcmp(ids[j].bytes,value.bytes,16);
    if (!duplicate) ids[count++]=value;
  }
  for (size_t i=1;i<count;i++) { dml_object_id id=ids[i]; size_t j=i; while (j&&memcmp(ids[j-1].bytes,id.bytes,16)>0) { ids[j]=ids[j-1]; j--; } ids[j]=id; }
  for (size_t i=0;!code&&i<count;i++) {
    const char *digits="0123456789abcdef"; char id[33]; for (size_t j=0;j<16;j++) { id[j*2]=digits[ids[i].bytes[j]>>4]; id[j*2+1]=digits[ids[i].bytes[j]&15]; } id[32]=0;
    if (!yyjson_mut_arr_add_strcpy(doc,roots,id)) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"selection root allocation failed");
  }
  if (!code && (!yyjson_mut_obj_add_null(doc,root,"manifest_sha256")||!yyjson_mut_obj_add_null(doc,root,"stream_sha256")||!yyjson_mut_obj_add_val(doc,root,"roots",roots)||!yyjson_mut_obj_add_val(doc,root,"pointers",pointers))) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"selection result allocation failed");
  size_t length=0; char *out=!code?yyjson_mut_val_write(root,0,&length):NULL;
  if (!code && !out) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"selection encoding failed");
  if (!code) { dml_structured_options options={DML_OPERATION_MAX_SIZE,DML_OPERATION_MAX_SIZE,false}; code=dml_structured_canonicalize((dml_bytes){(uint8_t *)out,length},&options,&h->result,e); }
  free(out); yyjson_doc_free(metadata); yyjson_doc_free(request); yyjson_mut_doc_free(doc); dml_buffer_free(&bytes); return code;
}
/* Remote history is source-independent. Only a subsequent local tracking
 * writer needs this captured attachment, checked after durable remote ACK. */
static dml_service_code integration_source(dml_packed_sync *h,dml_service_error *e) {
  yyjson_doc *doc=parse(span(&h->intent));
  if (!doc) return fail(e,DML_SERVICE_RESOURCE_ERROR,"local integration guard allocation failed");
  yyjson_val *local=yyjson_obj_get(yyjson_doc_get_root(doc),"local");
  dml_service_code code=DML_SERVICE_OK;
  if (!yyjson_is_null(local)&&!yyjson_is_null(yyjson_obj_get(local,"definition"))) {
    dml_fs_handle source;dml_fs_init(&source);
    code=dml_fs_open(yyjson_get_str(yyjson_obj_get(local,"repository")),true,&source,e);
    if (!code&&strcmp(source.identity,yyjson_get_str(yyjson_obj_get(local,"repository_identity"))))
      code=fail(e,DML_SERVICE_CONFLICT,"post-ACK source identity differs");
    dml_service_error cleanup={0};dml_service_code closed=dml_fs_close_checked(&source,&cleanup);
    if (closed) {
      if (!code) {code=closed;if(e)*e=cleanup;}
      else if (e&&!e->cleanup_native_code) {e->cleanup_native_code=cleanup.native_code;snprintf(e->cleanup_detail,sizeof(e->cleanup_detail),"%s",cleanup.detail);}
    }
  }
  yyjson_doc_free(doc);return code;
}
static dml_service_code save_fetch_plan(dml_packed_sync *h,dml_service_error *e) {
  dml_buffer metadata={0}; dml_service_code code=dml_cas_snapshot_metadata(h->snapshot,&metadata,e);
  if (!code) code=dml_cas_plan_save(h->directory,span(&h->intent),(dml_bytes){metadata.data,metadata.len},false,&h->scratch,'d',e);
  dml_buffer_free(&metadata); return code;
}
static dml_service_code advance(dml_packed_sync *h,dml_service_error *e) {
  while (!h->pending) {
    dml_service_code code=DML_SERVICE_OK;
    switch (h->phase) {
      case NEGOTIATE: return emit(h,DML_SYNC_ACTION_NEGOTIATE,e);
      case LOOKUP: return emit(h,DML_SYNC_ACTION_LOOKUP,e);
      case SNAPSHOT: return emit(h,DML_SYNC_ACTION_SNAPSHOT,e);
      case SELECT: return emit(h,DML_SYNC_ACTION_SELECT,e);
      case INDEXES: {
        if (h->index==dml_cas_snapshot_pack_count(h->snapshot)) { h->phase=PLANNING; break; }
        memset(&h->pack,0,sizeof(h->pack)); code=dml_cas_snapshot_pack(h->snapshot,h->index,&h->pack,e);
        dml_cas_pack_index *index=NULL; bool hit=false;
        if (!code) code=dml_cas_pack_cache_open(h->cache_repository,h->cache,&h->pack,h->parent,&index,&hit,e);
        if (!code && hit && !h->push) code=dml_cas_catalog_index(&h->catalog,&h->pack,index,e);
        dml_cas_pack_index_close(index);
        if (!code && hit) { h->index++; break; }
        if (!code) code=set_path(h,tail_path(h,h->pack.sha256),e);
        if (!code) code=emit(h,DML_SYNC_ACTION_GET_PACK_INDEX,e);
        if (!code) { h->action.packs=&h->pack; h->action.count=1; h->action.ranged=true; h->action.range_start=h->pack.index_offset; h->action.range_end=h->pack.size-1; }
        return code;
      }
      case PLANNING:
        if (h->push) {
          h->need_body=false;
          code=dml_cas_publication_prepare(h->publication,local_fetch,h,e);
          if (code==DML_SERVICE_CANCELLED&&h->need_body) {
            code=dml_cas_publication_continue_prepare(h->publication,e);
            if (!code) code=set_path(h,body_path(h,h->pack.sha256),e);
            if (!code) code=emit(h,DML_SYNC_ACTION_GET_PACK,e);
            if (!code) { h->action.packs=&h->pack; h->action.count=1; }
            return code;
          }
          if (!code) h->phase=STAGING;
        } else {
          code=dml_cas_catalog_roots(&h->catalog,e);
          if (!code) {
            char *downloads=dml_cas_private_join(h->directory,"downloads");
            if (!downloads) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"download directory path allocation failed");
            else if (packed_mkdir(downloads)&&errno!=EEXIST) code=io(e,"creating download directory failed");
            dml_fs_handle directory; dml_fs_init(&directory);
            if (!code) code=dml_fs_open(downloads,false,&directory,e);
            dml_fs_close(&directory); free(downloads);
          }
          if (!code) code=save_fetch_plan(h,e);
          if (!code) h->phase=FETCHING;
        }
        break;
      case STAGING:
        if (h->stage==dml_cas_publication_pack_count(h->publication)) { h->phase=PUBLISHING; break; }
        {
          dml_buffer path={0}; memset(&h->pack,0,sizeof(h->pack));
          code=dml_cas_publication_pack(h->publication,h->stage,&h->pack,&path,e);
          char *name=!code?malloc(path.len+1):NULL;
          if (!code && !name) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"staging path allocation failed");
          if (!code) { memcpy(name,path.data,path.len); name[path.len]=0; code=set_path(h,name,e); }
          dml_buffer_free(&path);
          if (!code) code=dml_cas_pack_validate(h->path,&h->pack,h->parent,e);
          bool resumed=false;
          if (!code&&!h->stage_probed) code=dml_cas_publication_pack_resumed(h->publication,&h->pack,&resumed,e);
          if (!code&&resumed) { h->phase=RESUME_PROBE; break; }
          if (!code&&h->options.bounded_budget&&h->transferred>=h->options.piece_budget) { h->paused=true; h->phase=CLOSING; break; }
          if (!code) code=emit(h,DML_SYNC_ACTION_STAGE,e);
          if (!code) { h->action.packs=&h->pack; h->action.count=1; }
          return code;
        }
      case RESUME_PROBE:
      case VERIFY_EXISTING:
        code=emit(h,DML_SYNC_ACTION_PROBE,e); if (!code) { h->action.packs=&h->pack; h->action.count=1; } return code;
      case FETCHING: {
        yyjson_doc *doc=parse(span(&h->intent));
        if (!doc) return fail(e,DML_SERVICE_RESOURCE_ERROR,"fetch roots allocation failed");
        yyjson_val *roots=yyjson_obj_get(yyjson_doc_get_root(doc),"roots"); size_t count=yyjson_arr_size(roots); dml_object_id ids[DML_REF_BATCH_MAX];
        for (size_t i=0;i<count;i++) (void)decode(yyjson_arr_get(roots,i),ids[i].bytes,16);
        if (!h->frames) h->frames=dml_cas_private_join(h->scratch.directory,"receive.dmlf");
        if (!h->frames) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"fetch DMLF path allocation failed");
        h->need_body=false;
        if (!code) code=dml_cas_catalog_frames(&h->catalog,h->options.repository,ids,count,false,local_fetch,h,h->frames,e);
        yyjson_doc_free(doc);
        if (code==DML_SERVICE_CANCELLED&&h->need_body) {
          code=DML_SERVICE_OK; dml_service_error_clear(e);
          if (h->options.bounded_budget&&h->transferred>=h->options.piece_budget) { h->paused=true; h->phase=CLOSING; break; }
          /* Declare a missing resumable artifact before exposing IO. Only a
           * complete verified body is installed at this declared saved name. */
          uint8_t key[33]={'d'}; memcpy(key+1,h->pack.sha256,32);
          code=dml_graph_put(&h->scratch,key,sizeof(key),&h->pack,sizeof(h->pack),e);
          if (!code) code=save_fetch_plan(h,e);
          if (!code) code=set_path(h,body_path(h,h->pack.sha256),e);
          if (!code) code=emit(h,DML_SYNC_ACTION_GET_PACK,e);
          if (!code) { h->action.packs=&h->pack; h->action.count=1; }
          return code;
        }
        if (!code && h->receiver) {
          dml_error cause={0}; dml_status status=dml_repo_close(&h->receiver,&cause);
          h->options.repository=NULL;
          if (status) code=dml_service_from_core(e,&cause,"sync.packed.receiver",false);
        }
        if (!code) { code=set_path(h,copy_string(h->frames),e); h->phase=CLOSING; }
        break;
      }
      case PUBLISHING:
        code=emit(h,DML_SYNC_ACTION_PUBLISH,e);
        if (!code) h->action.metadata=dml_cas_publication_candidate_bytes(h->publication);
        return code;
      case RECHECK:
        code=emit(h,DML_SYNC_ACTION_SNAPSHOT,e); if (!code) h->action.recheck=true; return code;
      case CLOSING: return emit(h,DML_SYNC_ACTION_CLOSE,e);
      case READY: return emit(h,DML_SYNC_ACTION_LOCAL_READY,e);
      case PAUSED: return emit(h,DML_SYNC_ACTION_PAUSED,e);
      case DONE: return emit(h,DML_SYNC_ACTION_DONE,e);
    }
    if (code) return code;
  }
  return DML_SERVICE_OK;
}
dml_service_code dml_packed_sync_next(dml_packed_sync *h,dml_sync_action *out,dml_service_error *e) {
  if (alias(h,out,sizeof(*out))||alias(h,e,sizeof(*e))||overlap(out,sizeof(*out),e,sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!h || !out || !zero(out,sizeof(*out))) return fail(e,DML_SERVICE_INVALID_ARGUMENT,"zero action output required");
  dml_service_code code=check_operation(h,e);
  if (!code) code=advance(h,e);
  if (code) { if (!h->failure) h->failure=code; h->phase=CLOSING; h->pending=false; return code; }
  *out=h->action; dml_service_error_clear(e); return DML_SERVICE_OK;
}
static bool event_shape(const dml_sync_event *v) {
  if (v->kind<DML_SYNC_EVENT_COMPLETE||v->kind>DML_SYNC_EVENT_SELECTED||(!v->bytes.data&&v->bytes.len)||(!v->etag.data&&v->etag.len)) return false;
  if (v->kind!=DML_SYNC_EVENT_CAPABILITIES&&v->kind!=DML_SYNC_EVENT_METADATA&&(v->bytes.data||v->bytes.len)) return false;
  if (v->kind!=DML_SYNC_EVENT_METADATA&&(v->etag.data||v->etag.len)) return false;
  if (v->kind!=DML_SYNC_EVENT_AVAILABLE&&(v->available||v->count)) return false;
  if (v->kind!=DML_SYNC_EVENT_NOT_FOUND&&v->kind!=DML_SYNC_EVENT_FAILURE&&v->failure) return false;
  if (v->kind!=DML_SYNC_EVENT_CLOSED&&(v->close_ack||v->eof||v->exit_ok||v->reaped)) return false;
  return v->failure>=DML_SERVICE_OK&&v->failure<=DML_SERVICE_CORE_ERROR;
}
static dml_service_code acknowledged_available(void *ctx,const dml_cas_pack_info *pack,size_t count,bool *flags,dml_service_error *e) {
  (void)ctx; (void)pack; (void)e; for (size_t i=0;i<count;i++) flags[i]=true; return DML_SERVICE_OK;
}
static dml_service_code acknowledged_attempt(void *ctx,dml_service_error *e) { (void)ctx; (void)e; return DML_SERVICE_OK; }
static dml_service_code acknowledged_put(void *ctx,const dml_cas_pack_info *pack,const char *path,bool *created,dml_service_error *e) {
  (void)ctx; (void)pack; (void)path; (void)e; *created=true; return DML_SERVICE_OK;
}
static dml_service_code mark_staged(dml_packed_sync *h,bool transferred,dml_service_error *e) {
  dml_service_code code=dml_cas_publication_stage(h->publication,&h->pack,h->path,acknowledged_available,acknowledged_attempt,acknowledged_put,h,e);
  if (!code) { h->stage++; if (transferred) h->transferred++; h->stage_probed=false; h->phase=STAGING; }
  return code;
}
static dml_service_code recheck(dml_packed_sync *h,dml_bytes metadata,dml_bytes etag,dml_service_error *e) {
  dml_cas_snapshot *latest=NULL; dml_buffer projection={0};
  dml_service_code code=dml_cas_snapshot_open(metadata,etag,span(&h->target),&latest,e);
  if (!code && h->etag.len&&!etag.len) code=fail(e,DML_SERVICE_INTEGRITY_ERROR,"initialized metadata disappeared after false CAS");
  if (!code) {
    code=dml_cas_receipt_lookup(latest,span(&h->intent),&projection,e);
    if (!code) { h->historical=true; h->failure=DML_SERVICE_OK; }
    else if (code==DML_SERVICE_NOT_FOUND) {
      code=DML_SERVICE_OK; dml_buffer current={0};
      code=dml_cas_snapshot_metadata(latest,&current,e);
      yyjson_doc *state=!code?parse(span(&current)):NULL,*intent=!code?parse(span(&h->intent)):NULL;
      if (!code&&(!state||!intent)) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"recheck allocation failed");
      yyjson_val *rows=intent?yyjson_obj_get(yyjson_doc_get_root(intent),"updates"):NULL,*row; size_t i,n;
      yyjson_arr_foreach(rows,i,n,row) {
        if (code) break;
        yyjson_val *map=yyjson_obj_get(yyjson_doc_get_root(state),equals(yyjson_obj_get(row,"kind"),"tag")?"tags":"heads");
        yyjson_val *actual=yyjson_obj_get(map,yyjson_get_str(yyjson_obj_get(row,"name"))),*expected=yyjson_obj_get(row,"expected");
        if ((actual&&yyjson_is_null(expected))||(!actual&&!yyjson_is_null(expected))||(actual&&!yyjson_equals(actual,expected))) code=stale(e,"semantic ref guard changed after false CAS");
      }
      yyjson_doc_free(state); yyjson_doc_free(intent); dml_buffer_free(&current);
    }
  }
  dml_buffer_free(&projection); dml_cas_snapshot_close(latest); return code;
}
dml_service_code dml_packed_sync_event(dml_packed_sync *h,const dml_sync_event *v,dml_service_error *e) {
  if (alias(h,v,sizeof(*v))||alias(h,e,sizeof(*e))||overlap(v,v?sizeof(*v):0,e,sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!h || !v || !h->pending || v->sequence!=h->action.sequence || !event_shape(v)) return fail(e,DML_SERVICE_INVALID_ARGUMENT,"event does not match pending action");
  if (alias(h,v->bytes.data,v->bytes.len)||alias(h,v->etag.data,v->etag.len)||
      overlap(v->bytes.data,v->bytes.len,e,sizeof(*e))||overlap(v->etag.data,v->etag.len,e,sizeof(*e))||
      overlap(v->available,v->count<=DML_ENDPOINT_BATCH_MAX?v->count*sizeof(bool):0,e,sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  if (v->created && (h->action.kind!=DML_SYNC_ACTION_STAGE||v->kind!=DML_SYNC_EVENT_COMPLETE)) return fail(e,DML_SERVICE_INVALID_ARGUMENT,"created is only valid for packed STAGE COMPLETE");
  dml_service_code code=check_operation(h,e); if (code) return code;
  if (v->kind==DML_SYNC_EVENT_FAILURE||v->kind==DML_SYNC_EVENT_CANCEL) {
    if (h->finished||h->phase==DONE||h->phase==PAUSED||(v->kind==DML_SYNC_EVENT_FAILURE&&!v->failure)) goto invalid;
    dml_service_code failure=v->kind==DML_SYNC_EVENT_CANCEL?DML_SERVICE_CANCELLED:v->failure;
    if (failure==DML_SERVICE_NOT_FOUND &&
        (h->action.kind==DML_SYNC_ACTION_GET_PACK_INDEX||h->action.kind==DML_SYNC_ACTION_GET_PACK))
      failure=DML_SERVICE_INTEGRITY_ERROR;
    code=dml_sync_outcome_event(h->outcome,v->kind==DML_SYNC_EVENT_CANCEL?DML_SYNC_CANCEL:DML_SYNC_TRANSPORT,e);
    if (!code) { if (!h->failure) h->failure=failure; h->phase=CLOSING; h->pending=false; }
    return code;
  }
  switch (h->action.kind) {
    case DML_SYNC_ACTION_NEGOTIATE: {
      if (v->kind!=DML_SYNC_EVENT_CAPABILITIES) goto invalid;
      code=dml_endpoint_validate_capabilities(DML_ENDPOINT_CAS_STORE,v->bytes,e);
      if (code) return code;
      yyjson_doc *doc=parse(v->bytes); if (!code&&!doc) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"capabilities allocation failed");
      yyjson_val *features=doc?yyjson_obj_get(yyjson_doc_get_root(doc),"features"):NULL; bool range=false;
      for (size_t i=0;i<yyjson_arr_size(features);i++) range|=equals(yyjson_arr_get(features,i),"get_range");
      if (!code&&!range) code=fail(e,DML_SERVICE_UNSUPPORTED_PROFILE,"packed driver requires get_range");
      yyjson_val *identity=doc?yyjson_obj_get(yyjson_doc_get_root(doc),"identity"):NULL;
      if (!code&&h->operation) {
        dml_bytes id={(const uint8_t *)yyjson_get_str(identity),yyjson_get_len(identity)};
        code=h->options.lookup_only?dml_operation_check_binding(h->operation,id,span(&h->destination),e):dml_operation_bind(h->operation,id,span(&h->destination),e);
      }
      yyjson_doc_free(doc);
      if (code) return code;
      h->phase=h->push?LOOKUP:SNAPSHOT;
      break;
    }
    case DML_SYNC_ACTION_LOOKUP:
      if (v->failure) goto invalid;
      if (v->kind==DML_SYNC_EVENT_FOUND) { h->historical=true; h->phase=CLOSING; }
      else if (v->kind==DML_SYNC_EVENT_NOT_FOUND) { h->phase=h->options.lookup_only?CLOSING:SNAPSHOT; if (h->options.lookup_only) h->failure=DML_SERVICE_NOT_FOUND; }
      else goto invalid;
      break;
    case DML_SYNC_ACTION_SNAPSHOT:
      if (v->kind!=DML_SYNC_EVENT_METADATA) goto invalid;
      if (h->phase==RECHECK) {
        dml_cas_snapshot *checked=NULL;
        code=dml_cas_snapshot_open(v->bytes,v->etag,span(&h->target),&checked,e);
        dml_cas_snapshot_close(checked);
        if (code) return code;
        code=recheck(h,v->bytes,v->etag,e);
        if (code) { h->failure=code; code=DML_SERVICE_OK; }
        h->phase=CLOSING;
        break;
      }
      if (h->snapshot) goto invalid;
      {
        dml_cas_snapshot *snapshot=NULL; dml_buffer etag={0};
        code=dml_cas_snapshot_open(v->bytes,v->etag,span(&h->target),&snapshot,e);
        if (!code) code=dml_cas_snapshot_etag(snapshot,&etag,e);
        if (code) { dml_cas_snapshot_close(snapshot); dml_buffer_free(&etag); return code; }
        h->snapshot=snapshot; h->etag=etag;
      }
      if (!code && h->options.select_only) h->phase=SELECT;
      else if (!code && h->push) {
        dml_cas_publication_options options={.repository=h->options.repository,.directory=h->directory,.pack_cache=h->cache,.scratch_parent=h->parent,.import_map_size=h->options.import_map_size,.now_epoch_s=(uint64_t)time(NULL)};
        if (h->operation) {
          yyjson_doc *intent=parse(span(&h->intent));
          if (!intent) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"saved source attachment allocation failed");
          else if (yyjson_is_null(yyjson_obj_get(yyjson_doc_get_root(intent),"local")))
            options.repository=NULL; /* Never adopt a runtime -R as a saved source. */
          yyjson_doc_free(intent);
        }
        if (!code) code=dml_cas_publication_open(h->snapshot,span(&h->intent),&options,&h->publication,e);
        dml_cas_publication_info info={0}; if (!code) code=dml_cas_publication_inspect(h->publication,&info,e);
        if (!code&&info.historical) { h->historical=true; h->phase=CLOSING; }
        else if (!code) {
          code=dml_cas_publication_preflight(h->publication,e);
          if (!code && !dml_cas_publication_has_source(h->publication)) {
            free(h->cache_repository); h->cache_repository=NULL;
          }
          if (!code) h->phase=INDEXES;
        }
      } else if (!code) {
        if (!h->options.repository) {
          yyjson_doc *doc=parse(span(&h->intent));
          yyjson_val *local=doc?yyjson_obj_get(yyjson_doc_get_root(doc),"local"):NULL;
          if (!doc) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"receiver attachment allocation failed");
          dml_fs_handle source; dml_fs_init(&source);
          const char *path=yyjson_get_str(yyjson_obj_get(local,"repository"));
          if (!code) code=dml_fs_open(path,true,&source,e);
          if (!code&&strcmp(source.identity,yyjson_get_str(yyjson_obj_get(local,"repository_identity")))) code=stale(e,"captured receiving repository identity differs");
          dml_fs_close(&source);
          if (!code) { dml_error cause={0}; dml_status status=dml_repo_open_readonly(path,&h->receiver,&cause); if (status) code=dml_service_from_core(e,&cause,"sync.packed.receiver",false); else h->options.repository=h->receiver; }
          yyjson_doc_free(doc);
        }
        bool plan_found=false,plan_complete=false;
        if (!code) code=dml_cas_plan_load(h->directory,span(&h->intent),false,h->parent,&h->scratch,'d',&plan_found,&plan_complete,e);
        if (!code) code=dml_cas_catalog_open(&h->catalog,h->snapshot,h->cache_repository,h->cache,h->parent,e);
        if (!code) h->phase=INDEXES;
      }
      break;
    case DML_SYNC_ACTION_SELECT:
      if (v->kind!=DML_SYNC_EVENT_COMPLETE) goto invalid;
      code=selection(h,e);
      if (code) return code;
      h->phase=CLOSING;
      break;
    case DML_SYNC_ACTION_GET_PACK_INDEX: {
      if (v->kind!=DML_SYNC_EVENT_COMPLETE) goto invalid;
      dml_cas_pack_index *index=NULL; code=dml_cas_pack_index_open(h->path,&h->pack,h->parent,&index,e);
      if (!code) code=dml_cas_pack_cache_store(h->cache_repository,h->cache,h->path,&h->pack,h->parent,e);
      if (!code&&!h->push) code=dml_cas_catalog_index(&h->catalog,&h->pack,index,e);
      dml_cas_pack_index_close(index); if (!code) { h->index++; h->phase=INDEXES; } break;
    }
    case DML_SYNC_ACTION_GET_PACK: {
      if (v->kind!=DML_SYNC_EVENT_COMPLETE) goto invalid;
      dml_cas_pack_info complete={0}; code=dml_cas_pack_complete_descriptor(h->path,&h->pack,&complete,e);
      if (!code) code=dml_cas_pack_validate(h->path,&complete,h->parent,e);
      if (!code&&!h->push) {
        char *destination=download_path(h,complete.sha256);
        if (!destination) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"saved download path allocation failed");
        else code=dml_cas_pack_install(h->path,destination,&complete,h->parent,e);
        free(destination);
      }
      if (!code&&!h->push) { uint8_t key[33]={'d'}; memcpy(key+1,complete.sha256,32); code=dml_graph_put(&h->scratch,key,sizeof(key),&complete,sizeof(complete),e); }
      if (!code&&!h->push) code=save_fetch_plan(h,e);
      if (!h->push) dml_cas_private_remove(h->path,false,&code,e);
      if (!code) { if (!h->push) h->transferred++; h->phase=h->push?PLANNING:FETCHING; }
      else if (h->push) dml_cas_private_remove(h->path,false,&code,e);
      break;
    }
    case DML_SYNC_ACTION_STAGE:
      if (v->kind==DML_SYNC_EVENT_ATTEMPT) {
        if (h->stage_attempted) goto invalid;
        code=dml_sync_outcome_event(h->outcome,DML_SYNC_MUTATION_ATTEMPT,e);
        if (!code) h->stage_attempted=true;
        return code;
      }
      if (v->kind!=DML_SYNC_EVENT_COMPLETE||!h->stage_attempted) goto invalid;
      code=dml_sync_outcome_event(h->outcome,DML_SYNC_REPLY_ACK,e);
      if (!code) { h->stage_attempted=false; if (v->created) code=mark_staged(h,true,e); else h->phase=VERIFY_EXISTING; }
      break;
    case DML_SYNC_ACTION_PROBE:
      if ((h->phase!=RESUME_PROBE&&h->phase!=VERIFY_EXISTING)||v->kind!=DML_SYNC_EVENT_AVAILABLE||v->count!=1||!v->available) goto invalid;
      if (h->phase==RESUME_PROBE) {
        if (v->available[0]) code=mark_staged(h,false,e);
        else { h->stage_probed=true; h->phase=STAGING; }
      } else {
        if (!v->available[0]) code=fail(e,DML_SERVICE_INTEGRITY_ERROR,"conditional existing pack absent or damaged");
        if (!code) code=mark_staged(h,true,e);
      }
      break;
    case DML_SYNC_ACTION_PUBLISH:
      if (v->kind==DML_SYNC_EVENT_ATTEMPT) {
        if (h->attempted) goto invalid;
        if (h->operation) code=dml_operation_attempt(h->operation,e);
        if (!code&&h->operation) code=dml_operation_unknown(h->operation,e);
        if (!code) code=dml_sync_outcome_event(h->outcome,DML_SYNC_MUTATION_ATTEMPT,e);
        if (!code) { h->attempted=true; h->action.attempted=true; } return code;
      }
      if (!h->attempted||(v->kind!=DML_SYNC_EVENT_COMPLETE&&v->kind!=DML_SYNC_EVENT_NOT_FOUND)) goto invalid;
      code=dml_sync_outcome_event(h->outcome,v->kind==DML_SYNC_EVENT_COMPLETE?DML_SYNC_REPLY_ACK:DML_SYNC_REPLY_REJECT,e);
      if (!code) { if (v->kind==DML_SYNC_EVENT_COMPLETE) { h->publication_ack=true; h->phase=CLOSING; } else { h->failure=v->failure?v->failure:DML_SERVICE_CONFLICT; h->phase=RECHECK; } } break;
    case DML_SYNC_ACTION_CLOSE:
      if (v->kind==DML_SYNC_EVENT_CLOSED) {
        if (h->closed||!v->reaped) goto invalid;
        dml_sync_outcome_info info={0}; code=dml_sync_outcome_inspect(h->outcome,&info,e);
        if (!code&&!info.failure) code=dml_sync_outcome_event(h->outcome,DML_SYNC_CLOSE_REQUEST,e);
        if (!code&&!info.failure) code=dml_sync_outcome_event(h->outcome,v->close_ack?DML_SYNC_CLOSE_ACK:DML_SYNC_CLOSE_FAILED,e);
        if (!code&&v->eof) code=dml_sync_outcome_event(h->outcome,DML_SYNC_EOF,e);
        if (!code) code=dml_sync_outcome_event(h->outcome,v->exit_ok?DML_SYNC_EXIT_OK:DML_SYNC_EXIT_FAILED,e);
        if (!code) h->closed=true;
        return code;
      }
      if (v->kind!=DML_SYNC_EVENT_FINISH||!h->closed||h->finished) goto invalid;
      code=dml_sync_outcome_event(h->outcome,DML_SYNC_FINISH,e);
      if (!code) {
        dml_sync_outcome_info info={0}; code=dml_sync_outcome_inspect(h->outcome,&info,e); h->finished=true;
        if (!h->failure) h->failure=info.failure;
        if (!code&&!h->failure&&h->push&&h->operation&&!h->options.lookup_only&&(h->historical||(h->publication_ack&&info.outcome==DML_SYNC_ACKNOWLEDGED))) {
          if (h->historical&&!h->attempted) code=dml_operation_attempt(h->operation,e);
#ifdef DML_DRIVER_TEST_ALLOCATOR
          extern dml_service_code dml_driver_test_acknowledge(dml_operation_handle *,dml_service_error *);
          if (!code) code=dml_driver_test_acknowledge(h->operation,e);
#else
          if (!code) code=dml_operation_acknowledge(h->operation,e);
#endif
        }
        if (!code&&!h->failure&&h->push&&!h->options.lookup_only&&
            (h->historical||(h->publication_ack&&info.outcome==DML_SYNC_ACKNOWLEDGED)))
          code=integration_source(h,e);
        if (!code&&h->paused&&h->operation) code=dml_operation_pause(h->operation,e);
        if (code) h->failure=code;
        h->phase=h->failure?DONE:h->paused?PAUSED:READY;
      }
      break;
    case DML_SYNC_ACTION_LOCAL_READY:
      if (v->kind==DML_SYNC_EVENT_ATTEMPT&&!h->push&&!h->options.select_only) {
        if (h->local_attempted) goto invalid;
        if (h->operation) code=dml_operation_attempt(h->operation,e);
        if (!code&&h->operation) code=dml_operation_unknown(h->operation,e);
        if (!code) h->local_attempted=true;
        return code;
      }
      if (v->kind!=DML_SYNC_EVENT_INTEGRATED||(h->operation&&!h->push&&!h->options.select_only&&!h->local_attempted)) goto invalid;
      if (h->operation&&!h->options.lookup_only) code=dml_operation_complete(h->operation,e);
      if (!code) h->phase=DONE;
      break;
    default: goto invalid;
  }
  if (code) { if (!h->failure) h->failure=code; h->phase=h->finished?DONE:CLOSING; h->pending=false; return code; }
  h->pending=false; dml_service_error_clear(e); return DML_SERVICE_OK;
invalid:
  return fail(e,DML_SERVICE_INVALID_ARGUMENT,"event kind/order does not match packed action");
}
