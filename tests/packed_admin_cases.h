/* Public-only packed caller-state validation; shared installed/native consumer. */
#include <dml/cas.h>
#ifndef PACKED_ADMIN_FAULTS
#define PACKED_ADMIN_FAULTS(path) ((void)(path))
#endif
#ifdef _WIN32
#define pa_mkdir(p) _mkdir(p)
#define pa_rmdir(p) _rmdir(p)
#else
#define pa_mkdir(p) mkdir((p),0700)
#define pa_rmdir(p) rmdir(p)
#endif
static void pa_hex(const uint8_t *bytes,size_t n,char *out) {
  const char *digits="0123456789abcdef";
  for(size_t i=0;i<n;i++){out[i*2]=digits[bytes[i]>>4];out[i*2+1]=digits[bytes[i]&15];}out[n*2]=0;
}
static void pa_le(uint8_t *p,uint64_t value,size_t n) { for(size_t i=0;i<n;i++){p[i]=(uint8_t)value;value>>=8;} }
static void pa_write(const char *path,const uint8_t *data,size_t n) {
  FILE *file=fopen(path,"wb");assert(file);assert(fwrite(data,1,n,file)==n);assert(!fclose(file));
}
static dml_admin_handle *pa_inspect(const char *path,bool valid,char token[65]) {
  dml_admin_handle *h=NULL;dml_buffer report={0};dml_service_error error={0};
  dml_service_code code=dml_admin_inspect(path,DML_ADMIN_CALLER_STATE,&h,&error);
  if(code)fprintf(stderr,"packed admin: %s (%s)\n",dml_service_code_name(code),error.detail);
  assert(code==DML_SERVICE_OK&&h);assert(dml_admin_report_copy(h,&report,&error)==DML_SERVICE_OK);
  char *text=malloc(report.len+1);assert(text);memcpy(text,report.data,report.len);text[report.len]=0;
  char *start=strstr(text,"\"token\":\"");assert((start!=NULL)==valid);
  if(start&&token){memcpy(token,start+9,64);token[64]=0;}
  free(text);dml_buffer_free(&report);return h;
}
static dml_service_code pa_forbidden_fetch(void *context,const uint8_t sha[32],uint64_t size,bool ranged,
    uint64_t start,uint64_t end,const char *path,dml_service_error *error) {
  (void)context;(void)sha;(void)size;(void)ranged;(void)start;(void)end;(void)path;(void)error;
  assert(!"damaged saved artifacts reached transport");return DML_SERVICE_TRANSPORT_ERROR;
}
static void pa_reject_resume(const char *state,const char *data) {
  dml_operation_handle *operation=NULL;dml_buffer intent={0};dml_service_error error={0};
  assert(dml_operation_load(state,&operation,&error)==DML_SERVICE_OK);
  assert(dml_operation_intent_copy(operation,&intent,&error)==DML_SERVICE_OK);dml_operation_destroy(operation);
  static const char target[]="{\"backend\":\"plugin\",\"label\":\"packed-admin\"}";
  dml_cas_snapshot *snapshot=NULL;dml_cas_publication *publication=NULL;
  assert(dml_cas_snapshot_open((dml_bytes){0},(dml_bytes){0},(dml_bytes){(const uint8_t *)target,strlen(target)},&snapshot,&error)==DML_SERVICE_OK);
  dml_cas_publication_options options={.directory=data,.import_map_size=8u<<20};
  dml_service_code code=dml_cas_publication_open(snapshot,(dml_bytes){intent.data,intent.len},&options,&publication,&error);
  if(!code)code=dml_cas_publication_prepare(publication,pa_forbidden_fetch,NULL,&error);
  assert(code==DML_SERVICE_INTEGRITY_ERROR);
  dml_cas_publication_close(publication);dml_cas_snapshot_close(snapshot);dml_buffer_free(&intent);
}
static void packed_admin_contract(const char *root) {
  static const char value[]="{\"profile\":\"dml-sync-operation-v1\",\"version\":1,\"action\":\"push\",\"target\":{\"backend\":\"plugin\",\"label\":\"packed-admin\"},\"operation_id\":\"packed-admin\",\"updates\":[{\"kind\":\"head\",\"name\":\"main\",\"op\":\"put\",\"expected\":null,\"target\":\"01010101010101010101010101010101\"}],\"roots\":[\"01010101010101010101010101010101\"],\"pointers\":[],\"stream_sha256\":null,\"manifest_sha256\":null,\"local\":null}";
  char state[1024],data[1100],packs[1200],source[1024],temporary[1024],payload[1300],saved[1024],plan_path[1200],foreign[1300];
  assert(snprintf(state,sizeof(state),"%s/packed-state",root)>0);assert(!pa_mkdir(state));
  assert(snprintf(data,sizeof(data),"%s/data",state)>0);assert(!pa_mkdir(data));
  assert(snprintf(packs,sizeof(packs),"%s/packs",data)>0);assert(!pa_mkdir(packs));
  dml_operation_handle *operation=NULL;dml_service_error error={0};dml_bytes input={(const uint8_t *)value,strlen(value)};
  assert(dml_operation_create(state,input,&operation,&error)==DML_SERVICE_OK);
  dml_buffer intent={0};assert(dml_operation_intent_copy(operation,&intent,&error)==DML_SERVICE_OK);
  uint8_t intent_sha[32];assert(dml_operation_digest((dml_bytes){intent.data,intent.len},intent_sha,&error)==DML_SERVICE_OK);
  char intent_hex[65];pa_hex(intent_sha,32,intent_hex);dml_buffer_free(&intent);
  assert(dml_operation_pre_mutation_failed(operation,&error)==DML_SERVICE_OK);dml_operation_destroy(operation);
  dml_datum_input datum={.kind=DML_DATUM_I64,.value.i64=123};dml_buffer record={0};dml_object_id id;
  assert(dml_datum_encode(&datum,&record,NULL)==DML_OK);assert(dml_datum_id(record.data,record.len,&id,NULL)==DML_OK);
  uint8_t header[16]={'D','M','L','F',1},frame[24]={2};pa_le(header+8,1,8);pa_le(frame+4,record.len,4);memcpy(frame+8,id.bytes,16);
  assert(snprintf(source,sizeof(source),"%s/packed.frames",root)>0);FILE *file=fopen(source,"wb");assert(file);
  assert(fwrite(header,1,16,file)==16&&fwrite(frame,1,24,file)==24&&fwrite(record.data,1,record.len,file)==record.len);assert(!fclose(file));dml_buffer_free(&record);
  assert(snprintf(temporary,sizeof(temporary),"%s/packed.tmp",root)>0);dml_cas_pack_info pack={0};
  assert(dml_cas_pack_build(source,temporary,root,&pack,&error)==DML_SERVICE_OK);assert(!remove(source));
  char sha[65],index_sha[65];pa_hex(pack.sha256,32,sha);pa_hex(pack.index_sha256,32,index_sha);
  assert(snprintf(payload,sizeof(payload),"%s/%s",packs,sha)>0);assert(!rename(temporary,payload));
  char plan[1024];int n=snprintf(plan,sizeof(plan),"{\"action\":\"push\",\"intent_sha256\":\"%s\",\"metadata_sha256\":\"0000000000000000000000000000000000000000000000000000000000000000\",\"packs\":[{\"index_offset\":%llu,\"index_sha256\":\"%s\",\"records\":%u,\"sha256\":\"%s\",\"size\":%llu}],\"profile\":\"dml-packed-plan-v1\",\"version\":1}",intent_hex,(unsigned long long)pack.index_offset,index_sha,pack.records,sha,(unsigned long long)pack.size);
  assert(n>0&&(size_t)n<sizeof(plan));assert(snprintf(plan_path,sizeof(plan_path),"%s/plan.json",data)>0);pa_write(plan_path,(const uint8_t *)plan,(size_t)n);
  char token[65];dml_admin_handle *inspection=pa_inspect(state,true,token);dml_admin_destroy(inspection);
  operation=NULL;assert(dml_operation_load(state,&operation,&error)==DML_SERVICE_OK);dml_operation_destroy(operation);
  PACKED_ADMIN_FAULTS(state);
  assert(snprintf(saved,sizeof(saved),"%s/packed.saved",root)>0);assert(!rename(payload,saved));
  inspection=pa_inspect(state,true,token);dml_admin_destroy(inspection);operation=NULL;
  assert(dml_operation_load(state,&operation,&error)==DML_SERVICE_OK);dml_operation_destroy(operation);assert(!rename(saved,payload));
  assert(snprintf(foreign,sizeof(foreign),"%s/unexpected.tmp",packs)>0);pa_write(foreign,(const uint8_t *)"unrelated",9);
  inspection=pa_inspect(state,false,NULL);dml_admin_destroy(inspection);pa_reject_resume(state,data);assert(!remove(foreign));
  file=fopen(payload,"r+b");assert(file&&fputc('X',file)!=EOF&&!fclose(file));
  inspection=pa_inspect(state,false,NULL);dml_admin_destroy(inspection);pa_reject_resume(state,data);
  file=fopen(payload,"r+b");assert(file&&fputc('D',file)!=EOF&&!fclose(file));
  char *binding=strstr(plan,"\"intent_sha256\":\"");assert(binding);binding+=strlen("\"intent_sha256\":\"");char original=*binding;*binding=original=='0'?'1':'0';
  pa_write(plan_path,(const uint8_t *)plan,(size_t)n);inspection=pa_inspect(state,false,NULL);dml_admin_destroy(inspection);
  *binding=original;pa_write(plan_path,(const uint8_t *)plan,(size_t)n);
  inspection=pa_inspect(state,true,token);dml_admin_cleanup_result result={0};
  assert(dml_admin_cleanup(inspection,token,false,false,&result,&error)==DML_SERVICE_OK);
  assert(result.removed_states==1&&result.removed_files==6&&result.removed_directories==3&&!result.reinspection_required);dml_admin_destroy(inspection);
}
#undef pa_mkdir
#undef pa_rmdir
