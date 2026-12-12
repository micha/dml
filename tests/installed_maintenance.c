/* Standalone consumer: compile using ONLY installed headers and libdml.a. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dml/dml.h>
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "installed_maintenance:%d: %s\n", __LINE__, #c); exit(1); } } while (0)
#define OK(c) CHECK((c) == DML_OK)
typedef struct { dml_object_id target; size_t count; } tag_visits;
static dml_status visit_tag(void *context, dml_bytes name, const dml_object_id *target,
                           dml_error *error) {
  (void)error; tag_visits *visits = context;
  CHECK(name.len == 2 && memcmp(name.data, "v0", 2) == 0);
  CHECK(memcmp(target, &visits->target, sizeof(*target)) == 0);
  visits->count++;
  return DML_OK;
}
static dml_status visit_tracking(void *context, dml_bytes remote, dml_bytes name,
                                 const dml_object_id *target, dml_error *error) {
  CHECK(remote.len == 6 && memcmp(remote.data, "origin", 6) == 0);
  return visit_tag(context, name, target, error);
}
static void append_file(FILE *output, const char *path) {
  FILE *input = fopen(path, "rb"); CHECK(input != NULL); uint8_t bytes[256]; size_t n;
  while ((n = fread(bytes, 1, sizeof(bytes), input)) != 0) CHECK(fwrite(bytes, 1, n, output) == n);
  CHECK(!ferror(input) && fclose(input) == 0);
}
static void equal_files(const char *left, const char *right) {
  FILE *a = fopen(left, "rb"), *b = fopen(right, "rb"); CHECK(a != NULL && b != NULL);
  uint8_t x[256], y[256]; size_t n, m;
  do { n = fread(x, 1, sizeof(x), a); m = fread(y, 1, sizeof(y), b);
    CHECK(n == m && memcmp(x, y, n) == 0);
  } while (n != 0);
  CHECK(!ferror(a) && !ferror(b) && fclose(a) == 0 && fclose(b) == 0);
}
static void tag_transport(const char *directory, dml_repo *source, const dml_object_id *tree,
                            const dml_object_id *root) {
  char tree_path[4096], commit_path[4096], wire[4096], scratch[4096], destination[4096];
  CHECK(snprintf(tree_path, sizeof(tree_path), "%s/tree.frame", directory) > 0);
  CHECK(snprintf(commit_path, sizeof(commit_path), "%s/commit.frame", directory) > 0);
  CHECK(snprintf(wire, sizeof(wire), "%s/tag.dmll", directory) > 0);
  CHECK(snprintf(scratch, sizeof(scratch), "%s/scratch", directory) > 0);
  CHECK(snprintf(destination, sizeof(destination), "%s/receiver", directory) > 0);
  dml_txn *txn = NULL; OK(dml_txn_begin(source, DML_TXN_READ, &txn, NULL));
  OK(dml_txn_export_record_file(txn, DML_REC_TREE, tree, tree_path, NULL));
  OK(dml_txn_export_record_file(txn, DML_REC_COMMIT, root, commit_path, NULL)); dml_txn_abort(&txn);
  uint8_t header[40] = {'D', 'M', 'L', 'L', 1, 0, 0, 0, 1}; memcpy(header + 24, root->bytes, 16); header[16] = 2;
  FILE *file = fopen(wire, "wb"); CHECK(file != NULL && fwrite(header, 1, sizeof(header), file) == sizeof(header));
  append_file(file, tree_path); append_file(file, commit_path); CHECK(fclose(file) == 0);
  /* New installed native exporter matches independently assembled bytes. Its
   * selected result owns all roots/hash bytes after the snapshot is released. */
  char exported[4096]; CHECK(snprintf(exported, sizeof(exported), "%s/exported.dmll", directory) > 0);
  dml_export_selection selection = {.kind = DML_REF_TAG, .name = {(const uint8_t *)"v0", 2}};
  dml_object_id roots[2] = {*root, *root};
  dml_export_options options = {.roots = roots, .root_count = 2,
      .selections = &selection, .selection_count = 1, .reachable_only = true};
  dml_export_result captured = {0}, failed = {0}; dml_service_error service = {0};
  OK(dml_txn_begin(source, DML_TXN_READ, &txn, NULL));
  CHECK(dml_txn_export_file(txn, exported, directory, &options, &captured, &service) == DML_SERVICE_OK);
  CHECK(captured.root_count == 1 && captured.record_count == 2 && captured.total_bytes == 152 &&
        memcmp(captured.roots[0].bytes, root->bytes, 16) == 0);
  equal_files(wire, exported);
  CHECK(dml_txn_export_file(txn, exported, directory, &options, &failed, &service) == DML_SERVICE_RESOURCE_ERROR);
  CHECK(service.cause == DML_STORAGE_ERROR && failed.root_count == 0 && failed.total_bytes == 0);
  equal_files(wire, exported); CHECK(remove(exported) == 0);
  dml_object_id missing = {0}; selection.expected = &missing;
  CHECK(dml_txn_export_file(txn, exported, directory, &options, &failed, &service) == DML_SERVICE_CONFLICT);
  CHECK(service.cause == DML_INVALID_STATE && failed.root_count == 0);
  selection.expected = NULL; dml_txn_abort(&txn);
  dml_repo *receiver = NULL; OK(dml_repo_open(destination, &(dml_repo_options){.create = true}, &receiver, NULL));
  dml_bytes tag = {(const uint8_t *)"v0", 2}, operation = {(const uint8_t *)"tag-push", 8};
  dml_bytes remote = {(const uint8_t *)"origin", 6}; dml_object_id out; dml_buffer receipt = {0};
  /* New definition guard is inside receive, even for same-tip and both kinds. */
  dml_bytes backend = {(const uint8_t *)"filesystem", 10}, target = {(const uint8_t *)"A", 1};
  dml_bytes wrong = {(const uint8_t *)"B", 1}, named = {(const uint8_t *)"named", 5};
  dml_repo_stats clean, after_guard;
  OK(dml_txn_begin(receiver, DML_TXN_WRITE, &txn, NULL));
  OK(dml_txn_remote_create(txn, remote, backend, target, NULL)); OK(dml_txn_commit(&txn, NULL));
  OK(dml_txn_begin(receiver, DML_TXN_READ, &txn, NULL)); OK(dml_txn_stats(txn, &clean, NULL)); dml_txn_abort(&txn);
  memset(&out, 0xa5, sizeof(out));
  CHECK(dml_repo_import_file_tracking_remote_expected(receiver, wire, scratch, remote, named, NULL,
    backend, wrong, &out, NULL) == DML_INVALID_STATE);
  CHECK(dml_repo_import_file_tracking_tag_remote_expected(receiver, wire, scratch, remote, named, NULL,
    backend, wrong, &out, NULL) == DML_INVALID_STATE);
  for (size_t i = 0; i < 16; ++i) CHECK(out.bytes[i] == 0xa5);
  OK(dml_txn_begin(receiver, DML_TXN_READ, &txn, NULL)); OK(dml_txn_stats(txn, &after_guard, NULL));
  CHECK(clean.entries == after_guard.entries && after_guard.commits == 0 && after_guard.tracking == 0); dml_txn_abort(&txn);
  OK(dml_repo_import_file_tracking_remote_expected(receiver, wire, scratch, remote, named, NULL, backend, target, &out, NULL));
  OK(dml_repo_import_file_tracking_tag_remote_expected(receiver, wire, scratch, remote, named, NULL, backend, target, &out, NULL));
  CHECK(dml_repo_import_file_tracking_remote_expected(receiver, wire, scratch, remote, named, root, backend, wrong, &out, NULL) == DML_INVALID_STATE);
  OK(dml_txn_begin(receiver, DML_TXN_WRITE, &txn, NULL));
  OK(dml_txn_tracking_ref_delete_expected(txn, remote, named, root, NULL));
  OK(dml_txn_tracking_tag_delete_expected(txn, remote, named, root, NULL));
  size_t guarded_removed; OK(dml_txn_collect_garbage(txn, &guarded_removed, NULL)); CHECK(guarded_removed == 2);
  OK(dml_txn_commit(&txn, NULL));
  OK(dml_repo_import_incremental_file_tag_receipt(receiver, wire, scratch, tag, operation, 10, 0, &out, NULL));
  CHECK(memcmp(out.bytes, root->bytes, 16) == 0);
  OK(dml_repo_import_file_tracking_tag(receiver, wire, scratch, remote, tag, NULL, &out, NULL));
  OK(dml_txn_begin(receiver, DML_TXN_READ, &txn, NULL));
  CHECK(dml_txn_ref_get(txn, tag, &out, NULL) == DML_NOT_FOUND);
  CHECK(dml_txn_tracking_ref_get(txn, remote, tag, &out, NULL) == DML_NOT_FOUND);
  OK(dml_txn_tag_get(txn, tag, &out, NULL)); OK(dml_txn_tracking_tag_get(txn, remote, tag, &out, NULL));
  OK(dml_txn_push_receipt_get(txn, operation, &receipt, NULL));
  CHECK(receipt.len == 120 && receipt.data[4] == 1 && receipt.data[6] == 1 &&
    receipt.data[8] == 10 && receipt.data[80] == 1);
  dml_txn_abort(&txn); dml_bytes digest = {receipt.data + 48, 32};
  CHECK(memcmp(captured.sha256, digest.data, 32) == 0);
  OK(dml_repo_lookup_incremental_file_tag_push_receipt(receiver, operation, tag, root, digest, &out, NULL));
  dml_ref_update single = {DML_REF_TAG, tag, DML_REF_PUT, NULL, root};
  OK(dml_repo_lookup_batch_push_receipt(receiver, operation, &single, 1, digest, NULL));
  CHECK(dml_repo_lookup_incremental_file_push_receipt(receiver, operation, tag, NULL, root, digest, false, &out, NULL) == DML_INVALID_STATE);
  OK(dml_txn_begin(receiver, DML_TXN_WRITE, &txn, NULL));
  OK(dml_txn_tag_delete_expected(txn, tag, root, NULL));
  OK(dml_txn_tracking_tag_delete_expected(txn, remote, tag, root, NULL));
  size_t removed; OK(dml_txn_collect_garbage(txn, &removed, NULL)); CHECK(removed == 2); OK(dml_txn_commit(&txn, NULL));
  OK(dml_repo_lookup_incremental_file_tag_push_receipt(receiver, operation, tag, root, digest, &out, NULL));
  OK(dml_repo_import_incremental_file_tag_receipt(receiver, wire, scratch, tag, operation, 20, 0, &out, NULL));
  OK(dml_txn_begin(receiver, DML_TXN_READ, &txn, NULL));
  CHECK(dml_txn_tag_get(txn, tag, &out, NULL) == DML_NOT_FOUND); dml_txn_abort(&txn);
  OK(dml_txn_begin(receiver, DML_TXN_WRITE, &txn, NULL));
  size_t pruned = 99;
  OK(dml_txn_push_receipt_prune_older_than(txn, 9, &pruned, NULL)); CHECK(pruned == 0);
  OK(dml_txn_push_receipt_prune_older_than(txn, 10, &pruned, NULL)); CHECK(pruned == 1);
  OK(dml_txn_commit(&txn, NULL));
  CHECK(dml_repo_lookup_incremental_file_tag_push_receipt(receiver, operation, tag, root, digest, &out, NULL) == DML_NOT_FOUND);
  CHECK(dml_repo_import_file_expected_force(receiver, wire, scratch, tag, NULL, &out, NULL) == DML_INVALID_ARGUMENT);
  OK(dml_repo_import_file_expected(receiver, wire, scratch, tag, NULL, &out, NULL));
  OK(dml_txn_begin(receiver, DML_TXN_WRITE, &txn, NULL));
  dml_buffer packed = {0}; dml_object_id child;
  dml_object_input input = {.type = DML_REC_COMMIT, .value.commit = {*tree, {root, 1}}};
  OK(dml_object_encode(&input, &packed, NULL));
  OK(dml_txn_put_object(txn, DML_REC_COMMIT, packed.data, packed.len, &child, NULL));
  dml_buffer_free(&packed); OK(dml_txn_ref_update(txn, tag, &child, NULL)); OK(dml_txn_commit(&txn, NULL));
  CHECK(dml_repo_import_file_expected(receiver, wire, scratch, tag, &child, &out, NULL) == DML_INVALID_STATE);
  dml_bytes head_operation = {(const uint8_t *)"head-force", 10};
  OK(dml_repo_import_incremental_file_expected_receipt(receiver, wire, scratch, tag, &child, head_operation, true, 30, 0, &out, NULL));
  CHECK(memcmp(out.bytes, root->bytes, 16) == 0);
  OK(dml_repo_lookup_incremental_file_push_receipt(receiver, head_operation, tag, &child, root, digest, true, &out, NULL));
  CHECK(dml_repo_lookup_incremental_file_push_receipt(receiver, head_operation, tag, &child, root, digest, false, &out, NULL) == DML_INVALID_STATE);
  dml_buffer_free(&receipt);
  /* Installed multi-root ABI: shared tree, parent and child occur only once. */
  char child_path[4096]; CHECK(snprintf(child_path, sizeof(child_path), "%s/child.frame", directory) > 0);
  OK(dml_txn_begin(receiver, DML_TXN_READ, &txn, NULL));
  OK(dml_txn_export_record_file(txn, DML_REC_COMMIT, &child, child_path, NULL)); dml_txn_abort(&txn);
  uint8_t multi[24] = {'D', 'M', 'L', 'L', 1}; multi[8] = 2; multi[16] = 3;
  file = fopen(wire, "wb"); CHECK(file != NULL && fwrite(multi, 1, 24, file) == 24);
  const dml_object_id *first_root = memcmp(root->bytes, child.bytes, 16) < 0 ? root : &child;
  const dml_object_id *second_root = first_root == root ? &child : root;
  CHECK(fwrite(first_root->bytes, 1, 16, file) == 16 && fwrite(second_root->bytes, 1, 16, file) == 16);
  append_file(file, tree_path); append_file(file, commit_path); append_file(file, child_path); CHECK(fclose(file) == 0);
  dml_bytes batch = {(const uint8_t *)"batch", 5};
  dml_ref_update updates[] = {{DML_REF_HEAD, batch, DML_REF_PUT, NULL, &child},
                            {DML_REF_TAG, batch, DML_REF_PUT, NULL, root}};
  dml_object_id union_roots[] = {child, *root, child};
  options = (dml_export_options){.roots = union_roots, .root_count = 3};
  captured = (dml_export_result){0};
  OK(dml_txn_begin(receiver, DML_TXN_READ, &txn, NULL));
  CHECK(dml_txn_export_file(txn, exported, directory, &options, &captured, &service) == DML_SERVICE_OK);
  dml_txn_abort(&txn); equal_files(wire, exported);
  CHECK(captured.root_count == 2 && captured.record_count == 3 && captured.total_bytes == 248);
  /* Receive the native output, not the independently assembled oracle. */
  OK(dml_repo_apply_batch_file_receipt(receiver, exported, scratch, updates, 2, batch, 40, 0, NULL));
  CHECK(remove(exported) == 0);
  OK(dml_txn_begin(receiver, DML_TXN_READ, &txn, NULL));
  OK(dml_txn_push_receipt_get(txn, batch, &receipt, NULL));
  CHECK(receipt.len == 166 && receipt.data[4] == 1 && receipt.data[8] == 40 && receipt.data[6] == 2);
  dml_txn_abort(&txn);
  OK(dml_repo_lookup_batch_push_receipt(receiver, batch, updates, 2, (dml_bytes){receipt.data + 48, 32}, NULL));
  CHECK(dml_repo_import_incremental_file_expected_receipt(receiver, wire, scratch, batch, NULL,
    batch, false, 40, 0, &out, NULL) == DML_INVALID_ARGUMENT); /* Single-ref stream API rejects two roots. */
  OK(dml_repo_import_file_tracking_batch_remote_expected(receiver, wire, scratch, remote, updates, 2, backend, target, NULL));
  CHECK(dml_repo_import_file_tracking_batch_remote_expected(receiver, wire, scratch, remote, updates, 2, backend, target, NULL) == DML_INVALID_STATE);
  updates[0].expected = &child; updates[1].expected = root;
  CHECK(dml_repo_import_file_tracking_batch_remote_expected(receiver, wire, scratch, remote, updates, 2, backend, wrong, NULL) == DML_INVALID_STATE);
  OK(dml_repo_import_file_tracking_batch_remote_expected(receiver, wire, scratch, remote, updates, 2, backend, target, NULL));
  file = fopen(wire, "wb"); memset(multi + 8, 0, 16);
  CHECK(file != NULL && fwrite(multi, 1, 24, file) == 24 && fclose(file) == 0);
  options = (dml_export_options){0}; captured = (dml_export_result){0};
  OK(dml_txn_begin(receiver, DML_TXN_READ, &txn, NULL));
  CHECK(dml_txn_export_file(txn, exported, directory, &options, &captured, &service) == DML_SERVICE_OK);
  CHECK(captured.root_count == 0 && captured.record_count == 0 && captured.total_bytes == 24);
  equal_files(wire, exported); OK(dml_txn_stats(txn, &clean, NULL)); dml_txn_abort(&txn);
  CHECK(dml_repo_import_file_tracking_batch_remote_expected(receiver, wire, scratch, remote, NULL, 0, backend, target, NULL) == DML_INVALID_ARGUMENT);
  CHECK(dml_repo_import_file_tracking_batch_remote_expected(receiver, wire, scratch, remote, updates, 2, backend, target, NULL) == DML_INVALID_PAYLOAD);
  memset(&out, 0xa5, sizeof(out));
  CHECK(dml_repo_import_file(receiver, wire, scratch, &out, NULL) == DML_INVALID_ARGUMENT);
  for (size_t i = 0; i < sizeof(out.bytes); ++i) CHECK(out.bytes[i] == 0xa5);
  OK(dml_txn_begin(receiver, DML_TXN_READ, &txn, NULL)); OK(dml_txn_stats(txn, &after_guard, NULL)); dml_txn_abort(&txn);
  CHECK(clean.entries == after_guard.entries && clean.commits == after_guard.commits && clean.tracking == after_guard.tracking && clean.push_receipts == after_guard.push_receipts);
  updates[0].op = updates[1].op = DML_REF_DELETE; updates[0].target = updates[1].target = NULL;
  dml_bytes batch_delete = {(const uint8_t *)"batch-delete", 12};
  OK(dml_repo_apply_batch_file_receipt(receiver, exported, scratch, updates, 2, batch_delete, 50, 0, NULL));
  CHECK(remove(exported) == 0);
  OK(dml_repo_lookup_batch_push_receipt(receiver, batch, (dml_ref_update[]){
    {DML_REF_TAG, batch, DML_REF_PUT, NULL, root}, {DML_REF_HEAD, batch, DML_REF_PUT, NULL, &child}},
    2, (dml_bytes){receipt.data + 48, 32}, NULL));
  OK(dml_txn_begin(receiver, DML_TXN_WRITE, &txn, NULL));
  OK(dml_txn_push_receipt_delete_expected(txn, batch, (dml_bytes){receipt.data, receipt.len}, NULL));
  OK(dml_txn_commit(&txn, NULL)); dml_buffer_free(&receipt);
  OK(dml_repo_close(&receiver, NULL));
}

static dml_object_id installed_object(dml_txn *tx, dml_object_input input) {
  dml_buffer packed = {0}; dml_object_id id;
  OK(dml_object_encode(&input, &packed, NULL));
  OK(dml_txn_put_object(tx, input.type, packed.data, packed.len, &id, NULL));
  dml_buffer_free(&packed); return id;
}
static void index_error_consumer(const char *directory) {
  char source[4096], clone[4096];
  CHECK(snprintf(source, sizeof(source), "%s/index-error", directory) > 0);
  CHECK(snprintf(clone, sizeof(clone), "%s/index-error-clone", directory) > 0);
  dml_repo *repo = NULL; dml_txn *tx = NULL; dml_buffer packed = {0}; dml_object_id plain, err, out;
  dml_bytes name = {(const uint8_t *)"v0", 2};
  OK(dml_repo_open(source, &(dml_repo_options){.create = true}, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  dml_object_id empty = installed_object(tx, (dml_object_input){.type = DML_REC_TREE});
  dml_object_id base = installed_object(tx, (dml_object_input){.type = DML_REC_COMMIT, .value.commit.tree = empty});
  OK(dml_txn_index_create(tx, name, &base, NULL));
  dml_datum_input input = {.kind = DML_DATUM_STRING, .value.bytes = {(const uint8_t *)"error", 5}};
  OK(dml_datum_encode(&input, &packed, NULL)); OK(dml_txn_put_datum(tx, packed.data, packed.len, &plain, NULL));
  dml_buffer_free(&packed); input = (dml_datum_input){.kind = DML_DATUM_ERROR, .value.target = plain};
  OK(dml_datum_encode(&input, &packed, NULL)); CHECK(packed.len == 56);
  dml_datum_view view; OK(dml_datum_decode(packed.data, packed.len, &view, NULL));
  CHECK(view.kind == DML_DATUM_ERROR && view.count == 1 && view.payload_len == 16);
  OK(dml_datum_view_id(&view, 0, &out, NULL)); CHECK(memcmp(out.bytes, plain.bytes, 16) == 0);
  OK(dml_txn_put_datum(tx, packed.data, packed.len, &err, NULL)); dml_buffer_free(&packed);
  dml_object_id node = installed_object(tx, (dml_object_input){.type = DML_REC_NODE, .value.node = {DML_NODE_ERROR, err}});
  dml_object_id dag = installed_object(tx, (dml_object_input){.type = DML_REC_DAG, .value.dag.root = node});
  dml_tree_entry entry = {name, dag};
  dml_object_id tree = installed_object(tx, (dml_object_input){.type = DML_REC_TREE, .value.tree = {&entry, 1}});
  dml_object_id tip = installed_object(tx, (dml_object_input){.type = DML_REC_COMMIT, .value.commit = {tree, {&base, 1}}});
  OK(dml_txn_index_update(tx, name, &tip, NULL)); OK(dml_txn_index_get(tx, name, &out, NULL));
  CHECK(memcmp(out.bytes, tip.bytes, 16) == 0); tag_visits visits = {.target = tip};
  OK(dml_txn_index_list(tx, visit_tag, &visits, NULL)); CHECK(visits.count == 1);
  dml_repo_stats stats; OK(dml_txn_stats(tx, &stats, NULL));
  CHECK(stats.index == 1 && stats.heads == 0 && stats.tags == 0 && stats.datums == 2);
  size_t removed; OK(dml_txn_collect_garbage(tx, &removed, NULL)); CHECK(removed == 0);
  OK(dml_txn_commit(&tx, NULL)); OK(dml_repo_compact(repo, clone, NULL)); OK(dml_repo_close(&repo, NULL));
  OK(dml_repo_open_readonly(clone, &repo, NULL)); OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL));
  OK(dml_txn_index_get(tx, name, &out, NULL)); CHECK(memcmp(out.bytes, tip.bytes, 16) == 0);
  OK(dml_txn_get_object(tx, DML_REC_NODE, &node, &packed, NULL)); dml_object_view node_view;
  OK(dml_object_decode(packed.data, packed.len, &node_view, NULL));
  CHECK(node_view.node_kind == DML_NODE_ERROR && memcmp(node_view.reference.bytes, err.bytes, 16) == 0);
  dml_buffer_free(&packed); dml_repo_integrity report;
  OK(dml_txn_check_integrity(tx, &report, NULL, NULL, NULL));
  CHECK(report.refs == 1 && report.reachable_objects == 8 && report.broken_reachable_edges == 0);
  dml_txn_abort(&tx); OK(dml_repo_close(&repo, NULL));
  OK(dml_repo_open(source, NULL, &repo, NULL)); OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  OK(dml_txn_index_delete_expected(tx, name, &tip, NULL));
  OK(dml_txn_collect_garbage(tx, &removed, NULL)); CHECK(removed == 8);
  OK(dml_txn_commit(&tx, NULL)); OK(dml_repo_close(&repo, NULL));
}

static void supported_record_boundary(void) {
  const unsigned kinds[] = {0, 7, 8, 9, 10, 11, UINT16_MAX};
  uint8_t record[24] = {'D', 'M', 'L', '1', 1, 0, 1, 0, 24};
  record[20] = 1; OK(dml_record_validate(record, sizeof(record), NULL));
  record[20] = 2;
  CHECK(dml_record_validate(record, sizeof(record), NULL) == DML_UNSUPPORTED_SCHEMA);
  record[20] = 0;
  for (size_t i = 0; i < sizeof(kinds) / sizeof(*kinds); i++) {
    record[6] = (uint8_t)kinds[i]; record[7] = (uint8_t)(kinds[i] >> 8);
    CHECK(dml_record_validate(record, sizeof(record), NULL) == DML_INVALID_KIND);
  }
}

int main(int argc, char **argv) {
  CHECK(argc == 2); supported_record_boundary();
  char source[4096], destination[4096];
  CHECK(snprintf(source, sizeof(source), "%s/source", argv[1]) > 0);
  CHECK(snprintf(destination, sizeof(destination), "%s/clone", argv[1]) > 0);
  dml_repo *repo = NULL; dml_txn *txn = NULL; dml_buffer packed = {0}; dml_object_id id;
  dml_repo_stats before, after;
  OK(dml_repo_open(source, &(dml_repo_options){.create = true}, &repo, NULL));
  uint32_t schema = 0; OK(dml_repo_schema(repo, &schema, NULL)); CHECK(schema == 1 && schema == DML_SCHEMA_VERSION);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  dml_datum_input input = {.kind = DML_DATUM_I64, .value.i64 = 42};
  OK(dml_datum_encode(&input, &packed, NULL)); OK(dml_txn_put_datum(txn, packed.data, packed.len, &id, NULL));
  dml_buffer_free(&packed); OK(dml_txn_stats(txn, &before, NULL));
  CHECK(before.entries == 2 && before.schema == 1 && before.datums == 1 && before.tags == 0);
  dml_object_id tree, commit, selected;
  dml_object_input object = {.type = DML_REC_TREE};
  OK(dml_object_encode(&object, &packed, NULL));
  OK(dml_txn_put_object(txn, DML_REC_TREE, packed.data, packed.len, &tree, NULL));
  dml_buffer_free(&packed);
  object = (dml_object_input){.type = DML_REC_COMMIT, .value.commit.tree = tree};
  OK(dml_object_encode(&object, &packed, NULL));
  OK(dml_txn_put_object(txn, DML_REC_COMMIT, packed.data, packed.len, &commit, NULL));
  dml_buffer_free(&packed);
  dml_bytes tag = {(const uint8_t *)"v0", 2};
  OK(dml_txn_tag_create(txn, tag, &commit, NULL));
  OK(dml_txn_tag_get(txn, tag, &selected, NULL)); CHECK(memcmp(&selected, &commit, sizeof(commit)) == 0);
  tag_visits visits = {.target = commit};
  OK(dml_txn_tag_list(txn, visit_tag, &visits, NULL)); CHECK(visits.count == 1);
  dml_bytes remote = {(const uint8_t *)"origin", 6};
  OK(dml_txn_tracking_ref_advance_expected(txn, remote, tag, &commit, NULL, NULL));
  OK(dml_txn_tracking_tag_advance_expected(txn, remote, tag, &commit, NULL, NULL));
  OK(dml_txn_tracking_tag_advance_expected(txn, remote, tag, &commit, &commit, NULL));
  OK(dml_txn_tracking_tag_get(txn, remote, tag, &selected, NULL)); CHECK(memcmp(&selected, &commit, sizeof(commit)) == 0);
  visits.count = 0; OK(dml_txn_tracking_ref_list(txn, &remote, visit_tracking, &visits, NULL)); CHECK(visits.count == 1);
  visits.count = 0; OK(dml_txn_tracking_tag_list(txn, &remote, visit_tracking, &visits, NULL)); CHECK(visits.count == 1);
  OK(dml_txn_stats(txn, &before, NULL)); CHECK(before.tags == 1 && before.heads == 0 && before.tracking == 2 && before.entries == 7);
  CHECK(dml_repo_compact(repo, destination, NULL) == DML_INVALID_STATE);
  OK(dml_txn_commit(&txn, NULL)); OK(dml_repo_compact(repo, destination, NULL));
  OK(dml_repo_close(&repo, NULL)); OK(dml_repo_open_readonly(destination, &repo, NULL));
  CHECK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL) == DML_INVALID_STATE);
  OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL)); OK(dml_txn_stats(txn, &after, NULL));
  CHECK(after.entries == before.entries && after.datums == before.datums && after.tags == 1 && after.tracking == 2);
  OK(dml_txn_tag_get(txn, tag, &selected, NULL)); CHECK(memcmp(&selected, &commit, sizeof(commit)) == 0);
  visits.count = 0;
  OK(dml_txn_tag_list(txn, visit_tag, &visits, NULL)); CHECK(visits.count == 1);
  CHECK(dml_txn_tag_delete_expected(txn, tag, &commit, NULL) == DML_INVALID_STATE);
  OK(dml_txn_tracking_ref_get(txn, remote, tag, &selected, NULL)); CHECK(memcmp(&selected, &commit, sizeof(commit)) == 0);
  OK(dml_txn_tracking_tag_get(txn, remote, tag, &selected, NULL)); CHECK(memcmp(&selected, &commit, sizeof(commit)) == 0);
  visits.count = 0; OK(dml_txn_tracking_tag_list(txn, NULL, visit_tracking, &visits, NULL)); CHECK(visits.count == 1);
  CHECK(dml_txn_tracking_tag_advance_expected(txn, remote, tag, &commit, &commit, NULL) == DML_INVALID_STATE);
  OK(dml_txn_get_datum(txn, &id, &packed, NULL)); dml_buffer_free(&packed);
  dml_repo_integrity report; OK(dml_txn_check_integrity(txn, &report, NULL, NULL, NULL));
  CHECK(report.refs == 3 && report.reachable_objects == 2 && report.broken_refs == 0);
  CHECK(report.intact_unreachable_objects == 1 && report.invalid_objects == 0 && report.invalid_entries == 0);
  dml_txn_abort(&txn); OK(dml_repo_close(&repo, NULL));
  OK(dml_repo_open(destination, NULL, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  OK(dml_txn_tag_delete_expected(txn, tag, &commit, NULL));
  OK(dml_txn_tracking_ref_delete_expected(txn, remote, tag, &commit, NULL));
  OK(dml_txn_tracking_tag_delete_expected(txn, remote, tag, &commit, NULL));
  size_t removed = 0; OK(dml_txn_collect_garbage(txn, &removed, NULL)); CHECK(removed == 3);
  OK(dml_txn_commit(&txn, NULL)); OK(dml_repo_close(&repo, NULL));
  OK(dml_repo_open_readonly(source, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL));
  OK(dml_txn_tag_get(txn, tag, &selected, NULL)); CHECK(memcmp(&selected, &commit, sizeof(commit)) == 0);
  OK(dml_txn_tracking_tag_get(txn, remote, tag, &selected, NULL)); CHECK(memcmp(&selected, &commit, sizeof(commit)) == 0);
  dml_txn_abort(&txn); tag_transport(argv[1], repo, &tree, &commit); OK(dml_repo_close(&repo, NULL));
  index_error_consumer(argv[1]);
  puts("installed maintenance, index/error, snapshot export, typed tag and atomic multi-root consumer: passed"); return 0;
}
