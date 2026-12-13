/* Independent metadata-only native administration cases, including exact raw
 * projections and failure sweeps. Included by cas_metadata.c, not installed. */
#define ADMIN_RECEIPT "{\"created_at\":1,\"intent\":" INTENT "}"
#define ADMIN_RAW METADATA_PREFIX "\"heads\":{\"same\":" POINTER "},\"tags\":{\"same\":{\"ref_kind\":\"tag\",\"root\":\"" ID "\",\"manifest_sha256\":\"" HASH "\",\"stream_sha256\":\"" HASH "\"}},\"receipts\":{\"receipt\":" ADMIN_RECEIPT "}}"
static dml_buffer admin_receipt(void) {
  dml_buffer out={0};
  SERVICE(dml_operation_canonicalize(DML_OPERATION_RECEIPT,bytes(ADMIN_RECEIPT),false,&out,NULL));
  return out;
}
static dml_cas_admin *admin_plan(dml_cas_snapshot *s,dml_cas_admin_request request) {
  dml_cas_admin *p=NULL; SERVICE(dml_cas_admin_open(s,&request,&p,NULL)); CHECK(p); return p;
}
static dml_cas_admin_info admin_info(dml_cas_admin *p) {
  dml_cas_admin_info info={0}; SERVICE(dml_cas_admin_inspect(p,&info,NULL)); return info;
}
static bool buffer_contains(dml_buffer *b,const char *text) {
  size_t n=strlen(text);
  for(size_t i=0;i+n<=b->len;i++) if(!memcmp(b->data+i,text,n))return true;
  return false;
}
static dml_service_code admin_attempt_failure(void *ctx,dml_service_error *e) {
  ++((publisher *)ctx)->attempts; return transport_failure(e);
}
static void admin_read_cases(dml_cas_snapshot *s,dml_buffer receipt) {
  dml_buffer inspection={0},value={0},list={0},lookup={0};
  SERVICE(dml_cas_receipt_inspect(s,bytes("receipt"),&inspection,NULL));
  SERVICE(dml_cas_receipt_inspect_value(bytes("receipt"),(dml_bytes){receipt.data,receipt.len},&value,NULL));
  CHECK(value.len==inspection.len&&!memcmp(value.data,inspection.data,value.len));
  CHECK(buffer_contains(&value,"\"profile\":\"dml-push-receipt-v1\"")&&buffer_contains(&value,"\"created_at\":1"));
  CHECK(buffer_contains(&value,"\"roots\":[\"" ID "\"]"));
  CHECK(buffer_contains(&value,"\"updates\":[{\"expected\":null,\"kind\":\"head\",\"name\":\"old\",\"op\":\"put\",\"target\":\"" ID "\"}]"));
  char *encoded_token=malloc(receipt.len*2+1); CHECK(encoded_token); hex(receipt.data,receipt.len,encoded_token);
  CHECK(buffer_contains(&value,encoded_token)); free(encoded_token);
  /* Independently encode the five descriptor fields and hash them. */
  uint8_t descriptor[41]={0,0,3,0,'o','l','d',0}; descriptor[24]=1;
  uint8_t digest[32]; char digest_hex[65];
  dml_sha256(descriptor,sizeof(descriptor),digest); hex(digest,32,digest_hex);
  CHECK(buffer_contains(&value,digest_hex));
  SERVICE(dml_cas_receipt_list(s,&list,NULL)); CHECK(list.len==inspection.len+2&&list.data[0]=='['&&list.data[list.len-1]==']'&&!memcmp(list.data+1,inspection.data,inspection.len));
  dml_buffer intent={0}; SERVICE(dml_operation_canonicalize(DML_OPERATION_INTENT,bytes(INTENT),false,&intent,NULL));
  SERVICE(dml_cas_receipt_lookup_validate((dml_bytes){intent.data,intent.len},bytes(TARGET),NULL));
  CHECK(dml_cas_receipt_lookup_validate((dml_bytes){intent.data,intent.len},bytes("{\"backend\":\"plugin\",\"label\":\"other\"}"),NULL)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_cas_receipt_lookup_validate(bytes("{}"),bytes(TARGET),NULL)==DML_SERVICE_INVALID_ARGUMENT);
  dml_service_error aliased_error={0},unchanged_error=aliased_error;
  CHECK(dml_cas_receipt_lookup_validate((dml_bytes){(const uint8_t *)&aliased_error,sizeof(aliased_error)},bytes(TARGET),&aliased_error)==DML_SERVICE_INVALID_ARGUMENT&&!memcmp(&aliased_error,&unchanged_error,sizeof(aliased_error)));
  SERVICE(dml_cas_receipt_lookup(s,(dml_bytes){intent.data,intent.len},&lookup,NULL));
  CHECK(lookup.len==inspection.len&&!memcmp(lookup.data,inspection.data,lookup.len)); dml_buffer_free(&lookup);
  char *collision=malloc(intent.len+1); CHECK(collision); memcpy(collision,intent.data,intent.len); collision[intent.len]=0;
  char *name=strstr(collision,"\"name\":\"old\""); CHECK(name); name[strlen("\"name\":\"")]='n';
  dml_service_error error={0};
  CHECK(dml_cas_receipt_lookup(s,bytes(collision),&lookup,&error)==DML_SERVICE_CORE_ERROR&&error.cause==DML_INVALID_STATE&&!lookup.data&&!lookup.len);
  free(collision); dml_buffer_free(&intent);
  CHECK(dml_cas_receipt_inspect(s,bytes("missing"),&lookup,&error)==DML_SERVICE_NOT_FOUND&&!lookup.data);
  CHECK(dml_cas_receipt_inspect_value(bytes("other"),(dml_bytes){receipt.data,receipt.len},&lookup,&error)==DML_SERVICE_INVALID_ARGUMENT&&!lookup.data);
  CHECK(dml_cas_receipt_inspect_value(bytes("receipt"),bytes("{\"created_at\":true}"),&lookup,&error)==DML_SERVICE_INVALID_ARGUMENT);
  char *oversized=malloc(DML_CAS_RECEIPT_TOKEN_MAX_SIZE/2+1); CHECK(oversized);
  CHECK(dml_cas_receipt_inspect_value(bytes("receipt"),(dml_bytes){(uint8_t *)oversized,DML_CAS_RECEIPT_TOKEN_MAX_SIZE/2+1},&lookup,&error)==DML_SERVICE_INVALID_BOUNDS); free(oversized);
  size_t saved=dml_cas_test_list_limit; dml_cas_test_list_limit=list.len+6; /* envelope needs array + 7 */
  CHECK(dml_cas_receipt_list(s,&lookup,&error)==DML_SERVICE_INVALID_BOUNDS&&!lookup.data); dml_cas_test_list_limit=saved;
  union { dml_buffer buffer; dml_service_error error; } alias={0};
  CHECK(dml_cas_receipt_list(s,&alias.buffer,&alias.error)==DML_SERVICE_INVALID_ARGUMENT&&!alias.buffer.data);
  CHECK(dml_cas_receipt_inspect(s,bytes("receipt"),NULL,&error)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_cas_receipt_list(NULL,&lookup,&error)==DML_SERVICE_INVALID_ARGUMENT&&!lookup.data);
  CHECK(dml_cas_receipt_list(s,(dml_buffer *)s,&error)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_cas_receipt_list(s,&lookup,(dml_service_error *)s)==DML_SERVICE_INVALID_ARGUMENT);
  dml_buffer dirty={(uint8_t *)(uintptr_t)1,1};
  CHECK(dml_cas_receipt_inspect(s,bytes("receipt"),&dirty,&error)==DML_SERVICE_INVALID_ARGUMENT&&dirty.data==(uint8_t *)(uintptr_t)1&&dirty.len==1);
  dml_buffer_free(&inspection); dml_buffer_free(&value); dml_buffer_free(&list);
}
static void admin_mutation_cases(dml_cas_snapshot *s,dml_buffer receipt) {
  dml_cas_admin_request request={.kind=DML_CAS_ADMIN_DELETE_REF,.name=bytes("same"),.ref_kind=DML_REF_HEAD};
  dml_cas_admin *p=admin_plan(s,request); publisher io={.cas_result=true,.etag="\"original\""};
  dml_cas_admin_info info=admin_info(p); CHECK(info.changed&&info.removed==1&&!info.attempted&&!info.terminal);
  CHECK(dml_cas_admin_finish(p,true,NULL)==DML_SERVICE_INVALID_ARGUMENT);
  SERVICE(dml_cas_admin_apply(p,pub_attempt,pub_cas,&io,NULL)); SERVICE(dml_cas_admin_finish(p,true,NULL));
  CHECK(io.cas==1&&io.attempts==1&&buffer_contains(&io.metadata,"\"heads\":{}")&&buffer_contains(&io.metadata,"\"tags\":{\"same\":"));
  CHECK(buffer_contains(&io.metadata,"\"receipts\":{\"receipt\":"));
  info=admin_info(p); CHECK(info.published&&info.closed&&!info.unknown);
  CHECK(dml_cas_admin_apply(p,pub_attempt,pub_cas,&io,NULL)==DML_SERVICE_INVALID_ARGUMENT&&io.cas==1);
  CHECK(dml_cas_admin_finish(p,true,NULL)==DML_SERVICE_INVALID_ARGUMENT); dml_cas_admin_close(p); dml_buffer_free(&io.metadata);
  request.ref_kind=DML_REF_TAG; p=admin_plan(s,request); io=(publisher){.cas_result=true,.etag="\"original\""};
  SERVICE(dml_cas_admin_apply(p,pub_attempt,pub_cas,&io,NULL)); SERVICE(dml_cas_admin_finish(p,true,NULL));
  CHECK(buffer_contains(&io.metadata,"\"tags\":{}")&&buffer_contains(&io.metadata,"\"heads\":{\"same\":"));
  dml_cas_admin_close(p); dml_buffer_free(&io.metadata);
  request.expected.bytes[0]=1; p=NULL; dml_service_error error={0};
  CHECK(dml_cas_admin_open(s,&request,&p,&error)==DML_SERVICE_CORE_ERROR&&error.cause==DML_INVALID_STATE&&!p);
  request.expected.bytes[0]=0; request.name=bytes("missing");
  CHECK(dml_cas_admin_open(s,&request,&p,&error)==DML_SERVICE_NOT_FOUND&&!p);
  request.name=bytes("same");
  for(unsigned mode=0;mode<4;mode++) {
    p=admin_plan(s,request); io=(publisher){.etag="\"original\"",.cas_result=mode!=0,.fail_cas=mode==1};
    if(mode==3)CHECK(dml_cas_admin_apply(p,admin_attempt_failure,pub_cas,&io,NULL)==DML_SERVICE_TRANSPORT_ERROR);
    else CHECK(dml_cas_admin_apply(p,pub_attempt,pub_cas,&io,NULL)==(mode==0?DML_SERVICE_CONFLICT:mode==1?DML_SERVICE_TRANSPORT_ERROR:DML_SERVICE_OK));
    CHECK(dml_cas_admin_finish(p,mode<2,NULL)==(mode<2?DML_SERVICE_OK:DML_SERVICE_TRANSPORT_ERROR));
    info=admin_info(p); CHECK(info.terminal&&info.closed&&info.unknown==(mode==1||mode==2)&&info.attempted==(mode!=3));
    CHECK(io.cas==(mode==3?0:1)&&io.attempts==1);
    dml_cas_admin_close(p); dml_buffer_free(&io.metadata);
  }
  /* Complete canonical token, including creation time; no live dereference. */
  char *token=malloc(receipt.len*2+1); CHECK(token); hex(receipt.data,receipt.len,token);
  request=(dml_cas_admin_request){.kind=DML_CAS_ADMIN_PRUNE_RECEIPT,.name=bytes("receipt"),.token=bytes(token)};
  p=admin_plan(s,request); io=(publisher){.cas_result=true,.etag="\"original\""};
  SERVICE(dml_cas_admin_apply(p,pub_attempt,pub_cas,&io,NULL)); SERVICE(dml_cas_admin_finish(p,true,NULL));
  CHECK(buffer_contains(&io.metadata,"\"receipts\":{}")&&buffer_contains(&io.metadata,"\"heads\":{\"same\":"));
  dml_cas_admin_close(p); dml_buffer_free(&io.metadata);
  const char *created_prefix="{\"created_at\":";
  CHECK(receipt.len>strlen(created_prefix)&&!memcmp(receipt.data,created_prefix,strlen(created_prefix)));
  size_t pos=strlen(created_prefix);
  token[pos*2]='3'; token[pos*2+1]='2'; p=NULL;
  CHECK(dml_cas_admin_open(s,&request,&p,&error)==DML_SERVICE_CORE_ERROR&&error.cause==DML_INVALID_STATE&&!p);
  token[pos*2+1]='1'; token[0]='A';
  CHECK(dml_cas_admin_open(s,&request,&p,&error)==DML_SERVICE_INVALID_ARGUMENT&&!p); free(token);
  request=(dml_cas_admin_request){.kind=DML_CAS_ADMIN_PRUNE_OLDER_THAN,.value=0};
  p=admin_plan(s,request); io=(publisher){0}; SERVICE(dml_cas_admin_apply(p,pub_attempt,pub_cas,&io,NULL)); SERVICE(dml_cas_admin_finish(p,true,NULL));
  info=admin_info(p); CHECK(!info.changed&&!info.removed&&!info.attempted&&!io.cas&&!io.attempts); dml_cas_admin_close(p);
  request.value=1; p=admin_plan(s,request); CHECK(admin_info(p).removed==1); dml_cas_admin_close(p);
  request.value=UINT64_MAX; p=admin_plan(s,request); CHECK(admin_info(p).removed==1); dml_cas_admin_close(p);
  request=(dml_cas_admin_request){.kind=DML_CAS_ADMIN_SET_TTL,.enabled=true,.value=UINT64_MAX};
  p=admin_plan(s,request); io=(publisher){.cas_result=true,.etag="\"original\""};
  SERVICE(dml_cas_admin_apply(p,pub_attempt,pub_cas,&io,NULL)); SERVICE(dml_cas_admin_finish(p,true,NULL));
  CHECK(buffer_contains(&io.metadata,"\"receipt_ttl_seconds\":18446744073709551615")&&buffer_contains(&io.metadata,"\"receipts\":{\"receipt\":"));
  dml_cas_snapshot *ttl=NULL; SERVICE(dml_cas_snapshot_open((dml_bytes){io.metadata.data,io.metadata.len},bytes("\"original\""),bytes(TARGET),&ttl,NULL));
  dml_cas_admin_close(p); dml_buffer_free(&io.metadata);
  request=(dml_cas_admin_request){.kind=DML_CAS_ADMIN_SET_TTL}; p=admin_plan(ttl,request); dml_cas_snapshot_close(ttl);
  io=(publisher){.cas_result=true,.etag="\"original\""}; SERVICE(dml_cas_admin_apply(p,pub_attempt,pub_cas,&io,NULL)); SERVICE(dml_cas_admin_finish(p,true,NULL));
  CHECK(!buffer_contains(&io.metadata,"receipt_ttl_seconds")&&buffer_contains(&io.metadata,"\"receipts\":{\"receipt\":"));
  dml_cas_admin_close(p); dml_buffer_free(&io.metadata);
  request.enabled=true; p=NULL; CHECK(dml_cas_admin_open(s,&request,&p,NULL)==DML_SERVICE_INVALID_ARGUMENT&&!p);
  request.enabled=false; request.value=1; CHECK(dml_cas_admin_open(s,&request,&p,NULL)==DML_SERVICE_INVALID_ARGUMENT&&!p);
  union { dml_cas_admin *plan; dml_service_error error; } alias={0};
  CHECK(dml_cas_admin_open(s,&request,&alias.plan,&alias.error)==DML_SERVICE_INVALID_ARGUMENT&&!alias.plan);
  request.value=0; CHECK(dml_cas_admin_open(s,&request,(dml_cas_admin **)s,NULL)==DML_SERVICE_INVALID_ARGUMENT);
  p=admin_plan(s,request); dml_service_error saved={.code=DML_SERVICE_CANCELLED}; error=saved;
  CHECK(dml_cas_admin_inspect(p,(dml_cas_admin_info *)&error,&error)==DML_SERVICE_INVALID_ARGUMENT&&!memcmp(&error,&saved,sizeof(error)));
  CHECK(dml_cas_admin_apply(p,pub_attempt,pub_cas,&io,(dml_service_error *)p)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_cas_admin_inspect(p,(dml_cas_admin_info *)p,NULL)==DML_SERVICE_INVALID_ARGUMENT);
  dml_cas_admin_close(p); dml_cas_admin_close(NULL);
}
static void admin_allocation_cases(dml_cas_snapshot *s,dml_buffer receipt) {
  dml_buffer out={0},intent={0}; dml_service_error error={0};
  SERVICE(dml_operation_canonicalize(DML_OPERATION_INTENT,bytes(INTENT),false,&intent,NULL));
  char *token=malloc(receipt.len*2+1); CHECK(token); hex(receipt.data,receipt.len,token);
  dml_cas_admin_request requests[]={
    {.kind=DML_CAS_ADMIN_PRUNE_RECEIPT,.name=bytes("receipt"),.token=bytes(token)},
    {.kind=DML_CAS_ADMIN_PRUNE_OLDER_THAN,.value=1},
    {.kind=DML_CAS_ADMIN_SET_TTL,.enabled=true,.value=10},
    {.kind=DML_CAS_ADMIN_DELETE_REF,.name=bytes("same"),.ref_kind=DML_REF_HEAD}
  };
  for(size_t i=0;i<sizeof(requests)/sizeof(*requests);i++) SERVICE(dml_cas_admin_request_validate(&requests[i],bytes(TARGET),NULL));
  CHECK(dml_cas_admin_request_validate(&requests[0],bytes("{\"backend\":\"plugin\",\"label\":\"other\"}"),NULL)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_cas_admin_request_validate(NULL,bytes(TARGET),NULL)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_cas_admin_request_validate(&requests[0],bytes(TARGET),(dml_service_error *)&requests[0])==DML_SERVICE_INVALID_ARGUMENT);
  dml_cas_admin_request huge=requests[0]; huge.token=(dml_bytes){(const uint8_t *)"00",DML_CAS_RECEIPT_TOKEN_MAX_SIZE+2};
  CHECK(dml_cas_admin_request_validate(&huge,bytes(TARGET),NULL)==DML_SERVICE_INVALID_BOUNDS);
  size_t total=0;
  for(unsigned mode=0;mode<11;mode++) {
    allocations=0; dml_cas_admin *p=NULL;
    if(mode==0)SERVICE(dml_cas_receipt_inspect(s,bytes("receipt"),&out,&error));
    if(mode==1)SERVICE(dml_cas_receipt_inspect_value(bytes("receipt"),(dml_bytes){receipt.data,receipt.len},&out,&error));
    if(mode==2)SERVICE(dml_cas_receipt_list(s,&out,&error));
    if(mode==3)SERVICE(dml_cas_receipt_lookup(s,(dml_bytes){intent.data,intent.len},&out,&error));
    if(mode>=4&&mode<8)SERVICE(dml_cas_admin_open(s,&requests[mode-4],&p,&error));
    if(mode>=8&&mode<10)SERVICE(dml_cas_admin_request_validate(&requests[mode==8?0:2],bytes(TARGET),&error));
    if(mode==10)SERVICE(dml_cas_receipt_lookup_validate((dml_bytes){intent.data,intent.len},bytes(TARGET),&error));
    size_t count=allocations; CHECK(count); total+=count; dml_cas_admin_close(p); dml_buffer_free(&out);
    char sweep[64]; snprintf(sweep,sizeof(sweep),"admin mode %u allocation",mode);
    for(size_t i=1;i<=count;i++) {
      allocations=0; fail_allocation=i; p=NULL; dml_service_code code=DML_SERVICE_OK;
      if(mode==0)code=dml_cas_receipt_inspect(s,bytes("receipt"),&out,&error);
      if(mode==1)code=dml_cas_receipt_inspect_value(bytes("receipt"),(dml_bytes){receipt.data,receipt.len},&out,&error);
      if(mode==2)code=dml_cas_receipt_list(s,&out,&error);
      if(mode==3)code=dml_cas_receipt_lookup(s,(dml_bytes){intent.data,intent.len},&out,&error);
      if(mode>=4&&mode<8)code=dml_cas_admin_open(s,&requests[mode-4],&p,&error);
      if(mode>=8&&mode<10)code=dml_cas_admin_request_validate(&requests[mode==8?0:2],bytes(TARGET),&error);
      if(mode==10)code=dml_cas_receipt_lookup_validate((dml_bytes){intent.data,intent.len},bytes(TARGET),&error);
      resource_fault(sweep,i,code,&error);
      CHECK(!p&&!out.data&&!out.len&&error.cause==DML_OUT_OF_MEMORY);
    }
    fail_allocation=0;
  }
  dml_buffer_free(&intent); free(token);
  printf("CAS admin: metadata-only projections, guards, inclusive expiry, TTL and %zu allocation failures passed.\n",total);
}
typedef struct { publisher io; dml_cas_admin *plan; } admin_reentry;
static dml_service_code admin_reentrant_attempt(void *ctx,dml_service_error *e) {
  admin_reentry *r=ctx; dml_cas_admin_info info={0};
  CHECK(dml_cas_admin_inspect(r->plan,&info,NULL)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_cas_admin_apply(r->plan,pub_attempt,pub_cas,&r->io,NULL)==DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_cas_admin_finish(r->plan,true,NULL)==DML_SERVICE_INVALID_ARGUMENT);
  dml_cas_admin_close(r->plan); /* active handle must survive */
  return pub_attempt(&r->io,e);
}
static dml_service_code admin_reentrant_cas(void *ctx,dml_bytes etag,dml_bytes metadata,bool *published,dml_service_error *e) {
  admin_reentry *r=ctx;
  CHECK(dml_cas_admin_finish(r->plan,true,(dml_service_error *)metadata.data)==DML_SERVICE_INVALID_ARGUMENT);
  return pub_cas(&r->io,etag,metadata,published,e);
}
static void admin_recheck_cases(dml_cas_snapshot *s) {
  dml_cas_admin_request request={.kind=DML_CAS_ADMIN_DELETE_REF,.name=bytes("same"),.ref_kind=DML_REF_HEAD};
  dml_cas_admin *p=admin_plan(s,request); admin_reentry reentry={.io={.cas_result=true,.etag="\"original\""},.plan=p};
  SERVICE(dml_cas_admin_apply(p,admin_reentrant_attempt,admin_reentrant_cas,&reentry,NULL)); SERVICE(dml_cas_admin_finish(p,true,NULL));
  CHECK(dml_cas_admin_recheck(p,s,NULL)==DML_SERVICE_INVALID_ARGUMENT); dml_cas_admin_close(p); dml_buffer_free(&reentry.io.metadata);
  dml_cas_snapshot *missing=NULL,*different=NULL,*disappeared=NULL;
  SERVICE(open_raw(EMPTY,&missing,NULL));
  SERVICE(open_raw(METADATA_PREFIX "\"heads\":{\"same\":{\"ref_kind\":\"head\",\"root\":\"11111111111111111111111111111111\",\"manifest_sha256\":\"" HASH "\",\"stream_sha256\":\"" HASH "\"}},\"tags\":{},\"receipts\":{}}",&different,NULL));
  SERVICE(dml_cas_snapshot_open((dml_bytes){0},(dml_bytes){0},bytes(TARGET),&disappeared,NULL));
  dml_cas_snapshot *latest[]={s,missing,different,disappeared};
  dml_service_code expected[]={DML_SERVICE_CONFLICT,DML_SERVICE_NOT_FOUND,DML_SERVICE_CORE_ERROR,DML_SERVICE_INTEGRITY_ERROR};
  for(unsigned mode=0;mode<4;mode++) {
    p=admin_plan(s,request); publisher io={.etag="\"original\""};
    CHECK(dml_cas_admin_recheck(p,latest[mode],NULL)==DML_SERVICE_INVALID_ARGUMENT);
    CHECK(dml_cas_admin_apply(p,pub_attempt,pub_cas,&io,NULL)==DML_SERVICE_CONFLICT);
    CHECK(dml_cas_admin_recheck(p,latest[mode],NULL)==DML_SERVICE_INVALID_ARGUMENT);
    SERVICE(dml_cas_admin_finish(p,true,NULL)); dml_service_error error={0};
    CHECK(dml_cas_admin_recheck(p,latest[mode],&error)==expected[mode]);
    if(mode==2)CHECK(error.cause==DML_INVALID_STATE);
    CHECK(dml_cas_admin_recheck(p,latest[mode],NULL)==DML_SERVICE_INVALID_ARGUMENT);
    CHECK(io.cas==1&&io.attempts==1&&!admin_info(p).unknown);
    dml_cas_admin_close(p); dml_buffer_free(&io.metadata);
  }
  /* Reinspection allocations cannot authorize a second write or refresh. */
  p=admin_plan(s,request); publisher fault_io={.etag="\"original\""};
  CHECK(dml_cas_admin_apply(p,pub_attempt,pub_cas,&fault_io,NULL)==DML_SERVICE_CONFLICT); SERVICE(dml_cas_admin_finish(p,true,NULL));
  allocations=0; CHECK(dml_cas_admin_recheck(p,s,NULL)==DML_SERVICE_CONFLICT); size_t allocation_count=allocations;
  dml_cas_admin_close(p); dml_buffer_free(&fault_io.metadata); CHECK(allocation_count);
  for(size_t i=1;i<=allocation_count;i++) {
    p=admin_plan(s,request); fault_io=(publisher){.etag="\"original\""};
    CHECK(dml_cas_admin_apply(p,pub_attempt,pub_cas,&fault_io,NULL)==DML_SERVICE_CONFLICT); SERVICE(dml_cas_admin_finish(p,true,NULL));
    allocations=0; fail_allocation=i;
    dml_service_error error={0};
    resource_fault("admin recheck allocation",i,dml_cas_admin_recheck(p,s,&error),&error);
    fail_allocation=0; CHECK(fault_io.cas==1&&!admin_info(p).unknown);
    dml_cas_admin_close(p); dml_buffer_free(&fault_io.metadata);
  }
  /* Exact receipt conflicts compare every byte, not just intent identity. */
  dml_buffer receipt=admin_receipt(); char *token=malloc(receipt.len*2+1); CHECK(token); hex(receipt.data,receipt.len,token);
  dml_cas_admin_request prune={.kind=DML_CAS_ADMIN_PRUNE_RECEIPT,.name=bytes("receipt"),.token=bytes(token)};
  char changed[8192]; CHECK(snprintf(changed,sizeof(changed),"%s",ADMIN_RAW)>0);
  char *timestamp=strstr(changed,"\"created_at\":1"); CHECK(timestamp); timestamp[strlen("\"created_at\":")]='2';
  dml_cas_snapshot *changed_receipt=NULL; SERVICE(open_raw(changed,&changed_receipt,NULL));
  for(unsigned mode=0;mode<3;mode++) {
    p=admin_plan(s,prune); publisher prune_io={.etag="\"original\""};
    CHECK(dml_cas_admin_apply(p,pub_attempt,pub_cas,&prune_io,NULL)==DML_SERVICE_CONFLICT); SERVICE(dml_cas_admin_finish(p,true,NULL));
    dml_service_error error={0};
    CHECK(dml_cas_admin_recheck(p,mode==0?s:mode==1?missing:changed_receipt,&error)==(mode==0?DML_SERVICE_CONFLICT:mode==1?DML_SERVICE_NOT_FOUND:DML_SERVICE_CORE_ERROR));
    if(mode==2)CHECK(error.cause==DML_INVALID_STATE);
    dml_cas_admin_close(p); dml_buffer_free(&prune_io.metadata);
  }
  free(token); dml_buffer_free(&receipt); dml_cas_snapshot_close(changed_receipt);
  p=admin_plan(s,request); publisher io={.etag="\"original\"",.fail_cas=true};
  CHECK(dml_cas_admin_apply(p,pub_attempt,pub_cas,&io,NULL)==DML_SERVICE_TRANSPORT_ERROR); SERVICE(dml_cas_admin_finish(p,true,NULL));
  CHECK(dml_cas_admin_recheck(p,missing,NULL)==DML_SERVICE_INVALID_ARGUMENT&&admin_info(p).unknown);
  dml_cas_admin_close(p); dml_buffer_free(&io.metadata);
  dml_cas_snapshot_close(missing); dml_cas_snapshot_close(different); dml_cas_snapshot_close(disappeared);
}
static void admin_capacity_case(void) {
  /* Deduplicated pointer plans still bound the complete metadata bytes. Make
   * the existing snapshot fit, while one TTL field would exceed 1 MiB. */
  char *raw=malloc(DML_CAS_METADATA_MAX_SIZE+1); CHECK(raw);
  size_t used=(size_t)sprintf(raw,METADATA_PREFIX "\"heads\":{");
  const char *suffix="},\"tags\":{},\"receipts\":{}}";
  size_t row_size=strlen(",\"n00000\":" POINTER), rows=0, positions[3]={0};
  while(used+row_size+strlen(suffix)<DML_CAS_METADATA_MAX_SIZE) {
    positions[0]=positions[1]; positions[1]=positions[2]; positions[2]=used+(rows?2:1)+6;
    int n=snprintf(raw+used,DML_CAS_METADATA_MAX_SIZE+1-used,"%s\"n%05zu\":" POINTER,rows?",":"",rows); CHECK(n>0); used+=(size_t)n; rows++;
  }
  strcpy(raw+used,suffix); used+=strlen(suffix);
  size_t slack=DML_CAS_METADATA_MAX_SIZE-1-used;
  for(size_t i=3;i>0&&slack;i--) {
    size_t count=slack<122?slack:122, at=positions[i-1]; CHECK(at&&at<used);
    memmove(raw+at+count,raw+at,used-at+1); memset(raw+at,'z',count); used+=count; slack-=count;
  }
  CHECK(!slack&&used==DML_CAS_METADATA_MAX_SIZE-1);
  dml_cas_snapshot *s=NULL; SERVICE(open_raw(raw,&s,NULL)); free(raw);
  dml_cas_admin_request r={.kind=DML_CAS_ADMIN_SET_TTL,.enabled=true,.value=UINT64_MAX}; dml_cas_admin *p=NULL;
  CHECK(dml_cas_admin_open(s,&r,&p,NULL)==DML_SERVICE_INVALID_BOUNDS&&!p);
  dml_cas_snapshot_close(s);
}
static void admin_cases(void) {
  dml_cas_snapshot *s=NULL; SERVICE(open_raw(ADMIN_RAW,&s,NULL)); dml_buffer receipt=admin_receipt();
  admin_read_cases(s,receipt); admin_mutation_cases(s,receipt); admin_allocation_cases(s,receipt); admin_recheck_cases(s);
  dml_cas_snapshot_close(s); dml_buffer_free(&receipt); admin_capacity_case();
}
