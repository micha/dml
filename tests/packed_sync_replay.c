/* One public driver C API call per replay step. Repository/file fixtures are
 * supplied independently and opened outside the observed driver steps. */
#include <dml/sync.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "packed_sync_cases.h"
int main(int argc,char **argv) {
  if(argc==4&&!strcmp(argv[1],"fixture")) {
    dml_repo *repo=NULL; dml_txn *txn=NULL; dml_repo_options options={.create=true,.map_size=32u<<20};
    dml_status status=dml_repo_open(argv[2],&options,&repo,NULL);
    if(!status)status=dml_txn_begin(repo,DML_TXN_WRITE,&txn,NULL);
    if(!status)status=dml_txn_import_frames_file(txn,argv[3],NULL);
    if(!status)status=dml_txn_commit(&txn,NULL);
    dml_txn_abort(&txn); if(repo)dml_repo_close(&repo,NULL); return status?2:0;
  }
  if(argc<6)return 2;
  dml_buffer intent=packed_load(argv[3]),caps=packed_load(argv[4]),candidate={0},catalog={0};
  char catalog_path[32768];
  int cn=snprintf(catalog_path,sizeof(catalog_path),"%s/snapshot.json",argv[1]); if(cn<0||(size_t)cn>=sizeof(catalog_path))return 2;
  FILE *catalog_file=fopen(catalog_path,"rb"); if(catalog_file) { fclose(catalog_file); catalog=packed_load(catalog_path); }
  dml_repo *repo=NULL; if(dml_repo_open_readonly(argv[2],&repo,NULL)!=DML_OK)return 2;
  dml_sync *sync=NULL; char directory[32768];
  int n=snprintf(directory,sizeof(directory),"%s/data",argv[1]); if(n<0||(size_t)n>=sizeof(directory))return 2;
  for(int i=5;i<argc;i++) {
    const char *op=argv[i]; dml_service_code code=DML_SERVICE_OK; dml_service_error error={0}; dml_sync_action action={0};
    if(!strcmp(op,"create")||!strcmp(op,"create_repo")||!strcmp(op,"create_budget0")) {
      dml_sync_options options={.intent={intent.data,intent.len},.directory=directory,.scratch_parent=argv[1],.repository=repo,
        .protocol=!strcmp(op,"create_repo")?DML_ENDPOINT_SSH:DML_ENDPOINT_CAS_STORE,
        .bounded_budget=!strcmp(op,"create_budget0"),.piece_budget=0};
      code=dml_sync_create(&options,&sync,&error);
    } else if(!strcmp(op,"next")) {
      code=dml_sync_next_action(sync,&action,&error);
      if(!code&&action.kind==DML_SYNC_ACTION_PUBLISH) {
        free(candidate.data); candidate=(dml_buffer){0}; candidate.data=malloc(action.metadata.len); if(!candidate.data)return 2;
        candidate.len=action.metadata.len; memcpy(candidate.data,action.metadata.data,candidate.len);
      }
    } else if(!strcmp(op,"destroy")) { dml_sync_destroy(sync); sync=NULL; }
    else {
      const char *colon=strchr(op,':'); if(!colon)return 2;
      size_t length=(size_t)(colon-op); dml_sync_event event={.sequence=strtoull(colon+1,NULL,10)}; bool flag=true;
#define OP(s) (length==strlen(s)&&!memcmp(op,s,length))
      if(OP("caps")||OP("badcaps")) {
        static const char bad[]="{\"protocol\":\"dml-remote-adapter-v1\",\"mode\":\"cas-store\",\"identity\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\",\"checksum\":\"sha256\",\"limits\":{\"object_max\":2147483648,\"metadata_max\":1048576,\"batch_max\":256},\"features\":[\"head_batch\"]}";
        event.kind=DML_SYNC_EVENT_CAPABILITIES; event.bytes=OP("caps")?(dml_bytes){caps.data,caps.len}:(dml_bytes){(const uint8_t *)bad,sizeof(bad)-1};
      } else if(OP("absent")||OP("rejected"))event.kind=DML_SYNC_EVENT_NOT_FOUND;
      else if(OP("found"))event.kind=DML_SYNC_EVENT_FOUND;
      else if(OP("snapshot")||OP("latest")||OP("malformed")||OP("catalog")) {
        event.kind=DML_SYNC_EVENT_METADATA;
        if(OP("catalog")) { event.bytes=(dml_bytes){catalog.data,catalog.len}; event.etag=(dml_bytes){(const uint8_t *)"\"catalog\"",9}; }
        if(OP("latest")) { event.bytes=(dml_bytes){candidate.data,candidate.len}; event.etag=(dml_bytes){(const uint8_t *)"\"latest\"",8}; }
        if(OP("malformed")) { event.bytes=(dml_bytes){(const uint8_t *)"{}",2}; event.etag=(dml_bytes){(const uint8_t *)"\"bad\"",5}; }
      } else if(OP("attempt"))event.kind=DML_SYNC_EVENT_ATTEMPT;
      else if(OP("created")||OP("existing")||OP("complete")||OP("published")) { event.kind=DML_SYNC_EVENT_COMPLETE; event.created=OP("created"); }
      else if(OP("available")||OP("missing")||OP("wrongcount")) {
        event.kind=DML_SYNC_EVENT_AVAILABLE; flag=!OP("missing"); event.available=&flag; event.count=OP("wrongcount")?0:1;
      } else if(OP("failure")||OP("fetch_absent")) { event.kind=DML_SYNC_EVENT_FAILURE; event.failure=OP("fetch_absent")?DML_SERVICE_NOT_FOUND:DML_SERVICE_TRANSPORT_ERROR; }
      else if(OP("cancel"))event.kind=DML_SYNC_EVENT_CANCEL;
      else if(OP("closed")||OP("badclose")) { event.kind=DML_SYNC_EVENT_CLOSED; event.close_ack=event.eof=event.exit_ok=!OP("badclose"); event.reaped=true; }
      else if(OP("finish"))event.kind=DML_SYNC_EVENT_FINISH;
      else if(OP("integrated"))event.kind=DML_SYNC_EVENT_INTEGRATED;
      else return 2;
      code=dml_sync_accept_event(sync,&event,&error);
    }
    if(code&&getenv("DML_PACKED_REPLAY_TRACE"))fprintf(stderr,"%s: %s/%s\n",op,error.stage,error.detail);
    packed_observation(op,code,&action);
  }
  dml_buffer_free(&intent); dml_buffer_free(&caps); dml_buffer_free(&candidate); dml_buffer_free(&catalog);
  if(sync)return 2;
  return dml_repo_close(&repo,NULL)==DML_OK?0:2;
}
