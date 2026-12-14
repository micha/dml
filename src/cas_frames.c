#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64
#include "cas_internal.h"
#include "cas_pack_internal.h"
#include "repo_internal.h"
#include "repo_storage.h"
#include "dml/transfer.h"
#include "encoding.h"
#include "service_internal.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef DML_CAS_TEST_ALLOCATOR
extern void *dml_cas_test_malloc(size_t);
#define malloc dml_cas_test_malloc
#endif
#ifdef _WIN32
#include <io.h>
#define frame_sync _commit
#define frame_fileno _fileno
#else
#include <unistd.h>
#define frame_sync fsync
#define frame_fileno fileno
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
#define FRAME_LIMIT ((16u<<20)+24u)
#define BYTE_LIMIT (UINT64_C(1)<<40)
static bool overlap(const void *a,size_t an,const void *b,size_t bn) {
  if (!a||!b||!an||!bn) return false;
  uintptr_t x=(uintptr_t)a,y=(uintptr_t)b; return x<=y?y-x<an:x-y<bn;
}
static dml_service_code fail(dml_service_error *e,dml_service_code c,const char *s) {
  return dml_service_fail(e,c,c==DML_SERVICE_RESOURCE_ERROR?DML_OUT_OF_MEMORY:
      c==DML_SERVICE_INTEGRITY_ERROR?DML_INTEGRITY_ERROR:DML_OK,0,"cas.frames",s);
}
static dml_service_code io(dml_service_error *e,const char *s) {
  return dml_service_fail(e,DML_SERVICE_RESOURCE_ERROR,DML_STORAGE_ERROR,errno,"cas.frames",s);
}
static dml_service_code native(dml_status status,const dml_error *cause,dml_service_error *e) {
  return status?dml_service_from_core(e,cause,"cas.frames",true):DML_SERVICE_OK;
}
static char *body_path(const dml_cas_catalog *c,const uint8_t digest[32]) {
  char *base=dml_cas_private_object_path(c->graph.directory,digest);
  if (!base) return NULL;
  size_t n=strlen(base); char *out=malloc(n+6);
  if (out) { memcpy(out,base,n); memcpy(out+n,".pack",6); }
  free(base); return out;
}
dml_service_code dml_cas_catalog_add_pack(dml_cas_catalog *c,
    const dml_cas_pack_info *pack,const char *source,dml_service_error *e) {
  char *path=dml_cas_private_join(c->graph.directory,"local.idx");
  dml_service_code code=path?DML_SERVICE_OK:fail(e,DML_SERVICE_RESOURCE_ERROR,"local index path allocation failed");
  FILE *input=NULL,*output=NULL; bool owned=false;
  if (!code) { input=fopen(source,"rb"); if (!input) code=io(e,"opening saved pack tail failed"); }
#ifdef _WIN32
  if (!code && _fseeki64(input,(int64_t)pack->index_offset,SEEK_SET)) code=io(e,"seeking saved pack tail failed");
#else
  if (!code && fseeko(input,(off_t)pack->index_offset,SEEK_SET)) code=io(e,"seeking saved pack tail failed");
#endif
  if (!code) { output=fopen(path,"wbx"); if (!output) code=io(e,"creating saved pack tail failed"); else owned=true; }
  uint64_t remaining=pack->size-pack->index_offset; uint8_t block[65536];
  while (!code && remaining) {
    size_t n=remaining>sizeof(block)?sizeof(block):(size_t)remaining;
    if (fread(block,1,n,input)!=n) code=io(e,"reading saved pack tail failed");
    if (!code&&fwrite(block,1,n,output)!=n) code=io(e,"writing saved pack tail failed");
    remaining-=n;
  }
  if (input&&fclose(input)&&!code) code=io(e,"closing saved pack input failed");
  if (output&&fclose(output)&&!code) code=io(e,"closing saved pack tail failed");
  dml_cas_pack_index *index=NULL;
  if (!code) code=dml_cas_pack_index_open(path,pack,c->parent,&index,e);
  if (!code) code=dml_cas_catalog_index(c,pack,index,e);
  dml_cas_pack_index_close(index);
  if (owned) dml_cas_private_remove(path,false,&code,e);
  free(path); return code;
}
dml_service_code dml_cas_catalog_body(dml_cas_catalog *c,
    const dml_cas_pack_info *pack,dml_cas_fetch_fn fetch,void *context,
    dml_cas_pack_info *complete,char **out,dml_service_error *e) {
  if (!c || !pack || !fetch || !complete || !out || *out)
    return fail(e,DML_SERVICE_INVALID_ARGUMENT,"catalog, pack, fetch and fresh outputs required");
  uint8_t key[33]={'b'}; memcpy(key+1,pack->sha256,32);
  dml_cas_pack_info info={0}; bool found=false;
  dml_service_code code=dml_graph_get(&c->graph,key,sizeof(key),&info,sizeof(info),&found,e);
  char *path=body_path(c,pack->sha256);
  if (!code && !path) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"pack path allocation failed");
  if (!code) code=dml_graph_flush(&c->graph,e);
  if (!code && !found) {
    code=fetch(context,pack->sha256,pack->size,false,0,0,path,e);
    if (code==DML_SERVICE_NOT_FOUND) code=fail(e,DML_SERVICE_INTEGRITY_ERROR,"catalogued pack body is missing");
  }
  if (!code && !found) code=dml_cas_pack_complete_descriptor(path,pack,&info,e);
  if (!code && !found) code=dml_cas_pack_validate(path,&info,c->parent,e);
  if (!code && !found) code=dml_graph_put(&c->graph,key,sizeof(key),&info,sizeof(info),e);
  if (!code) code=dml_graph_flush(&c->graph,e);
  if (code) { if (!found) dml_cas_private_remove(path,false,&code,e); free(path); }
  else { *complete=info; *out=path; }
  return code;
}
typedef struct { dml_object_id id; dml_record_type type; uint8_t exit; } task;
typedef struct {
  dml_cas_catalog *catalog;
  dml_commit_graph graph;
  dml_repo *local;
  dml_txn *source;
  dml_cas_fetch_fn fetch;
  void *context;
  uint64_t pending,edges,count,bytes;
  bool exporting;
  FILE *output;
} walk;
static void ordinal(uint8_t key[9],uint64_t n) {
  key[0]='t'; for (unsigned i=0;i<8;i++) key[8-i]=(uint8_t)(n>>(i*8));
}
static void state_key(uint8_t key[18],const task *t) {
  key[0]='v'; key[1]=(uint8_t)t->type; memcpy(key+2,t->id.bytes,16);
}
static dml_service_code push(walk *w,task t,dml_service_error *e) {
  if (w->pending==DML_GRAPH_MAX_COUNT) return fail(e,DML_SERVICE_INVALID_BOUNDS,"closure stack bound");
  uint8_t key[9]; ordinal(key,w->pending);
  dml_service_code code=dml_graph_put(&w->graph,key,sizeof(key),&t,sizeof(t),e);
  if (!code) w->pending++;
  return code;
}
static dml_service_code pop(walk *w,task *t,dml_service_error *e) {
  uint8_t key[9]; ordinal(key,w->pending-1); bool found=false;
  dml_service_code code=dml_graph_get(&w->graph,key,sizeof(key),t,sizeof(*t),&found,e);
  if (!code && !found) code=fail(e,DML_SERVICE_INTEGRITY_ERROR,"closure stack row missing");
  if (!code) w->pending--;
  return code;
}
static dml_service_code compare_alternates(walk *w,const task *t,
    const dml_cas_member *selected,dml_bytes bytes,dml_service_error *e) {
  uint8_t key[50]={'d'},prefix[18]={'d'}; prefix[1]=(uint8_t)t->type;
  memcpy(prefix+2,t->id.bytes,16); memcpy(key,prefix,18); size_t length=18;
  dml_service_code code=DML_SERVICE_OK;
  while (!code) {
    dml_cas_member other={0}; bool found=false;
    code=dml_graph_scan(&w->catalog->graph,'d',key,&length,sizeof(key),&other,sizeof(other),&found,e);
    if (code || !found || memcmp(key,prefix,18)) break;
    if (!memcmp(other.pack.sha256,selected->pack.sha256,32)) continue;
    char *path=NULL; dml_cas_pack_info complete={0};
    code=dml_cas_catalog_body(w->catalog,&other.pack,w->fetch,w->context,&complete,&path,e);
    if (!code) code=dml_cas_pack_compare(path,&complete,&other.entry,bytes,e);
    free(path);
  }
  return code;
}
static dml_service_code frame(walk *w,const task *t,dml_buffer *out,bool *emit,dml_service_error *e) {
  dml_txn *txn=w->source; dml_error cause={0}; dml_status status=DML_NOT_FOUND;
  dml_bytes record={0}; bool own=false;
  if (!txn && w->local) { status=dml_txn_begin(w->local,DML_TXN_READ,&txn,&cause); own=!status; }
  if (txn) status=dml_txn_borrow_object(txn,t->type,&t->id,16u<<20,&record,&cause);
  dml_service_code code=DML_SERVICE_OK;
  if (!status) {
    /* Validate direct typed references and ERROR targets in this same snapshot. */
    status=dml_txn_validate_frame_dependencies(txn,record,&cause);
    if (!status) {
      out->data=malloc(record.len+24);
      if (!out->data) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"record frame allocation failed");
      else {
        out->len=record.len+24; memset(out->data,0,24);
        dml_write_u16_le(out->data,(uint16_t)t->type);
        dml_write_u32_le(out->data+4,(uint32_t)record.len);
        memcpy(out->data+8,t->id.bytes,16); memcpy(out->data+24,record.data,record.len);
      }
    }
  }
  if (own) dml_txn_abort(&txn);
  if (status && status!=DML_NOT_FOUND) return native(status,&cause,e);
  if (code) return code;
  dml_cas_member member={0}; bool present=false;
  if (w->exporting || status==DML_NOT_FOUND)
    code=dml_cas_catalog_member(w->catalog,t->type,&t->id,&member,&present,e);
  if (!code && w->exporting) {
    if (status) code=fail(e,DML_SERVICE_INTEGRITY_ERROR,"captured source closure is missing");
    else *emit=!present;
  } else if (!code && !status) *emit=false;
  else if (!code) {
    if (!present) code=fail(e,DML_SERVICE_INTEGRITY_ERROR,"reachable typed record absent from catalog");
    else {
      char *path=NULL; dml_cas_pack_info complete={0};
      code=dml_graph_flush(&w->graph,e);
      if (!code) code=dml_cas_catalog_body(w->catalog,&member.pack,w->fetch,w->context,&complete,&path,e);
      if (!code) code=dml_cas_pack_extract(path,&complete,&member.entry,out,e);
      if (!code) code=compare_alternates(w,t,&member,(dml_bytes){out->data,out->len},e);
      free(path); *emit=true;
    }
  }
  return code;
}
static dml_service_code seed_metadata(walk *w,dml_service_error *e) {
  dml_buffer bytes={0};
  dml_service_code code=dml_cas_snapshot_metadata(w->catalog->snapshot,&bytes,e);
  yyjson_doc *doc=!code?yyjson_read((char *)bytes.data,bytes.len,0):NULL;
  if (!code && !doc) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"root metadata allocation failed");
  const char *namespaces[]={"heads","tags"};
  for (size_t k=0; !code && k<2; k++) {
    yyjson_val *key,*value,*map=yyjson_obj_get(yyjson_doc_get_root(doc),namespaces[k]); size_t i,n;
    yyjson_obj_foreach(map,i,n,key,value) {
      (void)key; task t={.type=DML_REC_COMMIT};
      const char *s=yyjson_get_str(value);
      for (size_t j=0;j<16;j++) {
        unsigned a=s[j*2],b=s[j*2+1];
        t.id.bytes[j]=(uint8_t)((a<='9'?a-'0':a-'a'+10)*16+(b<='9'?b-'0':b-'a'+10));
      }
      code=push(w,t,e); if (code) break;
    }
  }
  yyjson_doc_free(doc); dml_buffer_free(&bytes); return code;
}
static dml_service_code traverse(walk *w,dml_service_error *e) {
  dml_service_code code=DML_SERVICE_OK;
  while (!code && w->pending) {
    task t={0}; code=pop(w,&t,e); uint8_t key[18],state=0; bool found=false;
    state_key(key,&t);
    if (!code) code=dml_graph_get(&w->graph,key,sizeof(key),&state,1,&found,e);
    if (!code && state==2) continue;
    if (!code && !t.exit && state==1) code=fail(e,DML_SERVICE_INTEGRITY_ERROR,"cycle in immutable closure");
    if (code) break;
    dml_buffer bytes={0}; bool emit=false;
    code=frame(w,&t,&bytes,&emit,e);
    if (!code && t.exit) {
      if (emit) {
        if (w->count==DML_GRAPH_MAX_COUNT || bytes.len>BYTE_LIMIT-w->bytes)
          code=fail(e,DML_SERVICE_INVALID_BOUNDS,"DMLF count or byte bound");
        if (!code && w->output && fwrite(bytes.data,1,bytes.len,w->output)!=bytes.len) code=io(e,"writing DMLF frame failed");
        if (!code) { w->count++; w->bytes+=bytes.len; }
      }
      state=2;
      if (!code) code=dml_graph_put(&w->graph,key,sizeof(key),&state,1,e);
    } else if (!code) {
      state=1; code=dml_graph_put(&w->graph,key,sizeof(key),&state,1,e);
      t.exit=1; if (!code) code=push(w,t,e);
      dml_dependency_cursor *cursor=NULL; dml_error cause={0};
      if (!code) code=native(dml_dependencies_open((dml_bytes){bytes.data+24,bytes.len-24},&cursor,&cause),&cause,e);
      while (!code) {
        task dep={0}; bool has=false;
        dml_status status=dml_dependencies_next(cursor,&has,&dep.type,&dep.id,&cause);
        code=native(status,&cause,e); if (code || !has) break;
        if (w->edges==DML_GRAPH_MAX_COUNT) { code=fail(e,DML_SERVICE_INVALID_BOUNDS,"closure edge bound"); break; }
        w->edges++; code=push(w,dep,e);
      }
      dml_dependencies_close(cursor);
    }
    dml_buffer_free(&bytes);
  }
  return code;
}
static dml_service_code frames(dml_cas_catalog *c,dml_repo *local,
    const dml_object_id *roots,size_t count,bool all_roots,bool exporting,
    dml_cas_fetch_fn fetch,void *context,const char *path,dml_service_error *e) {
  if (!c || !path || !*path || (count && !roots) || count>DML_REF_BATCH_MAX || (exporting && !local))
    return fail(e,DML_SERVICE_INVALID_ARGUMENT,"catalog, roots, source and fresh DMLF path required");
  walk w={.catalog=c,.local=local,.fetch=fetch,.context=context,.exporting=exporting,.bytes=16};
  dml_service_code code=dml_graph_open_at(&w.graph,c->parent,".dml-cas-walk-",e);
  dml_error cause={0}; bool owned=false;
  if (!code && exporting) code=native(dml_txn_begin(local,DML_TXN_READ,&w.source,&cause),&cause,e);
  if (!code) { w.output=fopen(path,"wbx"); if (!w.output) code=io(e,"creating DMLF failed"); else owned=true; }
  uint8_t header[16]={'D','M','L','F',1,0,0,0};
  if (!code && fwrite(header,1,16,w.output)!=16) code=io(e,"writing DMLF header failed");
  for (size_t i=0; !code && i<count; i++) code=push(&w,(task){.id=roots[i],.type=DML_REC_COMMIT},e);
  if (!code && all_roots) code=seed_metadata(&w,e);
  if (!code) code=traverse(&w,e);
  dml_txn_abort(&w.source);
  if (!code) {
    dml_write_u64_le(header+8,w.count);
    if (fseek(w.output,0,SEEK_SET) || fwrite(header,1,16,w.output)!=16 || fflush(w.output) || frame_sync(frame_fileno(w.output)))
      code=io(e,"finalizing DMLF failed");
  }
  if (w.output && fclose(w.output) && !code) code=io(e,"closing DMLF failed");
  int cleanup=dml_graph_close(&w.graph,e);
  if (cleanup && !code) code=dml_service_fail(e,DML_SERVICE_RESOURCE_ERROR,DML_STORAGE_ERROR,cleanup,"cas.frames","walk cleanup failed");
  if (code && owned) dml_cas_private_remove(path,false,&code,e);
  if (!code) dml_service_error_clear(e);
  return code;
}
dml_service_code dml_cas_source_validate(dml_txn *txn,
    const dml_object_id *roots,size_t count,const char *parent,dml_service_error *e) {
  if (overlap(txn,txn?sizeof(*txn):0,e,sizeof(*e)) ||
      overlap(roots,count<=DML_REF_BATCH_MAX?count*sizeof(*roots):0,e,sizeof(*e)) ||
      overlap(parent,parent?strlen(parent)+1:0,e,sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!dml_txn_is_read(txn)) return dml_service_fail(e,DML_SERVICE_CORE_ERROR,DML_INVALID_STATE,0,"cas.source","live caller-owned READ transaction required");
  if (count>DML_REF_BATCH_MAX) return fail(e,DML_SERVICE_INVALID_BOUNDS,"source root count exceeds 256");
  if ((count&&!roots)||(parent&&!*parent)) return fail(e,DML_SERVICE_INVALID_ARGUMENT,"valid roots and scratch parent required");
  for (size_t i=0;i<count;i++) for (size_t j=0;j<i;j++)
    if (!memcmp(roots[i].bytes,roots[j].bytes,16)) return fail(e,DML_SERVICE_INVALID_ARGUMENT,"source roots must be unique");
  if (!count) { dml_service_error_clear(e); return DML_SERVICE_OK; }
  dml_service_code code=DML_SERVICE_OK;
  dml_cas_catalog catalog={0};
  walk w={.catalog=&catalog,.source=txn,.exporting=true,.bytes=16};
  code=dml_graph_open_at(&catalog.graph,parent,".dml-cas-source-",e);
  if (!code) code=dml_graph_open_at(&w.graph,parent,".dml-cas-source-walk-",e);
  for (size_t i=0; !code && i<count; i++) code=push(&w,(task){.id=roots[i],.type=DML_REC_COMMIT},e);
  if (!code) code=traverse(&w,e);
  int cleanup=dml_graph_close(&w.graph,e);
  if (cleanup && !code) code=dml_service_fail(e,DML_SERVICE_RESOURCE_ERROR,DML_STORAGE_ERROR,cleanup,"cas.source","walk cleanup failed");
  cleanup=dml_graph_close(&catalog.graph,e);
  if (cleanup && !code) code=dml_service_fail(e,DML_SERVICE_RESOURCE_ERROR,DML_STORAGE_ERROR,cleanup,"cas.source","source scratch cleanup failed");
  return code;
}
dml_service_code dml_cas_catalog_frames(dml_cas_catalog *c,dml_repo *local,
    const dml_object_id *roots,size_t count,bool all_roots,dml_cas_fetch_fn fetch,
    void *context,const char *path,dml_service_error *e) {
  return frames(c,local,roots,count,all_roots,false,fetch,context,path,e);
}
dml_service_code dml_cas_catalog_source_frames(dml_cas_catalog *c,dml_repo *source,
    const dml_object_id *roots,size_t count,const char *path,dml_service_error *e) {
  return frames(c,source,roots,count,false,true,NULL,NULL,path,e);
}
dml_service_code dml_cas_catalog_validate_deep(dml_cas_catalog *c,
    dml_cas_fetch_fn fetch,void *context,size_t map_size,dml_service_error *e) {
  dml_service_code code=DML_SERVICE_OK;
  for (size_t i=0; !code && i<dml_cas_snapshot_pack_count(c->snapshot); i++) {
    dml_cas_pack_info pack={0},complete={0}; char *path=NULL;
    code=dml_cas_snapshot_pack(c->snapshot,i,&pack,e);
    if (!code) code=dml_cas_catalog_body(c,&pack,fetch,context,&complete,&path,e);
    free(path);
  }
  char *path=dml_cas_private_join(c->graph.directory,"closure.dmlf");
  char *repository=dml_cas_private_join(c->graph.directory,"repository");
  if (!code && (!path || !repository)) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"deep paths allocation failed");
  if (!code) code=dml_cas_catalog_frames(c,NULL,NULL,0,true,fetch,context,path,e);
  dml_repo *repo=NULL; dml_txn *txn=NULL; dml_error cause={0}; bool repo_owned=false;
  if (!code) {
    dml_repo_options options={.create=true,.map_size=map_size}; repo_owned=true;
    code=native(dml_repo_open(repository,&options,&repo,&cause),&cause,e);
  }
  if (!code) code=native(dml_txn_begin(repo,DML_TXN_WRITE,&txn,&cause),&cause,e);
  if (!code) code=native(dml_txn_import_frames_file(txn,path,&cause),&cause,e);
  /* Validation never commits or retains an otherwise unreachable record. */
  dml_txn_abort(&txn);
  if (repo) { dml_status status=dml_repo_close(&repo,&cause); if (!code) code=native(status,&cause,e); }
  if (repo_owned) dml_cas_private_clean(repository,&code,e);
  dml_cas_private_remove(path,false,&code,e); free(path); free(repository);
  return code;
}
