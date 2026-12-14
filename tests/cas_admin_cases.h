/* Public metadata-only packed receipt/ref administration, shared by installed
 * consumer and native fault subject. No manifest/piece working fixture remains. */
static char *admin_token(const dml_buffer *projection) {
  char *text=malloc(projection->len+1);CHECK(text);memcpy(text,projection->data,projection->len);text[projection->len]=0;
  char *first=strstr(text,"\"token\":\"");CHECK(first);first+=9;char *last=strchr(first,'"');CHECK(last);
  size_t n=(size_t)(last-first);char *token=malloc(n+1);CHECK(token);memcpy(token,first,n);token[n]=0;free(text);return token;
}
static dml_cas_admin_info admin_info(dml_cas_admin *plan) {
  dml_cas_admin_info info={0};SERVICE(dml_cas_admin_inspect(plan,&info,NULL));return info;
}
static void admin_contract(dml_cas_snapshot *snapshot,const dml_buffer *intent,const dml_object_id *root) {
  dml_buffer projection={0},listed={0};SERVICE(dml_cas_receipt_inspect(snapshot,bytes("first"),&projection,NULL));
  SERVICE(dml_cas_receipt_list(snapshot,&listed,NULL));CHECK(listed.len==projection.len+2);dml_buffer_free(&listed);
  char *token=admin_token(&projection);CHECK(strlen(token)>0&&strlen(token)<=DML_CAS_RECEIPT_TOKEN_MAX_SIZE);
  dml_cas_admin_request prune={.kind=DML_CAS_ADMIN_PRUNE_RECEIPT,.name=bytes("first"),.token=bytes(token)};
  dml_cas_admin *plan=NULL;SERVICE(dml_cas_admin_open(snapshot,&prune,&plan,NULL));
  dml_cas_admin_info info=admin_info(plan);CHECK(info.changed&&info.removed==1&&!info.attempted);
  publisher io={.cas_result=true};SERVICE(dml_cas_admin_apply(plan,pub_attempt,pub_cas,&io,NULL));
  SERVICE(dml_cas_admin_finish(plan,true,NULL));info=admin_info(plan);CHECK(info.published&&info.closed&&!info.unknown&&io.cas==1&&io.attempts==1);
  CHECK(dml_cas_admin_apply(plan,pub_attempt,pub_cas,&io,NULL)==DML_SERVICE_INVALID_ARGUMENT);
  dml_cas_admin_close(plan);plan=NULL;
  dml_cas_snapshot *pruned=NULL;SERVICE(dml_cas_snapshot_open((dml_bytes){io.metadata.data,io.metadata.len},bytes("\"original\""),bytes(TARGET),&pruned,NULL));
  CHECK(dml_cas_snapshot_pack_count(pruned)==dml_cas_snapshot_pack_count(snapshot));
  dml_buffer absent={0};CHECK(dml_cas_receipt_inspect(pruned,bytes("first"),&absent,NULL)==DML_SERVICE_NOT_FOUND&&!absent.data);
  dml_buffer_free(&io.metadata);
  for(unsigned mode=0;mode<3;mode++) {
    SERVICE(dml_cas_admin_open(snapshot,&prune,&plan,NULL));io=(publisher){.cas_result=false,.fail_cas=mode==1};
    CHECK(dml_cas_admin_apply(plan,pub_attempt,pub_cas,&io,NULL)==(mode==1?DML_SERVICE_TRANSPORT_ERROR:DML_SERVICE_CONFLICT));
    CHECK(dml_cas_admin_finish(plan,mode!=2,NULL)==(mode==2?DML_SERVICE_TRANSPORT_ERROR:DML_SERVICE_OK));
    info=admin_info(plan);CHECK(info.attempted&&info.unknown==(mode!=0));
    if(!mode) {
      CHECK(dml_cas_admin_recheck(plan,pruned,NULL)==DML_SERVICE_NOT_FOUND);
      CHECK(dml_cas_admin_recheck(plan,snapshot,NULL)==DML_SERVICE_INVALID_ARGUMENT);
    }
    dml_cas_admin_close(plan);plan=NULL;dml_buffer_free(&io.metadata);
  }
  dml_cas_snapshot_close(pruned);
  dml_cas_admin_request age={.kind=DML_CAS_ADMIN_PRUNE_OLDER_THAN,.value=100};
  SERVICE(dml_cas_admin_open(snapshot,&age,&plan,NULL));CHECK(!admin_info(plan).changed);
  io=(publisher){.cas_result=true};SERVICE(dml_cas_admin_apply(plan,pub_attempt,pub_cas,&io,NULL));SERVICE(dml_cas_admin_finish(plan,true,NULL));
  CHECK(!io.cas&&!io.attempts);dml_cas_admin_close(plan);plan=NULL;
  age.value=101;SERVICE(dml_cas_admin_open(snapshot,&age,&plan,NULL));CHECK(admin_info(plan).removed==1);dml_cas_admin_close(plan);plan=NULL;
  dml_cas_admin_request ttl={.kind=DML_CAS_ADMIN_SET_TTL,.enabled=true,.value=1};
  SERVICE(dml_cas_admin_open(snapshot,&ttl,&plan,NULL));io=(publisher){.cas_result=true};
  SERVICE(dml_cas_admin_apply(plan,pub_attempt,pub_cas,&io,NULL));SERVICE(dml_cas_admin_finish(plan,true,NULL));dml_cas_admin_close(plan);plan=NULL;
  dml_cas_snapshot *policy=NULL;SERVICE(dml_cas_snapshot_open((dml_bytes){io.metadata.data,io.metadata.len},bytes("\"original\""),bytes(TARGET),&policy,NULL));
  SERVICE(dml_cas_receipt_inspect(policy,bytes("first"),&listed,NULL));dml_buffer_free(&listed);dml_cas_snapshot_close(policy);dml_buffer_free(&io.metadata);
  dml_cas_admin_request deletion={.kind=DML_CAS_ADMIN_DELETE_REF,.name=bytes("main"),.ref_kind=DML_REF_HEAD,.expected=*root};
  SERVICE(dml_cas_admin_open(snapshot,&deletion,&plan,NULL));io=(publisher){.cas_result=true};
  SERVICE(dml_cas_admin_apply(plan,pub_attempt,pub_cas,&io,NULL));SERVICE(dml_cas_admin_finish(plan,true,NULL));dml_cas_admin_close(plan);plan=NULL;
  dml_cas_snapshot *deleted=NULL;SERVICE(dml_cas_snapshot_open((dml_bytes){io.metadata.data,io.metadata.len},bytes("\"original\""),bytes(TARGET),&deleted,NULL));
  CHECK(dml_cas_snapshot_pack_count(deleted)==dml_cas_snapshot_pack_count(snapshot));
  SERVICE(dml_cas_receipt_lookup(deleted,(dml_bytes){intent->data,intent->len},&listed,NULL));dml_buffer_free(&listed);
  dml_cas_snapshot_close(deleted);dml_buffer_free(&io.metadata);
  memset(deletion.expected.bytes,0,16);dml_service_error error={0};
  CHECK(dml_cas_admin_open(snapshot,&deletion,&plan,&error)==DML_SERVICE_CORE_ERROR&&error.cause==DML_INVALID_STATE&&!plan);
  free(token);dml_buffer_free(&projection);
}
