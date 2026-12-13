/* Public installed-C M22 consumer. Typed host IO, no Python or private headers. */
#include <dml/dml.h>
#include <dml/sync.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#ifdef _WIN32
#include <direct.h>
#define make_dir(p) _mkdir(p)
#else
#include <sys/stat.h>
#define make_dir(p) mkdir(p,0700)
#endif
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"sync-driver:%d: %s\n",__LINE__,#x); exit(1); } } while (0)
#define OK(x) CHECK((x)==DML_OK)
#ifdef DML_DRIVER_TEST_ALLOCATOR
static long fail_after = -1;
static size_t allocation_count;
static bool fail_acknowledge;
dml_service_code dml_driver_test_acknowledge(dml_operation_handle *saved, dml_service_error *e) {
  if (!fail_acknowledge) return dml_operation_acknowledge(saved, e);
  memset(e, 0, sizeof(*e));
  e->code = DML_SERVICE_RESOURCE_ERROR;
  return DML_SERVICE_RESOURCE_ERROR;
}
void *dml_driver_test_malloc(size_t size) {
  size_t call = allocation_count++;
  return fail_after >= 0 && call == (size_t)fail_after ? NULL : malloc(size);
}
#endif
static dml_service_error error;
#define SERVICE(x) do { dml_service_code c=(x); if(c) { fprintf(stderr,"sync-driver:%d: %s: %s (%s)\n",__LINE__,#x,dml_service_code_name(c),error.detail); exit(1); } } while(0)
#define HASH "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
static const char caps_repo[] = "{\"batch_max\":256,\"count_max\":16777216,\"features\":[\"has_batch\",\"list_heads\",\"push_receipts\",\"atomic_batch\"],\"identity\":\"" HASH "\",\"inventory_scope\":\"typed-sha256\",\"manifest_max\":2147483648,\"piece_max\":16777240,\"profile\":\"dml-incremental-sync-v1\",\"ref_kinds\":[\"head\",\"tag\"],\"total_max\":1099511627776}";
static const char caps_cas[] = "{\"checksum\":\"sha256\",\"features\":[\"head_batch\"],\"identity\":\"" HASH "\",\"limits\":{\"batch_max\":256,\"metadata_max\":1048576,\"object_max\":2147483648},\"mode\":\"cas-store\",\"protocol\":\"dml-remote-adapter-v1\"}";
static dml_bytes bytes(const char *s) { return (dml_bytes){(const uint8_t *)s,strlen(s)}; }
static void path(char out[4096],const char *parent,const char *name) {
  CHECK(snprintf(out,4096,"%s/%s",parent,name)>0);
}
static void hex(const uint8_t *b,size_t n,char *out) {
  const char *digits="0123456789abcdef";
  for(size_t i=0;i<n;i++){out[i*2]=digits[b[i]>>4];out[i*2+1]=digits[b[i]&15];} out[n*2]=0;
}
static dml_object_id put(dml_txn *tx,dml_object_input in) {
  dml_buffer packed={0};dml_object_id id;
  OK(dml_object_encode(&in,&packed,NULL));OK(dml_txn_put_object(tx,in.type,packed.data,packed.len,&id,NULL));
  dml_buffer_free(&packed);return id;
}
static dml_sync_action next(dml_sync *h) {
  dml_sync_action a={0}; SERVICE(dml_sync_next_action(h,&a,&error)); return a;
}
static void event(dml_sync *h,dml_sync_action a,dml_sync_event_kind kind) {
  dml_sync_event e={.kind=kind,.sequence=a.sequence};SERVICE(dml_sync_accept_event(h,&e,&error));
}
static void close_session(dml_sync *h,dml_sync_action a,bool clean) {
  dml_sync_event e={.kind=DML_SYNC_EVENT_CLOSED,.sequence=a.sequence,.close_ack=clean,.eof=clean,.exit_ok=clean,.reaped=true};
  SERVICE(dml_sync_accept_event(h,&e,&error));event(h,a,DML_SYNC_EVENT_FINISH);
}
static dml_buffer make_intent(const dml_capture_result *captured) {
  const dml_manifest_info *m=&captured->union_manifest;
  char root[2][33],stream[65],digest[65],pstream[2][65],pdigest[2][65],text[8192];
  for(size_t i=0;i<2;i++){hex(m->roots[i].bytes,16,root[i]);hex(captured->per_root[i].stream_sha256,32,pstream[i]);hex(captured->per_root[i].manifest_sha256,32,pdigest[i]);}
  hex(m->stream_sha256,32,stream);hex(m->manifest_sha256,32,digest);
  snprintf(text,sizeof(text),"{\"profile\":\"dml-sync-operation-v1\",\"version\":1,\"action\":\"push\",\"target\":{\"backend\":\"plugin\",\"label\":\"x\"},\"operation_id\":\"native-driver\",\"updates\":[{\"kind\":\"head\",\"name\":\"a\",\"op\":\"put\",\"expected\":null,\"target\":\"%s\"},{\"kind\":\"head\",\"name\":\"b\",\"op\":\"put\",\"expected\":null,\"target\":\"%s\"}],\"roots\":[\"%s\",\"%s\"],\"pointers\":[{\"ref_kind\":\"head\",\"root\":\"%s\",\"stream_sha256\":\"%s\",\"manifest_sha256\":\"%s\"},{\"ref_kind\":\"head\",\"root\":\"%s\",\"stream_sha256\":\"%s\",\"manifest_sha256\":\"%s\"}],\"stream_sha256\":\"%s\",\"manifest_sha256\":\"%s\",\"local\":null}",root[0],root[1],root[0],root[1],root[0],pstream[0],pdigest[0],root[1],pstream[1],pdigest[1],stream,digest);
  dml_buffer out={0}; SERVICE(dml_operation_canonicalize(DML_OPERATION_INTENT,bytes(text),false,&out,&error));return out;
}
static dml_service_code no_fetch(void *ctx,dml_cas_object object,const uint8_t digest[32],uint64_t size,const char *dest,dml_service_error *e) {
  (void)ctx;(void)object;(void)digest;(void)size;(void)dest;(void)e;CHECK(false);return DML_SERVICE_NOT_FOUND;
}
static void full_push(const char *data,const char *scratch,dml_buffer intent,bool cas,bool bad_close,bool cancel,dml_service_code rejected) {
  dml_sync_options o={.intent={intent.data,intent.len},.directory=data,.scratch_parent=scratch,
    .protocol=cas?DML_ENDPOINT_CAS_STORE:DML_ENDPOINT_SSH};
  dml_sync *h=NULL;SERVICE(dml_sync_create(&o,&h,&error));
  size_t piece_probes=0,staged=0;bool validated=!cas,attempted=false,ready=false;
  for(size_t step=0;step<2000;step++) {
    dml_sync_action a=next(h);CHECK(a.sequence&&a.count<=256);
    dml_sync_action repeat=next(h);CHECK(repeat.sequence==a.sequence&&repeat.kind==a.kind);
    /* Wrong progress/action-event never advances the pending action. */
    dml_sync_event wrong={.kind=DML_SYNC_EVENT_COMPLETE,.sequence=a.sequence+1};
    CHECK(dml_sync_accept_event(h,&wrong,&error)==DML_SERVICE_INVALID_ARGUMENT);
    switch(a.kind) {
      case DML_SYNC_ACTION_NEGOTIATE:{
        dml_sync_event e={.kind=DML_SYNC_EVENT_CAPABILITIES,.sequence=a.sequence,.bytes=bytes(cas?caps_cas:caps_repo)};
        SERVICE(dml_sync_accept_event(h,&e,&error));break;}
      case DML_SYNC_ACTION_LOOKUP:event(h,a,DML_SYNC_EVENT_NOT_FOUND);break;
      case DML_SYNC_ACTION_SNAPSHOT:{
        dml_sync_event e={.kind=DML_SYNC_EVENT_METADATA,.sequence=a.sequence};
        SERVICE(dml_sync_accept_event(h,&e,&error));break;}
      case DML_SYNC_ACTION_VALIDATE_RETAINED:
        CHECK(a.snapshot);SERVICE(dml_cas_snapshot_validate(a.snapshot,no_fetch,NULL,NULL,scratch,32u<<20,&error));
        validated=true;event(h,a,DML_SYNC_EVENT_COMPLETE);break;
      case DML_SYNC_ACTION_PREFLIGHT:event(h,a,DML_SYNC_EVENT_COMPLETE);break;
      case DML_SYNC_ACTION_PROBE:{
        bool available[256]={0}; if(a.object==DML_CAS_PIECE){piece_probes++;CHECK(a.count>0);}
        dml_sync_event e={.kind=DML_SYNC_EVENT_AVAILABLE,.sequence=a.sequence,.available=available,.count=a.count};
        SERVICE(dml_sync_accept_event(h,&e,&error));break;}
      case DML_SYNC_ACTION_STAGE:CHECK(validated&&a.count==1&&a.path);staged++;event(h,a,DML_SYNC_EVENT_COMPLETE);break;
      case DML_SYNC_ACTION_INVENTORY:event(h,a,DML_SYNC_EVENT_COMPLETE);break;
      case DML_SYNC_ACTION_PUBLISH:
        CHECK(validated&&piece_probes==2&&staged>=303);
        CHECK(dml_sync_accept_event(h,&(dml_sync_event){.kind=DML_SYNC_EVENT_COMPLETE,.sequence=a.sequence},&error)==DML_SERVICE_INVALID_ARGUMENT);
        event(h,a,DML_SYNC_EVENT_ATTEMPT);attempted=true;
        if(cancel)event(h,a,DML_SYNC_EVENT_CANCEL);
        else if(rejected){
          dml_sync_event rejection={.kind=DML_SYNC_EVENT_NOT_FOUND,.sequence=a.sequence,.failure=rejected};
          SERVICE(dml_sync_accept_event(h,&rejection,&error));
        }else event(h,a,DML_SYNC_EVENT_COMPLETE);
        break;
      case DML_SYNC_ACTION_CLOSE:close_session(h,a,!bad_close&&!cancel);break;
      case DML_SYNC_ACTION_LOCAL_READY:
        CHECK(!bad_close&&!cancel&&attempted&&a.acknowledged&&a.outcome==DML_SYNC_ACKNOWLEDGED);
        ready=true;event(h,a,DML_SYNC_EVENT_INTEGRATED);break;
      case DML_SYNC_ACTION_DONE:
        CHECK((bad_close||cancel)?(!ready&&a.outcome==DML_SYNC_UNKNOWN&&a.failure):
          rejected?(!ready&&a.outcome==DML_SYNC_REJECTED&&a.failure==rejected):(ready&&!a.failure));
        dml_sync_destroy(h);return;
      default:CHECK(false);
    }
  }
  CHECK(false);
}
static void copy_file(const char *source,const char *destination) {
  FILE *in=fopen(source,"rb"),*out=fopen(destination,"wb");CHECK(in&&out);
  unsigned char block[65536];size_t n;
  while((n=fread(block,1,sizeof(block),in)))CHECK(fwrite(block,1,n,out)==n);
  CHECK(!ferror(in));CHECK(!fclose(in)&&!fclose(out));
}
static void fetch_and_pause(const char *source,const char *scratch,const dml_manifest_info *info) {
  char digest[65],name[80],manifest[4096],destination[4096],pieces[4096];
  hex(info->manifest_sha256,32,digest);snprintf(name,sizeof(name),"manifests/%s",digest);path(manifest,source,name);
  path(destination,scratch,"fetch-data");CHECK(!make_dir(destination));path(pieces,destination,"pieces");CHECK(!make_dir(pieces));
  dml_sync_options o={.directory=destination,.scratch_parent=scratch,.manifest_path=manifest,.transfer_only=true,
    .bounded_budget=true,.piece_budget=2,.verify_source=true};
  size_t received=0,probed=0;bool paused=false;
  for(int attempt=0;attempt<2;attempt++){
    dml_sync *h=NULL;SERVICE(dml_sync_create(&o,&h,&error));
    for(size_t step=0;step<1000;step++){
      dml_sync_action a=next(h);CHECK(a.count<=256);
      if(a.kind==DML_SYNC_ACTION_GET_PIECE){
        char piece[65],relative[80],from[4096];hex(a.rows[0].sha256,32,piece);
        snprintf(relative,sizeof(relative),"pieces/%s",piece);path(from,source,relative);copy_file(from,a.path);
        received++;event(h,a,DML_SYNC_EVENT_COMPLETE);
      }else if(a.kind==DML_SYNC_ACTION_PROBE){
        bool flags[256];for(size_t i=0;i<a.count;i++)flags[i]=true;
        dml_sync_event e={.kind=DML_SYNC_EVENT_AVAILABLE,.sequence=a.sequence,.available=flags,.count=a.count};
        SERVICE(dml_sync_accept_event(h,&e,&error));probed++;
      }else if(a.kind==DML_SYNC_ACTION_PAUSED){CHECK(attempt==0&&received==2);paused=true;break;}
      else if(a.kind==DML_SYNC_ACTION_DONE){CHECK(attempt==1&&received==302&&probed==3);break;}
      else CHECK(false);
    }
    dml_sync_destroy(h);o.bounded_budget=false;
  }
  CHECK(paused);
  dml_manifest *m=NULL;SERVICE(dml_manifest_open(manifest,info->manifest_sha256,&m,&error));
  char stream[4096];path(stream,scratch,"fetched.dmll");SERVICE(dml_manifest_assemble(m,destination,stream,scratch,&error));
  dml_manifest_close(m);
}
static dml_buffer canonical(const char *text) {
  dml_buffer out={0};dml_structured_options options={DML_OPERATION_MAX_SIZE,DML_OPERATION_MAX_SIZE,false};
  SERVICE(dml_structured_canonicalize(bytes(text),&options,&out,&error));return out;
}
static void selection_sessions(const char *data,const char *scratch,const dml_capture_result *capture) {
  char root[2][33],stream[65],manifest[65],ps[2][65],pm[2][65],text[8192];
  for(size_t i=0;i<2;i++){hex(capture->union_manifest.roots[i].bytes,16,root[i]);hex(capture->per_root[i].stream_sha256,32,ps[i]);hex(capture->per_root[i].manifest_sha256,32,pm[i]);}
  hex(capture->union_manifest.stream_sha256,32,stream);hex(capture->union_manifest.manifest_sha256,32,manifest);
  snprintf(text,sizeof(text),"{\"op\":\"select_batch\",\"updates\":[{\"kind\":\"head\",\"name\":\"a\",\"op\":\"put\",\"expected\":null,\"target\":\"%s\"},{\"kind\":\"head\",\"name\":\"b\",\"op\":\"put\",\"expected\":null,\"target\":\"%s\"}]}",root[0],root[1]);
  dml_buffer request=canonical(text);
  snprintf(text,sizeof(text),"{\"profile\":\"dml-cas-typed-refs-v1\",\"version\":1,\"inventory_scope\":\"typed-sha256\",\"heads\":{\"a\":{\"ref_kind\":\"head\",\"root\":\"%s\",\"stream_sha256\":\"%s\",\"manifest_sha256\":\"%s\"},\"b\":{\"ref_kind\":\"head\",\"root\":\"%s\",\"stream_sha256\":\"%s\",\"manifest_sha256\":\"%s\"}},\"tags\":{},\"receipts\":{}}",root[0],ps[0],pm[0],root[1],ps[1],pm[1]);
  dml_buffer metadata=canonical(text);
  snprintf(text,sizeof(text),"{\"roots\":[\"%s\",\"%s\"],\"pointers\":[{\"ref_kind\":\"head\",\"root\":\"%s\",\"stream_sha256\":\"%s\",\"manifest_sha256\":\"%s\"},{\"ref_kind\":\"head\",\"root\":\"%s\",\"stream_sha256\":\"%s\",\"manifest_sha256\":\"%s\"}],\"stream_sha256\":\"%s\",\"manifest_sha256\":\"%s\"}",root[0],root[1],root[0],ps[0],pm[0],root[1],ps[1],pm[1],stream,manifest);
  dml_buffer expected=canonical(text);
  for(int cas=0;cas<2;cas++){
    dml_sync_options options={.directory=data,.scratch_parent=scratch,.select_only=true,
      .selection={request.data,request.len},.target=bytes("{\"backend\":\"plugin\",\"label\":\"x\"}"),
      .protocol=cas?DML_ENDPOINT_CAS_STORE:DML_ENDPOINT_SSH};
    dml_sync *h=NULL;SERVICE(dml_sync_create(&options,&h,&error));
    bool selected=false;
    for(size_t step=0;step<100;step++){
      dml_sync_action a=next(h);
      if(a.kind==DML_SYNC_ACTION_NEGOTIATE){
        dml_sync_event e={.kind=DML_SYNC_EVENT_CAPABILITIES,.sequence=a.sequence,.bytes=bytes(cas?caps_cas:caps_repo)};
        if(cas){e.bytes=bytes(caps_repo);CHECK(dml_sync_accept_event(h,&e,&error)==DML_SERVICE_UNSUPPORTED_PROFILE);e.bytes=bytes(caps_cas);}
        SERVICE(dml_sync_accept_event(h,&e,&error));
      }else if(a.kind==DML_SYNC_ACTION_SNAPSHOT){
        dml_sync_event e={.kind=DML_SYNC_EVENT_METADATA,.sequence=a.sequence,.bytes={metadata.data,metadata.len},.etag=bytes("\"original\"")};SERVICE(dml_sync_accept_event(h,&e,&error));
      }else if(a.kind==DML_SYNC_ACTION_SELECT){
        CHECK(a.selection.len==request.len&&!memcmp(a.selection.data,request.data,request.len));
        if(cas){
          CHECK(a.etag.len==10&&!memcmp(a.etag.data,"\"original\"",10));
          dml_sync_event newer={.kind=DML_SYNC_EVENT_METADATA,.sequence=a.sequence,.bytes={metadata.data,metadata.len},.etag=bytes("\"newer\"")};
          CHECK(dml_sync_accept_event(h,&newer,&error)==DML_SERVICE_INVALID_ARGUMENT);
#ifdef DML_DRIVER_TEST_ALLOCATOR
          bool completed=false;
          for(long position=0;position<100;position++){
            allocation_count=0;fail_after=position;
            dml_service_code code=dml_sync_accept_event(h,&(dml_sync_event){.kind=DML_SYNC_EVENT_COMPLETE,.sequence=a.sequence},&error);
            fail_after=-1;
            if(code==DML_SERVICE_OK){completed=true;break;}
            CHECK(code==DML_SERVICE_RESOURCE_ERROR&&next(h).kind==DML_SYNC_ACTION_SELECT);
          }
          CHECK(completed);
#else
          event(h,a,DML_SYNC_EVENT_COMPLETE);
#endif
        }else{
          dml_sync_event e={.kind=DML_SYNC_EVENT_SELECTED,.sequence=a.sequence,.bytes={expected.data,expected.len}};
          SERVICE(dml_sync_accept_event(h,&e,&error));
        }
        selected=true;
      }else if(a.kind==DML_SYNC_ACTION_PROBE){
        bool flags[256];for(size_t i=0;i<a.count;i++)flags[i]=true;
        dml_sync_event e={.kind=DML_SYNC_EVENT_AVAILABLE,.sequence=a.sequence,.available=flags,.count=a.count};SERVICE(dml_sync_accept_event(h,&e,&error));
      }else if(a.kind==DML_SYNC_ACTION_CLOSE)close_session(h,a,true);
      else if(a.kind==DML_SYNC_ACTION_LOCAL_READY){CHECK(selected&&a.selection.len==expected.len&&!memcmp(a.selection.data,expected.data,expected.len));event(h,a,DML_SYNC_EVENT_INTEGRATED);}
      else if(a.kind==DML_SYNC_ACTION_DONE){CHECK(selected&&!a.failure);break;}
      else CHECK(false);
    }
    dml_sync_destroy(h);
    h=NULL;options.selection=bytes("{\"op\":\"close\"}");options.scratch_parent="/no-such-m22-parent";
    CHECK(dml_sync_create(&options,&h,&error)==DML_SERVICE_INVALID_ARGUMENT&&!h);
  }
  char stale[8192];CHECK(request.len<sizeof(stale));memcpy(stale,request.data,request.len);stale[request.len]=0;
  char *target=strstr(stale,root[0]);CHECK(target);memset(target,'f',32);
  dml_buffer stale_request=canonical(stale);
  dml_sync_options o={.directory=data,.scratch_parent=scratch,.protocol=DML_ENDPOINT_CAS_STORE,.select_only=true,
    .selection={stale_request.data,stale_request.len},.target=bytes("{\"backend\":\"plugin\",\"label\":\"x\"}")};
  dml_sync *h=NULL;SERVICE(dml_sync_create(&o,&h,&error));dml_sync_action a=next(h);
  dml_sync_event e={.kind=DML_SYNC_EVENT_CAPABILITIES,.sequence=a.sequence,.bytes=bytes(caps_cas)};
  SERVICE(dml_sync_accept_event(h,&e,&error));a=next(h);
  e=(dml_sync_event){.kind=DML_SYNC_EVENT_METADATA,.sequence=a.sequence,.bytes={metadata.data,metadata.len},.etag=bytes("\"original\"")};
  SERVICE(dml_sync_accept_event(h,&e,&error));a=next(h);CHECK(a.kind==DML_SYNC_ACTION_SELECT);
  e=(dml_sync_event){.kind=DML_SYNC_EVENT_COMPLETE,.sequence=a.sequence};
  CHECK(dml_sync_accept_event(h,&e,&error)==DML_SERVICE_CONFLICT&&next(h).kind==DML_SYNC_ACTION_SELECT);
  e.kind=DML_SYNC_EVENT_FAILURE;e.failure=DML_SERVICE_CONFLICT;SERVICE(dml_sync_accept_event(h,&e,&error));
  a=next(h);CHECK(a.kind==DML_SYNC_ACTION_CLOSE);close_session(h,a,true);a=next(h);
  CHECK(a.kind==DML_SYNC_ACTION_DONE&&a.failure==DML_SERVICE_CONFLICT&&a.outcome==DML_SYNC_NOT_ATTEMPTED);
  dml_sync_destroy(h);
  dml_buffer_free(&stale_request);dml_buffer_free(&request);dml_buffer_free(&metadata);dml_buffer_free(&expected);
}
static void saved_identity(const char *data,dml_buffer intent,const char *scratch){
  char state[4096],moved[4096];path(state,scratch,"saved");path(moved,scratch,"saved-replaced");CHECK(!make_dir(state));
  dml_operation_handle *saved=NULL;SERVICE(dml_operation_create(state,(dml_bytes){intent.data,intent.len},&saved,&error));
  dml_sync_options options={.directory=data,.scratch_parent=scratch,.state_directory=state,.intent={intent.data,intent.len}};
  dml_sync *h=NULL;SERVICE(dml_sync_create(&options,&h,&error));dml_sync_action a=next(h);
  dml_sync_event e={.kind=DML_SYNC_EVENT_CAPABILITIES,.sequence=a.sequence,.bytes=bytes(caps_repo)};
  SERVICE(dml_sync_accept_event(h,&e,&error));CHECK(next(h).kind==DML_SYNC_ACTION_LOOKUP);
  CHECK(!rename(state,moved));CHECK(!make_dir(state));
  a=(dml_sync_action){0};CHECK(dml_sync_next_action(h,&a,&error)==DML_SERVICE_CONFLICT&&a.kind==0&&!a.sequence);
  dml_sync_destroy(h);dml_operation_destroy(saved);
}
static void saved_unknown(const char *data,dml_buffer intent,const char *scratch){
  char state[4096];path(state,scratch,"unknown-saved");CHECK(!make_dir(state));
  dml_operation_handle *saved=NULL;SERVICE(dml_operation_create(state,(dml_bytes){intent.data,intent.len},&saved,&error));
  SERVICE(dml_operation_bind(saved,bytes(HASH),(dml_bytes){0},&error));
  SERVICE(dml_operation_attempt(saved,&error));SERVICE(dml_operation_unknown(saved,&error));
  dml_sync_options options={.directory=data,.scratch_parent=scratch,.state_directory=state,.intent={intent.data,intent.len}};
  dml_sync *h=NULL;SERVICE(dml_sync_create(&options,&h,&error));dml_sync_action a=next(h);
  dml_sync_event e={.kind=DML_SYNC_EVENT_CAPABILITIES,.sequence=a.sequence,.bytes=bytes(caps_repo)};
  SERVICE(dml_sync_accept_event(h,&e,&error));a=next(h);CHECK(a.kind==DML_SYNC_ACTION_LOOKUP);
  event(h,a,DML_SYNC_EVENT_NOT_FOUND);a=next(h);CHECK(a.kind==DML_SYNC_ACTION_CLOSE);close_session(h,a,true);
  a=next(h);CHECK(a.kind==DML_SYNC_ACTION_DONE&&a.failure==DML_SERVICE_NOT_FOUND&&!a.attempted);
  dml_operation_info info={0};SERVICE(dml_operation_inspect(saved,&info,&error));
  CHECK(info.classification==DML_OPERATION_OUTCOME_UNKNOWN&&info.attempted&&!info.acknowledged);
  dml_sync_destroy(h);dml_operation_destroy(saved);
}
#ifdef DML_DRIVER_TEST_ALLOCATOR
static void saved_ack_failure(const char *data,dml_buffer intent,const char *scratch,bool historical) {
  char state[4096];path(state,scratch,historical?"ack-failed-saved":"publication-ack-failed-saved");CHECK(!make_dir(state));
  dml_operation_handle *saved=NULL;SERVICE(dml_operation_create(state,(dml_bytes){intent.data,intent.len},&saved,&error));
  if(historical){
    SERVICE(dml_operation_bind(saved,bytes(HASH),(dml_bytes){0},&error));
    SERVICE(dml_operation_attempt(saved,&error));SERVICE(dml_operation_unknown(saved,&error));
  }
  dml_sync_options options={.directory=data,.scratch_parent=scratch,.state_directory=state,.intent={intent.data,intent.len}};
  dml_sync *h=NULL;SERVICE(dml_sync_create(&options,&h,&error));dml_sync_action a=next(h);
  dml_sync_event e={.kind=DML_SYNC_EVENT_CAPABILITIES,.sequence=a.sequence,.bytes=bytes(caps_repo)};
  SERVICE(dml_sync_accept_event(h,&e,&error));a=next(h);CHECK(a.kind==DML_SYNC_ACTION_LOOKUP);
  event(h,a,historical?DML_SYNC_EVENT_FOUND:DML_SYNC_EVENT_NOT_FOUND);a=next(h);
  if(!historical){
    /* A fresh publication, rather than receipt-only historical recovery. */
    for(size_t step=0;step<1000;step++){
      a=next(h);
      if(a.kind==DML_SYNC_ACTION_PUBLISH)break;
      if(a.kind==DML_SYNC_ACTION_PROBE){
        bool flags[256];for(size_t i=0;i<a.count;i++)flags[i]=true;
        e=(dml_sync_event){.kind=DML_SYNC_EVENT_AVAILABLE,.sequence=a.sequence,.available=flags,.count=a.count};
        SERVICE(dml_sync_accept_event(h,&e,&error));
      }else event(h,a,DML_SYNC_EVENT_COMPLETE);
    }
    CHECK(a.kind==DML_SYNC_ACTION_PUBLISH);event(h,a,DML_SYNC_EVENT_ATTEMPT);event(h,a,DML_SYNC_EVENT_COMPLETE);
    a=next(h);
  }
  CHECK(a.kind==DML_SYNC_ACTION_CLOSE);
  e=(dml_sync_event){.kind=DML_SYNC_EVENT_CLOSED,.sequence=a.sequence,.close_ack=true,.eof=true,.exit_ok=true,.reaped=true};
  SERVICE(dml_sync_accept_event(h,&e,&error));
  fail_acknowledge=true;e=(dml_sync_event){.kind=DML_SYNC_EVENT_FINISH,.sequence=a.sequence};
  CHECK(dml_sync_accept_event(h,&e,&error)==DML_SERVICE_RESOURCE_ERROR);
  fail_acknowledge=false;a=next(h);
  CHECK(a.kind==DML_SYNC_ACTION_DONE&&a.acknowledged&&a.failure==DML_SERVICE_RESOURCE_ERROR);
  CHECK(historical||a.outcome==DML_SYNC_ACKNOWLEDGED);
  CHECK(dml_sync_accept_event(h,&e,&error)==DML_SERVICE_INVALID_ARGUMENT);
  e.kind=DML_SYNC_EVENT_INTEGRATED;CHECK(dml_sync_accept_event(h,&e,&error)==DML_SERVICE_INVALID_ARGUMENT);
  dml_operation_info info={0};SERVICE(dml_operation_inspect(saved,&info,&error));
  CHECK(info.attempted&&!info.acknowledged&&!info.completed&&info.classification==DML_OPERATION_OUTCOME_UNKNOWN);
  dml_sync_destroy(h);dml_operation_destroy(saved);
}
#endif
static void boundaries(const char *data,dml_buffer intent,const char *scratch) {
#ifdef DML_DRIVER_TEST_ALLOCATOR
  allocation_count=0;
  dml_sync_options baseline={.intent={intent.data,intent.len},.directory=data,.scratch_parent=scratch};
  dml_sync *probe=NULL;SERVICE(dml_sync_create(&baseline,&probe,&error));dml_sync_destroy(probe);
  size_t allocations=allocation_count;CHECK(allocations>=3);
  for(size_t i=0;i<allocations;i++){
    allocation_count=0;fail_after=(long)i;probe=NULL;
    CHECK(dml_sync_create(&baseline,&probe,&error)==DML_SERVICE_RESOURCE_ERROR&&!probe);
  }
  fail_after=-1;
#endif
  dml_sync_options o={.intent={intent.data,intent.len},.directory=data,.scratch_parent=scratch};
  dml_sync *h=NULL;CHECK(dml_sync_create(NULL,&h,&error)==DML_SERVICE_INVALID_ARGUMENT&&!h);
  CHECK(dml_sync_create(&o,NULL,&error)==DML_SERVICE_INVALID_ARGUMENT);
  union {dml_service_error error;dml_sync *h;} alias={0};
  CHECK(dml_sync_create(&o,&alias.h,&alias.error)==DML_SERVICE_INVALID_ARGUMENT&&!alias.h);
  SERVICE(dml_sync_create(&o,&h,&error));dml_sync *dirty=h;
  CHECK(dml_sync_create(&o,&dirty,&error)==DML_SERVICE_INVALID_ARGUMENT&&dirty==h);
  dml_sync_action a={.count=1};CHECK(dml_sync_next_action(h,&a,&error)==DML_SERVICE_INVALID_ARGUMENT&&a.count==1);
  CHECK(dml_sync_next_action(h,(dml_sync_action *)h,NULL)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_sync_accept_event(h,NULL,&error)==DML_SERVICE_INVALID_ARGUMENT);
  a=next(h);event(h,a,DML_SYNC_EVENT_CANCEL);a=next(h);CHECK(a.kind==DML_SYNC_ACTION_CLOSE);
  CHECK(dml_sync_accept_event(h,&(dml_sync_event){.kind=DML_SYNC_EVENT_FINISH,.sequence=a.sequence},&error)==DML_SERVICE_INVALID_ARGUMENT);
  close_session(h,a,false);a=next(h);CHECK(a.kind==DML_SYNC_ACTION_DONE&&a.outcome==DML_SYNC_NOT_ATTEMPTED&&a.failure==DML_SERVICE_CANCELLED);
  dml_sync_destroy(h);dml_sync_destroy(NULL);
  h=NULL;o.scratch_parent="/no-such-m22-driver-parent";
  CHECK(dml_sync_create(&o,&h,&error)==DML_SERVICE_RESOURCE_ERROR&&!h);
  o.probe_max=257;
  CHECK(dml_sync_create(&o,&h,&error)==DML_SERVICE_INVALID_ARGUMENT&&!h);
}
int main(int argc,char **argv) {
  CHECK(argc==2);CHECK(make_dir(argv[1])==0);
  char repository[4096],data[4096];path(repository,argv[1],"repo");path(data,argv[1],"data");
  dml_repo *repo=NULL;dml_repo_options options={.create=true,.map_size=32u<<20};
  OK(dml_repo_open(repository,&options,&repo,NULL));dml_txn *tx=NULL;OK(dml_txn_begin(repo,DML_TXN_WRITE,&tx,NULL));
  dml_object_id tree=put(tx,(dml_object_input){.type=DML_REC_TREE}),parent={0},roots[2];
  for(size_t i=0;i<301;i++){
    dml_object_input commit={.type=DML_REC_COMMIT};commit.value.commit.tree=tree;
    if(i)commit.value.commit.parents=(dml_id_array){&parent,1};
    parent=put(tx,commit);
    if(i==150)roots[0]=parent;
  }roots[1]=parent;OK(dml_txn_commit(&tx,NULL));OK(dml_txn_begin(repo,DML_TXN_READ,&tx,NULL));
  dml_capture_result *capture=calloc(1,sizeof(*capture));CHECK(capture);
  dml_export_options exp={.roots=roots,.root_count=2};SERVICE(dml_manifest_capture(tx,data,argv[1],&exp,true,capture,&error));
  dml_txn_abort(&tx);OK(dml_repo_close(&repo,NULL));CHECK(capture->union_manifest.record_count==302);
  selection_sessions(data,argv[1],capture);
  fetch_and_pause(data,argv[1],&capture->union_manifest);
  dml_buffer intent=make_intent(capture);free(capture);
  boundaries(data,intent,argv[1]);
  saved_identity(data,intent,argv[1]);
  saved_unknown(data,intent,argv[1]);
#ifdef DML_DRIVER_TEST_ALLOCATOR
  saved_ack_failure(data,intent,argv[1],true);
  saved_ack_failure(data,intent,argv[1],false);
#endif
  for(int cas=0;cas<2;cas++){
    full_push(data,argv[1],intent,cas,false,false,DML_SERVICE_OK);
    full_push(data,argv[1],intent,cas,true,false,DML_SERVICE_OK);
    full_push(data,argv[1],intent,cas,false,true,DML_SERVICE_OK);
    full_push(data,argv[1],intent,cas,false,false,DML_SERVICE_INTEGRITY_ERROR);
    full_push(data,argv[1],intent,cas,true,false,DML_SERVICE_INTEGRITY_ERROR);
  }
  dml_buffer_free(&intent);
  puts("Installed sync driver: repository + per-record CAS shared multiroot push, retained preflight ordering, 256-row probes, attempt/closure/unknown/cancellation and argument/scratch boundaries passed.");
  return 0;
}
