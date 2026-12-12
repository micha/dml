/* External, C-only DMLM consumer: no private headers or Python dependency. */
#include <dml/manifest.h>
#include <dml/dml.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <direct.h>
#define mkdir_private(p) _mkdir(p)
#else
#include <sys/stat.h>
#define mkdir_private(p) mkdir(p,0700)
#endif
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"installed_manifest:%d: %s\n",__LINE__,#x); exit(1); } } while (0)
#define OK(x) CHECK((x)==DML_OK)
#define SERVICE(x) CHECK((x)==DML_SERVICE_OK)
static dml_object_id put(dml_txn *tx,dml_object_input input) {
  dml_buffer packed={0}; dml_object_id id;
  OK(dml_object_encode(&input,&packed,NULL));
  OK(dml_txn_put_object(tx,input.type,packed.data,packed.len,&id,NULL));
  dml_buffer_free(&packed); return id;
}
static void path(char *out,size_t size,const char *parent,const char *name) {
  CHECK(snprintf(out,size,"%s/%s",parent,name)>0);
}
static void equal_files(const char *a,const char *b) {
  FILE *x=fopen(a,"rb"),*y=fopen(b,"rb"); CHECK(x&&y);
  int left,right;
  do { left=fgetc(x); right=fgetc(y); CHECK(left==right); } while(left!=EOF);
  CHECK(!ferror(x)&&!ferror(y)); CHECK(fclose(x)==0&&fclose(y)==0);
}
int main(int argc,char **argv) {
  CHECK(argc==2); CHECK(mkdir_private(argv[1])==0);
  char repository[4096],stream[4096],manifest_path[4096],assembled[4096],data[4096],inventory[4096],combined[4096];
  path(repository,sizeof(repository),argv[1],"repo"); path(stream,sizeof(stream),argv[1],"source.dmll");
  path(manifest_path,sizeof(manifest_path),argv[1],"manifest"); path(assembled,sizeof(assembled),argv[1],"assembled.dmll");
  path(data,sizeof(data),argv[1],"data"); path(inventory,sizeof(inventory),argv[1],"inventory");
  path(combined,sizeof(combined),argv[1],"union");
  dml_repo *repo=NULL; dml_txn *tx=NULL; dml_repo_options options={.create=true,.map_size=32u<<20};
  OK(dml_repo_open(repository,&options,&repo,NULL)); OK(dml_txn_begin(repo,DML_TXN_WRITE,&tx,NULL));
  dml_object_id tree=put(tx,(dml_object_input){.type=DML_REC_TREE});
  dml_object_input commit={.type=DML_REC_COMMIT}; commit.value.commit.tree=tree;
  dml_object_id base=put(tx,commit); commit.value.commit.parents=(dml_id_array){&base,1};
  dml_object_id child=put(tx,commit),roots[]={child,base};
  OK(dml_txn_commit(&tx,NULL)); OK(dml_txn_begin(repo,DML_TXN_READ,&tx,NULL));
  dml_export_options export={.roots=roots,.root_count=2}; dml_export_result exported={0};
  SERVICE(dml_txn_export_file(tx,stream,argv[1],&export,&exported,NULL));
  dml_manifest_info split={0}; SERVICE(dml_manifest_split(stream,data,manifest_path,argv[1],&split,NULL));
  CHECK(split.root_count==2&&split.record_count==3&&split.total_bytes==exported.total_bytes);
  CHECK(memcmp(split.stream_sha256,exported.sha256,32)==0);
  dml_manifest *manifest=NULL; SERVICE(dml_manifest_open(manifest_path,split.manifest_sha256,&manifest,NULL));
  dml_manifest_info copied={0}; SERVICE(dml_manifest_get_info(manifest,&copied,NULL));
  CHECK(copied.manifest_bytes==split.manifest_bytes&&copied.root_count==2);
  for(size_t i=0;i<3;++i) { bool has=false; dml_manifest_row row={0}; SERVICE(dml_manifest_next(manifest,&has,&row,NULL)); CHECK(has&&row.kind>=2&&row.kind<=6&&row.size>24); }
  bool has=false; dml_manifest_row row={0}; SERVICE(dml_manifest_next(manifest,&has,&row,NULL)); CHECK(!has);
  SERVICE(dml_manifest_assemble(manifest,data,assembled,argv[1],NULL)); equal_files(stream,assembled);
  SERVICE(dml_manifest_inventory(tx,manifest,inventory,argv[1],NULL));
  char inventory_stream[4096]; path(inventory_stream,sizeof(inventory_stream),argv[1],"inventory.dmll");
  SERVICE(dml_manifest_assemble(manifest,inventory,inventory_stream,argv[1],NULL)); equal_files(stream,inventory_stream);
  const char *sources[]={manifest_path}; dml_manifest_info united={0};
  SERVICE(dml_manifest_union(sources,1,data,combined,argv[1],&united,NULL));
  CHECK(united.root_count==2&&united.record_count==3); equal_files(manifest_path,combined);
  dml_capture_result *captured=calloc(1,sizeof(*captured)); CHECK(captured);
  SERVICE(dml_manifest_capture(tx,data,argv[1],&export,true,captured,NULL));
  CHECK(captured->per_root_count==2&&captured->union_manifest.record_count==3);
  CHECK(memcmp(captured->union_manifest.manifest_sha256,split.manifest_sha256,32)==0);
  CHECK(captured->per_root[0].root_count==1&&captured->per_root[1].root_count==1);
  free(captured); captured=calloc(1,sizeof(*captured)); CHECK(captured);
  export.root_count=0; export.roots=NULL;
  SERVICE(dml_manifest_capture(tx,data,argv[1],&export,true,captured,NULL));
  CHECK(captured->union_manifest.root_count==0&&captured->union_manifest.record_count==0&&captured->union_manifest.total_bytes==24&&captured->per_root_count==0);
  free(captured); dml_manifest_close(manifest); dml_txn_abort(&tx); OK(dml_repo_close(&repo,NULL));
  CHECK(copied.root_count==2&&copied.record_count==3);
  puts("Installed manifest parse/build/iterate, split/assemble, typed inventory, deterministic capture/union and empty union passed.");
  return 0;
}
