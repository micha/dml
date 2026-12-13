/* One public C API call per replay step; fixtures arrive independently. */
#include <dml/sync.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static dml_buffer load(const char *path) {
  FILE *f=fopen(path,"rb");if(!f)exit(2);
  if(fseek(f,0,SEEK_END))exit(2);long size=ftell(f);if(size<0||size>262144)exit(2);rewind(f);
  dml_buffer out={(uint8_t *)malloc((size_t)size),(size_t)size};if(!out.data)exit(2);
  if(fread(out.data,1,out.len,f)!=out.len||fclose(f))exit(2);return out;
}
int main(int argc,char **argv) {
  if(argc<7)return 2;
  dml_buffer intent=load(argv[2]),caps[2]={load(argv[3]),load(argv[4])},selection=load(argv[5]);
  dml_sync *h=NULL;dml_endpoint_protocol protocol=DML_ENDPOINT_SSH;
  for(int i=6;i<argc;i++){
    const char *op=argv[i];dml_service_code status=DML_SERVICE_OK;
    dml_service_error error={0};dml_sync_action a={0};
    if(!strncmp(op,"create",6)){
      protocol=strstr(op,"cas")?DML_ENDPOINT_CAS_STORE:DML_ENDPOINT_SSH;
      dml_sync_options options={.directory=argv[1],.scratch_parent=argv[1],.protocol=protocol};
      if(strstr(op,"select")){
        options.select_only=true;
        options.selection=(dml_bytes){(const uint8_t *)"{\"op\":\"select_batch\",\"updates\":[]}",34};
        options.selection.len=strlen((const char *)options.selection.data);
        options.target=(dml_bytes){(const uint8_t *)"{\"backend\":\"plugin\",\"label\":\"x\"}",32};
        options.target.len=strlen((const char *)options.target.data);
      }else options.intent=(dml_bytes){intent.data,intent.len};
      status=dml_sync_create(&options,&h,&error);
    }else if(!strcmp(op,"next"))status=dml_sync_next_action(h,&a,&error);
    else if(!strcmp(op,"destroy")){dml_sync_destroy(h);h=NULL;}
    else{
      const char *colon=strchr(op,':');if(!colon)return 2;
      size_t n=(size_t)(colon-op);dml_sync_event e={.sequence=strtoull(colon+1,NULL,10)};
#define IS(s) (n==strlen(s)&&!memcmp(op,s,n))
      if(IS("caps")||IS("wrongcaps")){
        e.kind=DML_SYNC_EVENT_CAPABILITIES;
        size_t index=protocol==DML_ENDPOINT_CAS_STORE;
        if(IS("wrongcaps"))index=1-index;
        e.bytes=(dml_bytes){caps[index].data,caps[index].len};
      }else if(IS("found"))e.kind=DML_SYNC_EVENT_FOUND;
      else if(IS("absent"))e.kind=DML_SYNC_EVENT_NOT_FOUND;
      else if(IS("snapshot")||IS("newer"))e.kind=DML_SYNC_EVENT_METADATA;
      else if(IS("selected")){e.kind=DML_SYNC_EVENT_SELECTED;e.bytes=(dml_bytes){selection.data,selection.len};}
      else if(IS("complete"))e.kind=DML_SYNC_EVENT_COMPLETE;
      else if(IS("cancel"))e.kind=DML_SYNC_EVENT_CANCEL;
      else if(IS("failure")){e.kind=DML_SYNC_EVENT_FAILURE;e.failure=DML_SERVICE_TRANSPORT_ERROR;}
      else if(IS("closed")||IS("badclose")||IS("unreaped")){
        e.kind=DML_SYNC_EVENT_CLOSED;e.close_ack=e.eof=e.exit_ok=!IS("badclose");e.reaped=!IS("unreaped");
      }else if(IS("finish"))e.kind=DML_SYNC_EVENT_FINISH;
      else if(IS("integrated"))e.kind=DML_SYNC_EVENT_INTEGRATED;
      else return 2;
      status=dml_sync_accept_event(h,&e,&error);
    }
    printf("{\"op\":\"%s\",\"status\":\"%s\",\"kind\":\"%s\",\"sequence\":%llu,\"count\":%zu,\"attempted\":%s,\"acknowledged\":%s,\"failure\":\"%s\"}\n",op,dml_service_code_name(status),!strcmp(op,"next")&&status==DML_SERVICE_OK?dml_sync_action_name(a.kind):"",(unsigned long long)a.sequence,a.count,a.attempted?"true":"false",a.acknowledged?"true":"false",!strcmp(op,"next")&&status==DML_SERVICE_OK?dml_service_code_name(a.failure):"");
  }
  dml_buffer_free(&intent);dml_buffer_free(&caps[0]);dml_buffer_free(&caps[1]);dml_buffer_free(&selection);
  return h?2:0;
}
