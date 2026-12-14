/* Packed-specific observer helpers. No contract verdict is computed here. */
static dml_buffer packed_load(const char *path) {
  FILE *f=fopen(path,"rb"); if(!f)exit(2);
  if(fseek(f,0,SEEK_END))exit(2);
  long n=ftell(f); if(n<0||n>1048576)exit(2); rewind(f);
  dml_buffer out={(uint8_t *)malloc((size_t)n+1),(size_t)n}; if(!out.data)exit(2);
  if(fread(out.data,1,out.len,f)!=out.len||fclose(f))exit(2);
  return out;
}
static void packed_observation(const char *op,dml_service_code status,const dml_sync_action *a) {
  bool next=!strcmp(op,"next")&&status==DML_SERVICE_OK;
  printf("{\"op\":\"%s\",\"status\":\"%s\",\"kind\":\"%s\",\"sequence\":%llu,\"pack_count\":%zu,\"row_count\":%zu,\"ranged\":%s,\"start\":%llu,\"end\":%llu,\"recheck\":%s,\"attempted\":%s,\"acknowledged\":%s,\"outcome\":\"%s\",\"failure\":\"%s\"}\n",
      op,dml_service_code_name(status),next?dml_sync_action_name(a->kind):"",
      (unsigned long long)a->sequence,a->packs?a->count:0,a->rows?a->count:0,a->ranged?"true":"false",
      (unsigned long long)a->range_start,(unsigned long long)a->range_end,a->recheck?"true":"false",
      a->attempted?"true":"false",a->acknowledged?"true":"false",next?dml_sync_outcome_name(a->outcome):"",next?dml_service_code_name(a->failure):"");
}
