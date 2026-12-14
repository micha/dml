#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64
#include "cas_internal.h"
#include "cas_pack_internal.h"
#include "dml/sync.h"
#include "dml/transfer.h"
#include "encoding.h"
#include "service_internal.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#define make_directory(p) _mkdir(p)
#else
#define make_directory(p) mkdir(p,0700)
#endif
#ifdef DML_CAS_REPACK_TEST
#include "../tests/cas_repack_faults.h"
#define repack_malloc dml_repack_malloc
#define repack_realloc dml_repack_realloc
#else
#define repack_malloc malloc
#define repack_realloc realloc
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
#define RECORD_MAX (16u<<20)
#define SMALL_PACK_MAX (16u<<20)
#define LARGE_RECORD (1u<<20)
#define KEEP_FRAMES (8u<<20)

typedef struct {
  dml_cas_pack_info pack;
  uint64_t records, live, bytes;
  bool keep, original, built;
} pack_row;
struct dml_cas_repack {
  dml_cas_snapshot *snapshot;
  dml_buffer metadata, etag, target;
  char *cache, *parent, *artifacts;
  size_t map_size;
  dml_cas_catalog catalog;
  dml_sync_outcome *outcome;
  dml_cas_repack_info info;
  uint64_t final_count;
  bool busy;
};
static void *allocate(void *c,size_t n) { (void)c; return repack_malloc(n); }
static void *resize(void *c,void *p,size_t old,size_t n) { (void)c; (void)old; return repack_realloc(p,n); }
static void release(void *c,void *p) { (void)c; free(p); }
static const yyjson_alc allocator={allocate,resize,release,NULL};
static dml_bytes span(const dml_buffer *b) { return (dml_bytes){b->data,b->len}; }
static dml_service_code fail(dml_service_error *e,dml_service_code c,const char *s) {
  return dml_service_fail(e,c,c==DML_SERVICE_RESOURCE_ERROR?DML_OUT_OF_MEMORY:
      c==DML_SERVICE_INTEGRITY_ERROR?DML_INTEGRITY_ERROR:DML_OK,0,"cas.repack",s);
}
static dml_service_code io(dml_service_error *e,const char *s) {
  return dml_service_fail(e,DML_SERVICE_RESOURCE_ERROR,DML_STORAGE_ERROR,errno,"cas.repack",s);
}
static dml_service_code native(dml_status s,const dml_error *cause,dml_service_error *e) {
  return s?dml_service_from_core(e,cause,"cas.repack",true):DML_SERVICE_OK;
}
static bool overlap(const void *a,size_t an,const void *b,size_t bn) {
  if (!a||!an||!b||!bn) return false;
  uintptr_t x=(uintptr_t)a,y=(uintptr_t)b; return x<=y?y-x<an:x-y<bn;
}
static bool alias(const dml_cas_repack *p,const void *v,size_t n) {
  if (!p) return false;
  if (overlap(p,sizeof(*p),v,n)||dml_cas_snapshot_alias(p->snapshot,v,n)) return true;
  const dml_buffer *buffers[]={&p->metadata,&p->etag,&p->target};
  for (size_t i=0;i<3;i++) if (overlap(buffers[i]->data,buffers[i]->len,v,n)) return true;
  const char *paths[]={p->cache,p->parent,p->artifacts,p->catalog.graph.directory,p->catalog.graph.path};
  for (size_t i=0;i<5;i++) if (overlap(paths[i],paths[i]?strlen(paths[i])+1:0,v,n)) return true;
  return false;
}
static char *copy_string(const char *s) {
  if (!s) return NULL;
  char *out=repack_malloc(strlen(s)+1); if (out) strcpy(out,s); return out;
}
static void key_pack(uint8_t key[33],uint8_t prefix,const uint8_t digest[32]) {
  key[0]=prefix; memcpy(key+1,digest,32);
}
static void key_record(uint8_t key[18],uint8_t prefix,dml_record_type type,const dml_object_id *id) {
  key[0]=prefix; key[1]=(uint8_t)type; memcpy(key+2,id->bytes,16);
}
static void hex(const uint8_t *bytes,char out[65]) {
  const char *digits="0123456789abcdef";
  for (size_t i=0;i<32;i++) { out[i*2]=digits[bytes[i]>>4]; out[i*2+1]=digits[bytes[i]&15]; }
  out[64]=0;
}
static bool same_pack(const dml_cas_pack_info *a,const dml_cas_pack_info *b) {
  return !memcmp(a->sha256,b->sha256,32)&&!memcmp(a->index_sha256,b->index_sha256,32)&&
      a->size==b->size&&a->index_offset==b->index_offset&&a->records==b->records;
}
static void close_file(FILE **f,dml_service_code *code,dml_service_error *e) {
  if (*f && fclose(*f)) {
    int saved=errno;
    if (!*code) *code=io(e,"closing repack file failed");
    else if (e&&!e->cleanup_native_code) { e->cleanup_native_code=saved; snprintf(e->cleanup_detail,sizeof(e->cleanup_detail),"closing repack file failed"); }
  }
  *f=NULL;
}
static dml_service_code cleanup(dml_cas_repack *p,dml_service_code code,dml_service_error *e) {
  if (p->artifacts) dml_cas_private_clean(p->artifacts,&code,e);
  int result=dml_cas_catalog_close(&p->catalog,e);
  if (!code&&result) code=dml_service_fail(e,DML_SERVICE_RESOURCE_ERROR,DML_STORAGE_ERROR,result,"cas.repack","scratch cleanup failed");
  return code;
}
void dml_cas_repack_close(dml_cas_repack *p) {
  if (!p||p->busy) return;
  (void)cleanup(p,DML_SERVICE_OK,NULL);
  dml_cas_snapshot_close(p->snapshot); dml_sync_outcome_destroy(p->outcome);
  dml_buffer_free(&p->metadata); dml_buffer_free(&p->etag); dml_buffer_free(&p->target);
  free(p->cache); free(p->parent); free(p->artifacts); free(p);
}
dml_service_code dml_cas_repack_open(const dml_cas_snapshot *snapshot,const char *cache,
    const char *parent,size_t map_size,dml_cas_repack **out,dml_service_error *e) {
  if (dml_cas_snapshot_alias(snapshot,out,sizeof(*out))||dml_cas_snapshot_alias(snapshot,e,sizeof(*e))||
      overlap(out,sizeof(*out),e,sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  const char *paths[]={cache,parent};
  for (size_t i=0;i<2;i++) if (overlap(paths[i],paths[i]?strlen(paths[i])+1:0,out,sizeof(*out))||
      overlap(paths[i],paths[i]?strlen(paths[i])+1:0,e,sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!snapshot||!out||*out||(cache&&!*cache)||(parent&&!*parent))
    return fail(e,DML_SERVICE_INVALID_ARGUMENT,"snapshot, valid paths and empty output required");
  if (map_size&&map_size<1048576) return fail(e,DML_SERVICE_INVALID_BOUNDS,"import map must be at least 1 MiB");
  dml_cas_repack *p=repack_malloc(sizeof(*p));
  if (!p) return fail(e,DML_SERVICE_RESOURCE_ERROR,"plan allocation failed");
  *p=(dml_cas_repack){0}; p->map_size=map_size?map_size:(64u<<20);
  dml_service_code code=dml_cas_snapshot_metadata(snapshot,&p->metadata,e);
  if (!code) code=dml_cas_snapshot_etag(snapshot,&p->etag,e);
  if (!code) code=dml_cas_snapshot_target(snapshot,&p->target,e);
  if (!code) code=dml_cas_snapshot_open(p->etag.len?span(&p->metadata):(dml_bytes){0},span(&p->etag),span(&p->target),&p->snapshot,e);
  if (!code) code=dml_sync_outcome_create(&p->outcome,e);
  if (!code) {
    p->cache=copy_string(cache); p->parent=copy_string(parent);
    if ((cache&&!p->cache)||(parent&&!p->parent)) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"path allocation failed");
  }
  if (!code) code=dml_cas_catalog_open(&p->catalog,p->snapshot,NULL,p->cache,p->parent,e);
  if (!code) {
    p->artifacts=dml_cas_private_join(p->catalog.graph.directory,"repack");
    if (!p->artifacts) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"artifact path allocation failed");
    else if (make_directory(p->artifacts)) code=io(e,"creating owned repack directory failed");
  }
  if (code) dml_cas_repack_close(p); else { *out=p; dml_service_error_clear(e); }
  return code;
}
/* The closure stream is unique and dependency first. Live/kept membership and
 * per-pack accounting remain on disk, including duplicate catalog entries. */
static dml_service_code mark_live(dml_cas_repack *p,const char *path,dml_service_error *e) {
  FILE *input=fopen(path,"rb"); dml_service_code code=input?DML_SERVICE_OK:io(e,"opening live closure failed");
  uint8_t header[24]; uint64_t count=0;
  if (!code&&fread(header,1,16,input)!=16) code=io(e,"reading closure header failed");
  if (!code) count=dml_read_u64_le(header+8);
  for (uint64_t i=0;!code&&i<count;i++) {
    if (fread(header,1,24,input)!=24) { code=io(e,"reading closure frame failed"); break; }
    uint32_t length=dml_read_u32_le(header+4); dml_object_id id; memcpy(id.bytes,header+8,16);
    if (length<20||length>RECORD_MAX) { code=fail(e,DML_SERVICE_INTEGRITY_ERROR,"native closure frame bounds"); break; }
    uint8_t key[18],one=1; key_record(key,'L',(dml_record_type)dml_read_u16_le(header),&id);
    code=dml_graph_put(&p->catalog.graph,key,sizeof(key),&one,1,e);
    if (!code&&fseek(input,(long)length,SEEK_CUR)) code=io(e,"seeking closure record failed");
  }
  close_file(&input,&code,e); return code;
}
static dml_service_code validate_closure(dml_cas_repack *p,const char *frames,dml_service_error *e) {
  char *path=dml_cas_private_join(p->catalog.graph.directory,"repack-import");
  if (!path) return fail(e,DML_SERVICE_RESOURCE_ERROR,"import path allocation failed");
  dml_repo *repo=NULL; dml_txn *txn=NULL; dml_error cause={0};
  dml_repo_options options={.create=true,.map_size=p->map_size};
  dml_service_code code=native(dml_repo_open(path,&options,&repo,&cause),&cause,e);
  if (!code) code=native(dml_txn_begin(repo,DML_TXN_WRITE,&txn,&cause),&cause,e);
  if (!code) code=native(dml_txn_import_frames_file(txn,frames,&cause),&cause,e);
  dml_txn_abort(&txn);
  if (repo) { dml_status s=dml_repo_close(&repo,&cause); if (!code) code=native(s,&cause,e); }
  dml_cas_private_clean(path,&code,e); free(path); return code;
}
static dml_service_code final_pack(dml_cas_repack *p,const dml_cas_pack_info *pack,bool built,dml_service_error *e) {
  uint8_t key[33]; key_pack(key,'F',pack->sha256); pack_row row={0}; bool found=false;
  dml_service_code code=dml_graph_get(&p->catalog.graph,key,sizeof(key),&row,sizeof(row),&found,e);
  if (!code&&found&&!same_pack(&row.pack,pack)) code=fail(e,DML_SERVICE_INTEGRITY_ERROR,"same pack SHA has conflicting descriptor");
  if (!code&&!found) {
    /* Even the shortest legal descriptor needs more than 180 JSON bytes. This
     * caps candidate construction before allocating a record-count-sized tree. */
    if (p->final_count>=DML_CAS_METADATA_MAX_SIZE/180u) return fail(e,DML_SERVICE_INVALID_BOUNDS,"repacked catalog exceeds metadata bound");
    uint8_t oldkey[33]; key_pack(oldkey,'R',pack->sha256); pack_row old={0}; bool original=false;
    code=dml_graph_get(&p->catalog.graph,oldkey,sizeof(oldkey),&old,sizeof(old),&original,e);
    if (!code&&original&&!same_pack(&old.pack,pack)) code=fail(e,DML_SERVICE_INTEGRITY_ERROR,"rebuilt original pack descriptor differs");
    row=(pack_row){.pack=*pack,.original=original,.built=built};
    if (!code) code=dml_graph_put(&p->catalog.graph,key,sizeof(key),&row,sizeof(row),e);
    if (!code) p->final_count++;
  }
  return code;
}
static dml_service_code classify(dml_cas_repack *p,dml_service_error *e) {
  dml_service_code code=DML_SERVICE_OK;
  for (size_t i=0;!code&&i<dml_cas_snapshot_pack_count(p->snapshot);i++) {
    pack_row row={0}; code=dml_cas_snapshot_pack(p->snapshot,i,&row.pack,e);
    uint8_t key[33]; key_pack(key,'R',row.pack.sha256);
    if (!code) code=dml_graph_put(&p->catalog.graph,key,sizeof(key),&row,sizeof(row),e);
  }
  uint8_t key[50]={0}; size_t length=0;
  while (!code) {
    dml_cas_member member={0}; bool found=false;
    code=dml_graph_scan(&p->catalog.graph,'d',key,&length,sizeof(key),&member,sizeof(member),&found,e);
    if (code||!found) break;
    uint8_t livekey[18],live=0; key_record(livekey,'L',member.entry.type,&member.entry.id);
    code=dml_graph_get(&p->catalog.graph,livekey,sizeof(livekey),&live,1,&found,e);
    uint8_t packkey[33]; key_pack(packkey,'R',member.pack.sha256); pack_row row={0};
    if (!code) code=dml_graph_get(&p->catalog.graph,packkey,sizeof(packkey),&row,sizeof(row),&found,e);
    if (!code&&!found) code=fail(e,DML_SERVICE_INTEGRITY_ERROR,"catalog pack accounting missing");
    if (!code) { row.records++; row.live+=live!=0; row.bytes+=member.entry.frame_len;
      code=dml_graph_put(&p->catalog.graph,packkey,sizeof(packkey),&row,sizeof(row),e); }
  }
  uint8_t packkey[33]={0}; length=0;
  while (!code) {
    pack_row row={0}; bool found=false;
    code=dml_graph_scan(&p->catalog.graph,'R',packkey,&length,sizeof(packkey),&row,sizeof(row),&found,e);
    if (code||!found) break;
    if (row.records!=row.pack.records) { code=fail(e,DML_SERVICE_INTEGRITY_ERROR,"catalog index count differs"); break; }
    row.keep=row.live==row.records&&(row.bytes>=KEEP_FRAMES||(row.records==1&&row.bytes>=LARGE_RECORD+24u));
    if (row.keep) code=final_pack(p,&row.pack,false,e);
    if (!code) code=dml_graph_put(&p->catalog.graph,packkey,sizeof(packkey),&row,sizeof(row),e);
  }
  memset(key,0,sizeof(key)); length=0;
  while (!code) {
    dml_cas_member member={0}; bool found=false;
    code=dml_graph_scan(&p->catalog.graph,'d',key,&length,sizeof(key),&member,sizeof(member),&found,e);
    if (code||!found) break;
    key_pack(packkey,'R',member.pack.sha256); pack_row row={0};
    code=dml_graph_get(&p->catalog.graph,packkey,sizeof(packkey),&row,sizeof(row),&found,e);
    if (!code&&row.keep) {
      uint8_t keptkey[18],one=1; key_record(keptkey,'K',member.entry.type,&member.entry.id);
      code=dml_graph_put(&p->catalog.graph,keptkey,sizeof(keptkey),&one,1,e);
    }
  }
  return code;
}
static dml_service_code build_one(dml_cas_repack *p,const char *path,uint64_t count,dml_service_error *e) {
  FILE *file=fopen(path,"r+b"); dml_service_code code=file?DML_SERVICE_OK:io(e,"opening split header failed");
  uint8_t header[16]={'D','M','L','F',1,0,0,0}; dml_write_u64_le(header+8,count);
  if (!code&&fwrite(header,1,16,file)!=16) code=io(e,"writing split count failed");
  close_file(&file,&code,e);
  char *temporary=dml_cas_private_join(p->artifacts,"built.pack"); dml_cas_pack_info pack={0};
  if (!code&&!temporary) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"built path allocation failed");
  if (!code) code=dml_cas_pack_build(path,temporary,p->parent,&pack,e);
  char *destination=!code?dml_cas_private_object_path(p->artifacts,pack.sha256):NULL;
  if (!code&&!destination) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"pack path allocation failed");
  if (!code) code=dml_cas_pack_install(temporary,destination,&pack,p->parent,e);
  if (!code) code=final_pack(p,&pack,true,e);
  dml_cas_private_remove(temporary,false,&code,e); free(temporary); free(destination); return code;
}
static dml_service_code split(dml_cas_repack *p,const char *frames,dml_service_error *e) {
  FILE *input=fopen(frames,"rb"),*output=NULL; dml_service_code code=input?DML_SERVICE_OK:io(e,"opening closure for split failed");
  uint8_t header[16],frame[24],block[65536]; uint64_t remaining=0,count=0,bytes=0;
  char *path=dml_cas_private_join(p->artifacts,"one.dmlf");
  if (!code&&!path) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"split path allocation failed");
  if (!code&&fread(header,1,16,input)!=16) code=io(e,"reading closure count failed");
  if (!code) remaining=dml_read_u64_le(header+8);
  while (!code&&remaining) {
    if (fread(frame,1,24,input)!=24) { code=io(e,"reading split frame failed"); break; }
    uint32_t packed=dml_read_u32_le(frame+4),length=packed+24u;
    if (packed<20||packed>RECORD_MAX) { code=fail(e,DML_SERVICE_INTEGRITY_ERROR,"native split frame bounds"); break; }
    remaining--; dml_object_id id; memcpy(id.bytes,frame+8,16); uint8_t key[18],kept=0; bool found=false;
    key_record(key,'K',(dml_record_type)dml_read_u16_le(frame),&id);
    code=dml_graph_get(&p->catalog.graph,key,sizeof(key),&kept,1,&found,e);
    if (code) break;
    if (kept) { if (fseek(input,(long)packed,SEEK_CUR)) code=io(e,"seeking kept record failed"); continue; }
    if (output&&(packed>=LARGE_RECORD||bytes+length>SMALL_PACK_MAX)) {
      close_file(&output,&code,e);
      if (!code) code=build_one(p,path,count,e);
      dml_cas_private_remove(path,false,&code,e); count=bytes=0;
    }
    if (!code&&!output) {
      output=fopen(path,"wbx"); if (!output) code=io(e,"creating split DMLF failed");
      else { memset(header,0,16); memcpy(header,"DMLF",4); dml_write_u32_le(header+4,1);
        if (fwrite(header,1,16,output)!=16) code=io(e,"writing split header failed"); }
    }
    if (!code&&fwrite(frame,1,24,output)!=24) code=io(e,"writing split frame failed");
    uint32_t pending=packed;
    while (!code&&pending) {
      size_t n=pending>sizeof(block)?sizeof(block):pending;
      if (fread(block,1,n,input)!=n) code=io(e,"reading split record failed");
      if (!code&&fwrite(block,1,n,output)!=n) code=io(e,"writing split record failed");
      pending-=(uint32_t)n;
    }
    if (!code) { count++; bytes+=length; }
    if (!code&&packed>=LARGE_RECORD) {
      close_file(&output,&code,e);
      if (!code) code=build_one(p,path,count,e);
      dml_cas_private_remove(path,false,&code,e); count=bytes=0;
    }
  }
  if (output) { close_file(&output,&code,e); if (!code) code=build_one(p,path,count,e); }
  close_file(&input,&code,e); dml_cas_private_remove(path,false,&code,e); free(path); return code;
}
static dml_service_code count_changes(dml_cas_repack *p,dml_service_error *e) {
  uint8_t key[33]={0}; size_t length=0; dml_service_code code=DML_SERVICE_OK;
  while (!code) {
    pack_row row={0}; bool found=false;
    code=dml_graph_scan(&p->catalog.graph,'F',key,&length,sizeof(key),&row,sizeof(row),&found,e);
    if (code||!found) break;
    if (row.original) p->info.kept_packs++; else p->info.new_packs++;
  }
  if (!code) p->info.replaced_packs=dml_cas_snapshot_pack_count(p->snapshot)-p->info.kept_packs;
  return code;
}
static dml_service_code candidate(dml_cas_repack *p,dml_buffer *out,dml_service_error *e) {
  yyjson_doc *state=yyjson_read_opts((char *)p->metadata.data,p->metadata.len,YYJSON_READ_NUMBER_AS_RAW,&allocator,NULL);
  yyjson_mut_doc *doc=state?yyjson_mut_doc_new(&allocator):NULL;
  yyjson_mut_val *root=doc?yyjson_val_mut_copy(doc,yyjson_doc_get_root(state)):NULL,*packs=doc?yyjson_mut_obj(doc):NULL;
  dml_service_code code=root&&packs?DML_SERVICE_OK:fail(e,DML_SERVICE_RESOURCE_ERROR,"candidate allocation failed");
  if (!code) {
    yyjson_mut_obj_remove_key(root,"packs");
    if (!yyjson_mut_obj_add_val(doc,root,"packs",packs)) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"candidate catalog allocation failed");
  }
  uint8_t key[33]={0}; size_t length=0;
  while (!code) {
    pack_row row={0}; bool found=false;
    code=dml_graph_scan(&p->catalog.graph,'F',key,&length,sizeof(key),&row,sizeof(row),&found,e);
    if (code||!found) break;
    char sha[65],index[65]; hex(row.pack.sha256,sha); hex(row.pack.index_sha256,index);
    yyjson_mut_val *value=yyjson_mut_obj(doc),*name=yyjson_mut_strcpy(doc,sha);
    if (!value||!name||!yyjson_mut_obj_add_uint(doc,value,"size",row.pack.size)||
        !yyjson_mut_obj_add_uint(doc,value,"index_offset",row.pack.index_offset)||
        !yyjson_mut_obj_add_strcpy(doc,value,"index_sha256",index)||
        !yyjson_mut_obj_add_uint(doc,value,"records",row.pack.records)||!yyjson_mut_obj_add(packs,name,value))
      code=fail(e,DML_SERVICE_RESOURCE_ERROR,"candidate descriptor allocation failed");
  }
  size_t length_json=0; char *bytes=!code?yyjson_mut_val_write_opts(root,0,&allocator,&length_json,NULL):NULL;
  if (!code&&!bytes) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"candidate JSON allocation failed");
  if (!code) {
    dml_structured_options options={DML_CAS_METADATA_MAX_SIZE,DML_CAS_METADATA_MAX_SIZE,false};
    code=dml_structured_canonicalize((dml_bytes){(uint8_t *)bytes,length_json},&options,out,e);
  }
  free(bytes); yyjson_mut_doc_free(doc); yyjson_doc_free(state); return code;
}
static dml_service_code stage(dml_cas_repack *p,dml_cas_available_fn available,
    dml_cas_attempt_fn attempt,dml_cas_put_fn put,void *context,dml_service_error *e) {
  uint8_t key[33]={0}; size_t length=0; dml_service_code code=DML_SERVICE_OK;
  while (!code) {
    pack_row row={0}; bool found=false;
    code=dml_graph_scan(&p->catalog.graph,'F',key,&length,sizeof(key),&row,sizeof(row),&found,e);
    if (code||!found) break;
    if (row.original) continue;
    char *path=dml_cas_private_object_path(p->artifacts,row.pack.sha256);
    if (!path) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"stage path allocation failed");
    if (!code&&!row.built) code=fail(e,DML_SERVICE_INTEGRITY_ERROR,"new pack was not built");
    if (!code) code=dml_graph_flush(&p->catalog.graph,e);
    if (!code) code=attempt(context,e);
    if (!code) {
      bool created=false; p->info.attempted=true;
      (void)dml_sync_outcome_event(p->outcome,DML_SYNC_MUTATION_ATTEMPT,NULL);
      code=put(context,&row.pack,path,&created,e);
      (void)dml_sync_outcome_event(p->outcome,code?DML_SYNC_TRANSPORT:DML_SYNC_REPLY_ACK,NULL);
      if (!code&&!created) {
        bool present=false; code=available(context,&row.pack,1,&present,e);
        if (code) (void)dml_sync_outcome_event(p->outcome,DML_SYNC_TRANSPORT,NULL);
        if (!code&&!present) code=fail(e,DML_SERVICE_INTEGRITY_ERROR,"conditional existing pack absent or damaged");
      }
    }
    free(path);
  }
  return code;
}
dml_service_code dml_cas_repack_apply(dml_cas_repack *p,dml_cas_fetch_fn fetch,
    dml_cas_available_fn available,dml_cas_attempt_fn attempt,dml_cas_put_fn put,
    dml_cas_metadata_fn metadata_cas,void *context,dml_service_error *e) {
  if (alias(p,e,sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!p||p->busy||p->info.terminal||p->info.closed||!fetch||!available||!attempt||!put||!metadata_cas)
    return fail(e,DML_SERVICE_INVALID_ARGUMENT,"active one-shot plan and callbacks required");
  p->busy=true;
  dml_service_code code=dml_cas_catalog_load(&p->catalog,fetch,context,e);
  char *frames=!code?dml_cas_private_join(p->artifacts,"live.dmlf"):NULL;
  if (!code&&!frames) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"closure path allocation failed");
  if (!code) code=dml_cas_catalog_frames(&p->catalog,NULL,NULL,0,true,fetch,context,frames,e);
  if (!code) code=validate_closure(p,frames,e);
  if (!code) code=mark_live(p,frames,e);
  if (!code) code=classify(p,e);
  if (!code) code=split(p,frames,e);
  if (!code) code=count_changes(p,e);
  dml_buffer metadata={0};
  bool changed=p->info.new_packs||p->info.replaced_packs;
  /* Validate capacity before uploading anything. No TTL/ref/receipt rewriting. */
  if (!code&&changed) code=candidate(p,&metadata,e);
  if (!code&&changed) code=stage(p,available,attempt,put,context,e);
  if (!code&&changed) code=dml_graph_flush(&p->catalog.graph,e);
  if (!code&&changed) code=attempt(context,e);
  if (!code&&changed) {
    bool published=false; p->info.attempted=true;
    (void)dml_sync_outcome_event(p->outcome,DML_SYNC_MUTATION_ATTEMPT,NULL);
    code=metadata_cas(context,span(&p->etag),span(&metadata),&published,e);
    (void)dml_sync_outcome_event(p->outcome,code?DML_SYNC_TRANSPORT:
        published?DML_SYNC_REPLY_ACK:DML_SYNC_REPLY_REJECT,NULL);
    if (!code&&!published) code=fail(e,DML_SERVICE_CONFLICT,"original metadata ETag differs");
    if (!code) p->info.published=true;
  }
  dml_buffer_free(&metadata); free(frames);
  /* The one-shot plan needs no files after apply. Release even a dirty/error
   * scratch transaction before returning to the host's network CLOSE phase. */
  code=cleanup(p,code,e);
  dml_sync_outcome_info outcome={0}; (void)dml_sync_outcome_inspect(p->outcome,&outcome,NULL);
  p->info.unknown=outcome.uncertain; p->info.terminal=true; p->busy=false;
  if (!code) dml_service_error_clear(e);
  return code;
}
dml_service_code dml_cas_repack_finish(dml_cas_repack *p,bool clean,dml_service_error *e) {
  if (alias(p,e,sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  if (p&&!p->busy&&p->info.closed&&p->info.unknown)
    return fail(e,DML_SERVICE_TRANSPORT_ERROR,"remote mutation outcome remains unknown");
  if (!p||p->busy||!p->info.terminal||p->info.closed)
    return fail(e,DML_SERVICE_INVALID_ARGUMENT,"applied unclosed plan required");
  dml_service_error_clear(e);
  dml_sync_outcome_info outcome={0}; (void)dml_sync_outcome_inspect(p->outcome,&outcome,NULL);
  if (clean&&!outcome.failure) {
    (void)dml_sync_outcome_event(p->outcome,DML_SYNC_CLOSE_REQUEST,NULL);
    (void)dml_sync_outcome_event(p->outcome,DML_SYNC_CLOSE_ACK,NULL);
  } else if (!clean) (void)dml_sync_outcome_event(p->outcome,DML_SYNC_CLOSE_FAILED,NULL);
  (void)dml_sync_outcome_event(p->outcome,DML_SYNC_EOF,NULL);
  (void)dml_sync_outcome_event(p->outcome,clean?DML_SYNC_EXIT_OK:DML_SYNC_EXIT_FAILED,NULL);
  (void)dml_sync_outcome_event(p->outcome,DML_SYNC_FINISH,NULL);
  outcome=(dml_sync_outcome_info){0}; (void)dml_sync_outcome_inspect(p->outcome,&outcome,NULL);
  p->info.closed=true; p->info.unknown=outcome.outcome==DML_SYNC_UNKNOWN;
  dml_service_code code=p->info.unknown?fail(e,DML_SERVICE_TRANSPORT_ERROR,"remote mutation outcome remains unknown"):
      !clean?fail(e,DML_SERVICE_TRANSPORT_ERROR,"transport did not close cleanly"):DML_SERVICE_OK;
  code=cleanup(p,code,e);
  if (!code) dml_service_error_clear(e);
  return code;
}
dml_service_code dml_cas_repack_inspect(const dml_cas_repack *p,dml_cas_repack_info *out,dml_service_error *e) {
  if (alias(p,out,sizeof(*out))||alias(p,e,sizeof(*e))||overlap(out,sizeof(*out),e,sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  dml_cas_repack_info zero={0};
  if (!p||p->busy||!out||out->kept_packs||out->replaced_packs||out->new_packs||
      memcmp(&out->attempted,&zero.attempted,sizeof(out->attempted))||
      memcmp(&out->published,&zero.published,sizeof(out->published))||
      memcmp(&out->unknown,&zero.unknown,sizeof(out->unknown))||
      memcmp(&out->terminal,&zero.terminal,sizeof(out->terminal))||memcmp(&out->closed,&zero.closed,sizeof(out->closed)))
    return fail(e,DML_SERVICE_INVALID_ARGUMENT,"inactive plan and zero info required");
  *out=p->info; dml_service_error_clear(e); return DML_SERVICE_OK;
}
