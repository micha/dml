#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lmdb.h>
#ifdef _WIN32
#include <io.h>
#define native_sync _commit
#else
#include <unistd.h>
#include <sys/stat.h>
#define native_sync fsync
#endif
#include "dml/dml.h"
#include "dml/transfer.h"
#include "../src/repo_internal.h"
#include "../src/encoding.h"
#include "../src/sha256.h"
#define REQUIRE(c) do { if (!(c)) { fprintf(stderr,"%s:%d: %s\n",__FILE__,__LINE__,#c); exit(1); } } while (0)
#define OK(c) REQUIRE((c) == DML_OK)
#define SERVICE(c) REQUIRE((c) == DML_SERVICE_OK)
static size_t allocations, fail_allocation, live_allocations, operations, fail_operation, environments;
static unsigned io_mode;
#ifndef _WIN32
static unsigned cleanup_mode;
static char leftover_index[32768], leftover_directory[32768];
#endif
static bool synthetic, fail_next_commit, fail_after_commit, fail_next_begin, fail_fdopen;
static dml_object_id synthetic_id;
static dml_buffer synthetic_record;
static bool fault(void) { return ++operations == fail_operation; }
void *dml_export_malloc(size_t n) {
  if (++allocations == fail_allocation) return NULL;
  void *p = malloc(n); if (p != NULL) live_allocations++; return p;
}
void dml_export_free(void *p) { if (p != NULL) { REQUIRE(live_allocations != 0); live_allocations--; } free(p); }
int dml_export_env_create(MDB_env **e) { if (fault()) return ENOMEM; int c = mdb_env_create(e); if (!c) environments++; return c; }
int dml_export_env_open(MDB_env *e, const char *p, unsigned f, mdb_mode_t m) {
#ifndef _WIN32
  snprintf(leftover_index,sizeof(leftover_index),"%s",p);
#endif
  return fault() ? EIO : mdb_env_open(e,p,f,m);
}
void dml_export_env_close(MDB_env *e) { REQUIRE(environments != 0); environments--; mdb_env_close(e); }
int dml_export_mapsize(MDB_env *e, size_t n) { return fault() ? EIO : mdb_env_set_mapsize(e,n); }
int dml_export_begin(MDB_env *e, MDB_txn *p, unsigned f, MDB_txn **t) {
  if (fail_next_begin) { fail_next_begin = false; return EIO; }
  return fault() ? EIO : mdb_txn_begin(e,p,f,t);
}
int dml_export_dbi(MDB_txn *t, const char *n, unsigned f, MDB_dbi *d) { return fault() ? EIO : mdb_dbi_open(t,n,f,d); }
int dml_export_get(MDB_txn *t, MDB_dbi d, MDB_val *k, MDB_val *v) { return fault() ? EIO : mdb_get(t,d,k,v); }
int dml_export_put(MDB_txn *t, MDB_dbi d, MDB_val *k, MDB_val *v, unsigned f) { return fault() ? MDB_MAP_FULL : mdb_put(t,d,k,v,f); }
int dml_export_commit(MDB_txn *t) {
  if (fail_next_commit || fault()) { fail_next_commit = false; mdb_txn_abort(t); return EIO; }
  int code = mdb_txn_commit(t);
  if (code == 0 && fail_after_commit) { fail_after_commit = false; fail_next_begin = true; }
  return code;
}
dml_status dml_export_dependencies_open(dml_bytes b, dml_dependency_cursor **c, dml_error *e) {
  if (fault()) { if (e) *e = (dml_error){.code = DML_OUT_OF_MEMORY}; return DML_OUT_OF_MEMORY; }
  return dml_dependencies_open(b,c,e);
}
dml_status dml_export_dependencies_next(dml_dependency_cursor *c, bool *h, dml_record_type *k, dml_object_id *id, dml_error *e) {
  if (fault()) { if (e) *e = (dml_error){.code = DML_STORAGE_ERROR}; return DML_STORAGE_ERROR; }
  return dml_dependencies_next(c,h,k,id,e);
}
dml_status dml_export_borrow(dml_txn *t, dml_record_type k, const dml_object_id *id, size_t n, dml_bytes *b, dml_error *e) {
  if (synthetic && memcmp(id, &synthetic_id, sizeof(*id)) == 0) {
    REQUIRE(synthetic_record.len <= n); *b = (dml_bytes){synthetic_record.data,synthetic_record.len}; return DML_OK;
  }
  return dml_txn_borrow_object(t,k,id,n,b,e);
}
size_t dml_export_fwrite(const void *p, size_t size, size_t n, FILE *f) {
  REQUIRE(size == 1 && n <= 65536);
  if (io_mode == 1) { errno = ENOSPC; return 0; }
  if (io_mode == 2) { errno = EIO; return n ? fwrite(p,size,n-1,f) : 0; }
  if (fault()) { errno = ENOSPC; return 0; }
  return fwrite(p,size,n,f);
}
int dml_export_sync(int fd) {
#ifndef _WIN32
  struct stat info; REQUIRE(fstat(fd,&info) == 0);
  if (io_mode == 4 && S_ISDIR(info.st_mode)) { errno = EIO; return -1; }
#endif
  if (io_mode == 3 || fault()) { errno = EIO; return -1; } return native_sync(fd);
}
FILE *dml_export_fdopen(int fd, const char *mode) {
  if (fail_fdopen) { fail_fdopen = false; errno = ENOMEM; return NULL; }
#ifdef _WIN32
  return _fdopen(fd,mode);
#else
  return fdopen(fd,mode);
#endif
}
int dml_export_remove(const char *path) {
#ifndef _WIN32
  if ((cleanup_mode == 1 && strcmp(path,leftover_index) == 0) ||
      (cleanup_mode == 3 && strcmp(path,leftover_index) != 0)) { cleanup_mode = 0; errno = EACCES; return -1; }
#endif
  return remove(path);
}
int dml_export_rmdir(const char *path) {
#ifndef _WIN32
  snprintf(leftover_directory,sizeof(leftover_directory),"%s",path);
  if (cleanup_mode == 2) { cleanup_mode = 0; errno = EACCES; return -1; }
  return rmdir(path);
#else
  (void)path; return -1;
#endif
}
static dml_bytes name(const char *s) { return (dml_bytes){(const uint8_t *)s,strlen(s)}; }
static dml_object_id put(dml_txn *t, dml_object_input in) {
  dml_buffer b = {0}; dml_object_id id; OK(dml_object_encode(&in,&b,NULL));
  OK(dml_txn_put_object(t,in.type,b.data,b.len,&id,NULL)); dml_buffer_free(&b); return id;
}
static dml_object_id make_commit(dml_txn *t, dml_object_id tree, const dml_object_id *parents, size_t n) {
  return put(t,(dml_object_input){.type=DML_REC_COMMIT,.value.commit={tree,{parents,n}}});
}
static bool empty(const dml_export_result *out) { static const dml_export_result zero; return memcmp(out,&zero,sizeof(*out)) == 0; }
static void absent(const char *p) { FILE *f = fopen(p,"rb"); REQUIRE(f == NULL && errno == ENOENT); }
static void validate_file(const char *p, const dml_export_result *out) {
  FILE *f = fopen(p,"rb"); REQUIRE(f != NULL); dml_sha256_context hash; dml_sha256_init(&hash);
  uint8_t block[65536], digest[32]; uint64_t total = 0; size_t n;
  while ((n = fread(block,1,sizeof(block),f)) != 0) { total += n; dml_sha256_update(&hash,block,n); }
  REQUIRE(!ferror(f) && fclose(f) == 0); dml_sha256_final(&hash,digest);
  REQUIRE(total == out->total_bytes && memcmp(digest,out->sha256,32) == 0);
}
static void failed(dml_txn *t, const char *path, const char *parent, dml_export_options *o, dml_service_code expected) {
  dml_export_result out = {0}; dml_service_error e = {0}; dml_repo_stats before = {0}, after = {0};
  OK(dml_txn_stats(t,&before,NULL));
  dml_service_code s = dml_txn_export_file(t,path,parent,o,&out,&e);
  OK(dml_txn_stats(t,&after,NULL)); REQUIRE(memcmp(&before,&after,sizeof(before)) == 0);
  if (expected != DML_SERVICE_OK && s != expected) fprintf(stderr,"got %s cause %s detail %s\n",dml_service_code_name(s),dml_status_name(e.cause),e.detail);
  REQUIRE(s != DML_SERVICE_OK && (expected == DML_SERVICE_OK || s == expected));
  REQUIRE(empty(&out) && live_allocations == 0 && environments == 0); absent(path);
}
int main(int argc, char **argv) {
  REQUIRE(argc == 5); const char *repo_path = argv[1], *path = argv[2], *parent = argv[3], *variant = argv[4];
  dml_repo *repo = NULL; dml_txn *t = NULL;
  dml_repo_options ro = {.create=true,.map_size=64u*1024u*1024u};
  OK(dml_repo_open(repo_path,&ro,&repo,NULL)); OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL));
  dml_object_id tree = put(t,(dml_object_input){.type=DML_REC_TREE});
  dml_object_id base = make_commit(t,tree,NULL,0);
  dml_object_id left = make_commit(t,tree,&base,1);
  dml_object_id parents[] = {base,left};
  dml_object_id merge = make_commit(t,tree,parents,2);
  dml_object_id other = make_commit(t,tree,&left,1);
  OK(dml_txn_ref_create(t,name("main"),&merge,NULL));
  OK(dml_txn_tag_create(t,name("release"),&other,NULL));
  OK(dml_txn_commit(&t,NULL)); OK(dml_txn_begin(repo,DML_TXN_READ,&t,NULL));
  dml_object_id roots[] = {other,merge,other};
  dml_export_options options = {.roots=roots,.root_count=3}; dml_export_result out = {0}; dml_service_error e = {0};
  if (strcmp(variant,"small-map") == 0 || strcmp(variant,"small-total") == 0 || strcmp(variant,"small-count") == 0) {
    failed(t,path,parent,&options,strcmp(variant,"small-map") == 0 ? DML_SERVICE_RESOURCE_ERROR : DML_SERVICE_INVALID_BOUNDS);
    dml_txn_abort(&t); OK(dml_repo_close(&repo,NULL)); puts("native export reduced bound: passed"); return 0;
  }
  SERVICE(dml_txn_export_file(t,path,parent,&options,&out,&e));
  REQUIRE(out.root_count == 2 && out.record_count == 5 && out.total_bytes > 24);
  REQUIRE(memcmp(out.roots[0].bytes,out.roots[1].bytes,16) < 0); validate_file(path,&out);
  size_t baseline_ops = operations, baseline_alloc = allocations;
  char receiver_path[32768], import_index[32768];
  REQUIRE(snprintf(receiver_path,sizeof(receiver_path),"%s/receiver",parent) > 0);
  REQUIRE(snprintf(import_index,sizeof(import_index),"%s/import-index",parent) > 0);
  dml_repo *receiver = NULL; dml_txn *received = NULL;
  OK(dml_repo_open(receiver_path,&ro,&receiver,NULL));
  dml_ref_update incoming[] = {
    {.kind=DML_REF_HEAD,.name=name("a"),.op=DML_REF_PUT,.target=&merge},
    {.kind=DML_REF_TAG,.name=name("b"),.op=DML_REF_PUT,.target=&other}};
  OK(dml_repo_apply_batch_file_receipt(receiver,path,import_index,incoming,2,name("roundtrip"),1,0,NULL));
  OK(dml_txn_begin(receiver,DML_TXN_READ,&received,NULL));
  dml_repo_stats imported = {0}; OK(dml_txn_stats(received,&imported,NULL));
  REQUIRE(imported.commits == 4 && imported.trees == 1);
  dml_txn_abort(&received); OK(dml_repo_close(&receiver,NULL));
  REQUIRE(remove(path) == 0);
  /* Full deterministic failures at every scratch/cursor/write/sync boundary. */
  for (size_t i = 1; i <= baseline_ops; i++) {
    operations = allocations = 0; fail_operation = i;
    failed(t,path,parent,&options,DML_SERVICE_OK);
  }
  fail_operation = 0;
  for (size_t i = 1; i <= baseline_alloc; i++) {
    operations = allocations = 0; fail_allocation = i;
    failed(t,path,parent,&options,DML_SERVICE_RESOURCE_ERROR);
  }
  fail_allocation = 0;
  for (io_mode = 1; io_mode <= 3; io_mode++) failed(t,path,parent,&options,DML_SERVICE_RESOURCE_ERROR);
#ifndef _WIN32
  io_mode = 4; failed(t,path,parent,&options,DML_SERVICE_RESOURCE_ERROR);
#endif
  io_mode = 0;
  fail_fdopen = true; failed(t,path,parent,&options,DML_SERVICE_RESOURCE_ERROR); REQUIRE(!fail_fdopen);
#ifndef _WIN32
  for (unsigned mode = 1; mode <= 2; mode++) {
    cleanup_mode = mode; out = (dml_export_result){0};
    REQUIRE(dml_txn_export_file(t,path,parent,&options,&out,&e) == DML_SERVICE_RESOURCE_ERROR);
    REQUIRE(empty(&out) && e.cleanup_native_code != 0 && e.cleanup_detail[0] != '\0'); absent(path);
    if (mode == 1) REQUIRE(remove(leftover_index) == 0);
    REQUIRE(rmdir(leftover_directory) == 0);
  }
  fail_fdopen = true; cleanup_mode = 3; out = (dml_export_result){0};
  REQUIRE(dml_txn_export_file(t,path,parent,&options,&out,&e) == DML_SERVICE_RESOURCE_ERROR);
  REQUIRE(!fail_fdopen && cleanup_mode == 0 && empty(&out));
  REQUIRE(e.cause == DML_OUT_OF_MEMORY && e.cleanup_native_code == EACCES);
  REQUIRE(strstr(e.cleanup_detail,"owned snapshot output") != NULL);
  REQUIRE(remove(path) == 0);
#endif
  /* Invalid/null/dirty/aliased outputs cannot create output or change inputs. */
  out = (dml_export_result){0};
  REQUIRE(dml_txn_export_file(NULL,path,parent,&options,&out,&e) == DML_SERVICE_INVALID_ARGUMENT);
  REQUIRE(dml_txn_export_file(t,path,parent,NULL,&out,&e) == DML_SERVICE_INVALID_ARGUMENT);
  REQUIRE(dml_txn_export_file(t,path,parent,&options,NULL,&e) == DML_SERVICE_INVALID_ARGUMENT);
  REQUIRE(dml_txn_export_file(t,path,parent,&options,&out,(dml_service_error *)&out) == DML_SERVICE_INVALID_ARGUMENT);
  REQUIRE(dml_txn_export_file(t,path,parent,&options,(dml_export_result *)t,&e) == DML_SERVICE_INVALID_ARGUMENT);
  options.roots = out.roots; REQUIRE(dml_txn_export_file(t,path,parent,&options,&out,&e) == DML_SERVICE_INVALID_ARGUMENT);
  options.roots = roots; out.total_bytes = 1;
  REQUIRE(dml_txn_export_file(t,path,parent,&options,&out,&e) == DML_SERVICE_INVALID_ARGUMENT && out.total_bytes == 1); absent(path);
  out = (dml_export_result){0}; options.root_count = 257;
  REQUIRE(dml_txn_export_file(t,path,parent,&options,&out,&e) == DML_SERVICE_INVALID_BOUNDS && empty(&out));
  options.root_count = 3;
  /* Expected refs are compared in this snapshot before proposed roots. */
  dml_object_id missing = {{0x91}};
  dml_export_selection selection = {.kind=DML_REF_HEAD,.name=name("main"),.expected=&base};
  options = (dml_export_options){.roots=&missing,.root_count=1,.selections=&selection,.selection_count=1};
  failed(t,path,parent,&options,DML_SERVICE_CONFLICT);
  selection.name = name("absent");
  failed(t,path,parent,&options,DML_SERVICE_NOT_FOUND);
  selection.name = name("main");
  selection.expected = NULL; options.roots = NULL; options.root_count = 0;
  SERVICE(dml_txn_export_file(t,path,parent,&options,&out,&e)); REQUIRE(out.root_count == 1 && memcmp(out.roots,&merge,16) == 0); REQUIRE(remove(path) == 0); out = (dml_export_result){0};
  options = (dml_export_options){.roots=&base,.root_count=1,.reachable_only=true};
  SERVICE(dml_txn_export_file(t,path,parent,&options,&out,&e)); REQUIRE(out.record_count == 2); REQUIRE(remove(path) == 0); out = (dml_export_result){0};
  options.roots = &other;
  SERVICE(dml_txn_export_file(t,path,parent,&options,&out,&e)); REQUIRE(remove(path) == 0); out = (dml_export_result){0};
  options.roots = &missing; failed(t,path,parent,&options,DML_SERVICE_NOT_FOUND);
  /* Borrow injection is test-only, permitting otherwise impossible hash-cycle
   * fixtures while installed code always validates key identity. */
  synthetic_id = missing; synthetic = true;
  OK(dml_object_encode(&(dml_object_input){.type=DML_REC_COMMIT,.value.commit={tree,{&synthetic_id,1}}},&synthetic_record,NULL));
  options.reachable_only = false; failed(t,path,parent,&options,DML_SERVICE_INTEGRITY_ERROR);
  dml_buffer_free(&synthetic_record);
  OK(dml_object_encode(&(dml_object_input){.type=DML_REC_COMMIT,.value.commit={tree,{&missing,0}}},&synthetic_record,NULL));
  /* Missing tree inside selected valid envelope, separate from cycle. */
  synthetic_record.data[20] ^= 0x7f;
  failed(t,path,parent,&options,DML_SERVICE_INTEGRITY_ERROR);
  synthetic_record.data[0] ^= 1;
  failed(t,path,parent,&options,DML_SERVICE_INTEGRITY_ERROR);
  synthetic = false; dml_buffer_free(&synthetic_record);
  options = (dml_export_options){0}; SERVICE(dml_txn_export_file(t,path,parent,&options,&out,&e));
  REQUIRE(out.root_count == 0 && out.record_count == 0 && out.total_bytes == 24); validate_file(path,&out); REQUIRE(remove(path) == 0);
  dml_txn_abort(&t);
  /* Deep all-parent graph + 256 roots uses disk work, not C recursion. */
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL));
  dml_object_id many[256], tip = merge;
  for (size_t i = 0; i < 1024; i++) { tip = make_commit(t,tree,&tip,1); if (i >= 768) many[i-768] = tip; }
  /* Receipt-only retention is historical metadata, never read authority. */
  dml_ref_update update = {.kind=DML_REF_HEAD,.name=name("saved"),.op=DML_REF_PUT,.target=&tip};
  uint8_t digest[32] = {0}; dml_buffer receipt = {0};
  OK(dml_push_receipt_encode(&update,1,(dml_bytes){digest,32},1,&receipt,NULL));
  OK(dml_txn_create_push_receipt(t,name("saved-receipt"),(dml_bytes){receipt.data,receipt.len},NULL));
  dml_buffer_free(&receipt);
  OK(dml_txn_commit(&t,NULL)); OK(dml_txn_begin(repo,DML_TXN_READ,&t,NULL));
  options = (dml_export_options){.roots=&tip,.root_count=1,.reachable_only=true};
  failed(t,path,parent,&options,DML_SERVICE_NOT_FOUND);
  options = (dml_export_options){.roots=many,.root_count=256}; out = (dml_export_result){0};
  fail_next_commit = true; failed(t,path,parent,&options,DML_SERVICE_RESOURCE_ERROR); REQUIRE(!fail_next_commit);
  fail_after_commit = true; failed(t,path,parent,&options,DML_SERVICE_RESOURCE_ERROR);
  REQUIRE(!fail_after_commit && !fail_next_begin);
  SERVICE(dml_txn_export_file(t,path,parent,&options,&out,&e)); REQUIRE(out.root_count == 256 && out.record_count == 1028); validate_file(path,&out); REQUIRE(remove(path) == 0);
  dml_txn_abort(&t);
  /* Wide ordered parents plus a large datum exercise public dependency cursors
   * and enforce 64-KiB writes across a multi-block packed record. */
  OK(dml_txn_begin(repo,DML_TXN_WRITE,&t,NULL));
  uint8_t *payload = calloc(131072,1); REQUIRE(payload != NULL); dml_buffer packed = {0}; dml_object_id datum;
  OK(dml_datum_encode(&(dml_datum_input){.kind=DML_DATUM_BYTES,.value.bytes={payload,131072}},&packed,NULL));
  OK(dml_txn_put_datum(t,packed.data,packed.len,&datum,NULL)); dml_buffer_free(&packed); free(payload);
  dml_object_id node = put(t,(dml_object_input){.type=DML_REC_NODE,.value.node={DML_NODE_LITERAL,datum}});
  dml_object_id dag = put(t,(dml_object_input){.type=DML_REC_DAG,.value.dag={.root=node}});
  dml_tree_entry entry = {.name=name("large"),.dag=dag};
  dml_object_id large_tree = put(t,(dml_object_input){.type=DML_REC_TREE,.value.tree={&entry,1}});
  dml_object_id wide = make_commit(t,large_tree,many,256);
  OK(dml_txn_commit(&t,NULL)); OK(dml_txn_begin(repo,DML_TXN_READ,&t,NULL));
  options = (dml_export_options){.roots=&wide,.root_count=1}; out = (dml_export_result){0};
  SERVICE(dml_txn_export_file(t,path,parent,&options,&out,&e)); REQUIRE(out.total_bytes > 131072 && out.record_count == 1033);
  validate_file(path,&out); REQUIRE(remove(path) == 0);
  dml_txn_abort(&t); OK(dml_repo_close(&repo,NULL));
  REQUIRE(live_allocations == 0 && environments == 0);
  printf("native export: passed (%zu operation + %zu allocation faults, IO/cycle/missing/aliases, 1024 deep/256 roots)\n",baseline_ops,baseline_alloc);
  return 0;
}
