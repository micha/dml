#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <lmdb.h>

#include "dml/dml.h"

static size_t fail_at;
static size_t allocation_count;
static bool fail_put, fail_commit, fail_receipt_put;
static size_t object_puts, head_puts, receipt_puts;
static const dml_bytes stage_ref = {(const uint8_t *)"incoming", sizeof("incoming") - 1};
static const dml_bytes remote = {(const uint8_t *)"origin", sizeof("origin") - 1};
static const dml_bytes review_ref = {(const uint8_t *)"review", sizeof("review") - 1};

static bool fail_allocation(void) {
  return fail_at != 0 && ++allocation_count == fail_at;
}

/* Only the test copies of transfer, repo and object modules call these. */
void *dml_fault_malloc(size_t size) {
  return fail_allocation() ? NULL : malloc(size);
}

void *dml_fault_calloc(size_t count, size_t size) {
  return fail_allocation() ? NULL : calloc(count, size);
}

void *dml_fault_realloc(void *old, size_t size) {
  return fail_allocation() ? NULL : realloc(old, size);
}

static bool key_starts_with(const MDB_val *key, const char *prefix) {
  const size_t size = strlen(prefix);
  return key->mv_size >= size && memcmp(key->mv_data, prefix, size) == 0;
}

int dml_fault_put(MDB_txn *txn, MDB_dbi dbi, MDB_val *key, MDB_val *value, unsigned int flags) {
  const bool receipt = key_starts_with(key, "meta/push-receipts/");
  object_puts += key_starts_with(key, "objects/");
  head_puts += key_starts_with(key, "refs/heads/");
  receipt_puts += receipt;
  return fail_put || (receipt && fail_receipt_put) ? MDB_MAP_FULL : mdb_put(txn, dbi, key, value, flags);
}

int dml_fault_commit(MDB_txn *txn) {
  if (!fail_commit) return mdb_txn_commit(txn);
  mdb_txn_abort(txn); /* LMDB consumes the transaction on a failed commit. */
  return MDB_MAP_FULL;
}

static void require(bool condition, const char *description) {
  if (condition) return;
  fprintf(stderr, "%s\n", description);
  exit(EXIT_FAILURE);
}

static void require_status(dml_status actual, dml_status expected, const dml_error *error,
                            const char *operation) {
  if (actual == expected) return;
  fprintf(stderr, "%s: expected %s, got %s (%s)\n", operation, dml_status_name(expected),
          dml_status_name(actual), error->detail);
  exit(EXIT_FAILURE);
}

static dml_object_id put(dml_txn *txn, dml_object_input input) {
  dml_error error = {0};
  dml_buffer packed = {0};
  require_status(dml_object_encode(&input, &packed, &error), DML_OK, &error, "encoding fixture");
  dml_object_id id;
  require_status(dml_txn_put_object(txn, input.type, packed.data, packed.len, &id, &error),
                 DML_OK, &error, "writing fixture");
  dml_buffer_free(&packed);
  return id;
}

static dml_object_id populate(dml_repo *repo, dml_object_id *tree) {
  dml_error error = {0};
  dml_txn *txn = NULL;
  require_status(dml_txn_begin(repo, DML_TXN_WRITE, &txn, &error), DML_OK, &error, "starting fixture");
  *tree = put(txn, (dml_object_input){.type = DML_REC_TREE});
  dml_object_input input = {.type = DML_REC_COMMIT, .value.commit.tree = *tree};

  /* Enough live export frames and indexed entries to exercise growth. */
  dml_object_id chain[48];
  for (size_t i = 0; i < sizeof(chain) / sizeof(*chain); i++) {
    chain[i] = put(txn, input);
    input.value.commit.parents = (dml_id_array){&chain[i], 1};
  }
  dml_object_id parents[33];
  for (size_t i = 0; i < sizeof(parents) / sizeof(*parents); i++) parents[i] = chain[47 - i];
  input.value.commit.parents = (dml_id_array){parents, sizeof(parents) / sizeof(*parents)};
  dml_object_id root = put(txn, input);
  require_status(dml_txn_commit(&txn, &error), DML_OK, &error, "committing fixture");

  dml_buffer packed = {0};
  require_status(dml_object_encode(&input, &packed, &error), DML_OK, &error, "encoding wide commit");
  allocation_count = 0;
  fail_at = 1;
  dml_status status = dml_record_validate(packed.data, packed.len, &error);
  fail_at = 0;
  require_status(status, DML_OUT_OF_MEMORY, &error, "injecting wide parent validation failure");
  dml_object_view view;
  require_status(dml_object_decode(packed.data, packed.len, &view, &error), DML_OK, &error,
                 "decoding wide commit");
  require(view.count == sizeof(parents) / sizeof(*parents), "parent count changed");
  for (size_t i = 0; i < view.count; i++) {
    dml_object_id id;
    require_status(dml_object_view_parent(&view, i, &id, &error), DML_OK, &error, "reading parent");
    require(memcmp(id.bytes, parents[i].bytes, sizeof(id.bytes)) == 0, "parent order changed");
  }
  dml_buffer_free(&packed);
  parents[32] = parents[0];
  require_status(dml_object_encode(&input, &packed, &error), DML_INVALID_PAYLOAD, &error,
                 "rejecting nonadjacent duplicate in wide commit");
  require(packed.data == NULL && packed.len == 0, "failed wide commit encode changed the output");
  return root;
}

static void require_object(dml_repo *repo, dml_record_type type, const dml_object_id *id,
                           dml_status expected) {
  dml_error error = {0};
  dml_txn *txn = NULL;
  dml_buffer packed = {0};
  require_status(dml_txn_begin(repo, DML_TXN_READ, &txn, &error), DML_OK, &error,
                 "starting verification transaction");
  require_status(dml_txn_get_object(txn, type, id, &packed, &error), expected, &error,
                 "verifying object presence");
  dml_buffer_free(&packed);
  dml_txn_abort(&txn);
}

static void require_ref(dml_repo *repo, dml_bytes name, const dml_object_id *root, dml_status expected) {
  dml_error error = {0};
  dml_txn *txn = NULL;
  dml_object_id target;
  require_status(dml_txn_begin(repo, DML_TXN_READ, &txn, &error), DML_OK, &error,
                 "starting ref verification");
  require_status(dml_txn_ref_get(txn, name, &target, &error), expected, &error, "verifying head");
  if (expected == DML_OK) {
    require(memcmp(target.bytes, root->bytes, sizeof(target.bytes)) == 0, "head has wrong target");
  }
  dml_txn_abort(&txn);
}

static dml_buffer check_export_failures(dml_repo *source, const dml_object_id *root) {
  dml_error error = {0};
  dml_buffer bundle = {0};
  for (size_t attempt = 1; attempt < 32; attempt++) {
    allocation_count = 0;
    fail_at = attempt;
    dml_status status = dml_repo_export_commit(source, root, &bundle, &error);
    fail_at = 0;
    if (status == DML_OK) {
      require(attempt > 1 && allocation_count == attempt - 1 && bundle.len != 0,
              "export fault loop did not cover the expected allocation sequence");
      return bundle;
    }
    require_status(status, DML_OUT_OF_MEMORY, &error, "injecting export allocation failure");
    require(bundle.data == NULL && bundle.len == 0, "failed export did not leave an empty result");
    require_object(source, DML_REC_COMMIT, root, DML_OK);
  }
  require(false, "export did not eventually succeed");
  return bundle;
}

static void check_stage_arguments(dml_repo *dest, dml_bytes bundle) {
  dml_error error = {0};
  dml_object_id out, sentinel;
  memset(sentinel.bytes, 0xa5, sizeof(sentinel.bytes));
  out = sentinel;
  const dml_bytes invalid_names[] = {{0}, {(const uint8_t *)"in\0coming", sizeof("in\0coming") - 1}};
  for (size_t i = 0; i < sizeof(invalid_names) / sizeof(*invalid_names); i++) {
    require_status(dml_repo_import_commit_staged(dest, bundle, invalid_names[i], &out, &error),
                   DML_INVALID_ARGUMENT, &error, "rejecting invalid staging ref name");
  }
  require_status(dml_repo_import_commit_staged(dest, bundle, stage_ref, NULL, &error),
                 DML_INVALID_ARGUMENT, &error, "rejecting null staged import output");
  require_status(dml_repo_import_commit_staged(dest, (dml_bytes){bundle.data, bundle.len - 1},
                                              stage_ref, &out, &error),
                 DML_INVALID_BOUNDS, &error, "rejecting truncated staged bundle");
  dml_txn *txn = NULL;
  require_status(dml_txn_begin(dest, DML_TXN_READ, &txn, &error), DML_OK, &error, "starting active reader");
  require_status(dml_repo_import_commit_staged(dest, bundle, stage_ref, &out, &error),
                 DML_INVALID_STATE, &error, "rejecting staged import with active reader");
  dml_txn_abort(&txn);
  require(memcmp(out.bytes, sentinel.bytes, sizeof(out.bytes)) == 0, "rejected staged import changed the ID");
}

static void check_stage_failures(dml_repo *dest, dml_bytes bundle, const dml_object_id *root,
                                 const dml_object_id *tree) {
  dml_error error = {0};
  dml_object_id sentinel;
  memset(sentinel.bytes, 0xa5, sizeof(sentinel.bytes));
  /* The wide root allocates during both bundle parsing and ref-target validation. */
  for (size_t attempt = 1; attempt < 32; attempt++) {
    allocation_count = 0;
    dml_object_id imported = sentinel;
    fail_at = attempt;
    dml_status status = dml_repo_import_commit_staged(dest, bundle, stage_ref, &imported, &error);
    fail_at = 0;
    if (status == DML_OK) {
      require(attempt > 1 && allocation_count == attempt - 1,
              "staged import fault loop did not cover the expected allocation sequence");
      require(memcmp(imported.bytes, root->bytes, sizeof(imported.bytes)) == 0, "import changed root ID");
      require_ref(dest, stage_ref, root, DML_OK);
      return;
    }
    require_status(status, DML_OUT_OF_MEMORY, &error, "injecting staged import allocation failure");
    require(memcmp(imported.bytes, sentinel.bytes, sizeof(imported.bytes)) == 0,
            "failed staged import changed the result ID");
    require_object(dest, DML_REC_COMMIT, root, DML_NOT_FOUND);
    require_object(dest, DML_REC_TREE, tree, DML_NOT_FOUND);
    require_ref(dest, stage_ref, root, DML_NOT_FOUND);
  }
  require(false, "staged import did not eventually succeed");
}

static void check_apply_failures(dml_repo *dest, dml_bytes bundle, const dml_object_id *root) {
  dml_error error = {0};
  dml_object_id imported;
  require_status(dml_repo_import_commit_tracking(dest, bundle, remote, stage_ref, NULL, &imported, &error),
                 DML_OK, &error, "seeding tracking ref");
  require_status(dml_repo_apply_tracking(dest, remote, stage_ref, NULL, review_ref, NULL, &error),
                 DML_INVALID_ARGUMENT, &error, "missing selected ID");
  fail_put = true;
  dml_status status = dml_repo_apply_tracking(dest, remote, stage_ref, root, review_ref, NULL, &error);
  fail_put = false;
  require_status(status, DML_MAP_FULL, &error, "injecting apply ref write failure");
  require_ref(dest, review_ref, root, DML_NOT_FOUND);

  fail_commit = true;
  status = dml_repo_apply_tracking(dest, remote, stage_ref, root, review_ref, NULL, &error);
  fail_commit = false;
  require_status(status, DML_MAP_FULL, &error, "injecting apply commit failure");
  require_ref(dest, review_ref, root, DML_NOT_FOUND);

  for (size_t attempt = 1; attempt < 32; attempt++) {
    allocation_count = 0;
    fail_at = attempt;
    status = dml_repo_apply_tracking(dest, remote, stage_ref, root, review_ref, NULL, &error);
    fail_at = 0;
    if (status == DML_OK) {
      require(attempt > 1 && allocation_count == attempt - 1, "apply allocation sequence was not exercised");
      require_ref(dest, review_ref, root, DML_OK);
      fail_put = fail_commit = true;
      status = dml_repo_apply_tracking(dest, remote, stage_ref, root, review_ref, root, &error);
      fail_put = fail_commit = false;
      require_status(status, DML_OK, &error, "same-tip apply must neither write nor commit");
      require_ref(dest, review_ref, root, DML_OK);
      return;
    }
    require_status(status, DML_OUT_OF_MEMORY, &error, "injecting apply allocation failure");
    require_ref(dest, review_ref, root, DML_NOT_FOUND);
    require_object(dest, DML_REC_COMMIT, root, DML_OK);
  }
  require(false, "apply did not eventually succeed");
}

static void check_receipt_failures(dml_repo *dest, dml_bytes bundle, const dml_object_id *root,
                                   const dml_object_id *tree) {
  dml_error error = {0};
  dml_object_id sentinel;
  memset(sentinel.bytes, 0xa5, sizeof(sentinel.bytes));
  const dml_bytes id = {(const uint8_t *)"operation-A", sizeof("operation-A") - 1};
  const dml_bytes same_tip_id = {(const uint8_t *)"operation-B", sizeof("operation-B") - 1};
  const dml_bytes first_heads[] = {stage_ref, review_ref};
  for (size_t attempt = 0; attempt < 2; attempt++) {
    dml_object_id out = sentinel;
    object_puts = head_puts = receipt_puts = 0;
    fail_receipt_put = attempt == 0;
    fail_commit = attempt == 1;
    dml_status status = dml_repo_import_commit_expected_receipt(dest, bundle, first_heads[attempt],
                                                                 NULL, id, &out, &error);
    fail_receipt_put = fail_commit = false;
    require_status(status, DML_MAP_FULL, &error, "injecting receipt put or commit failure");
    require(object_puts > 1 && head_puts == 1 && receipt_puts == 1, "fault did not reach a late receipt write");
    require(memcmp(out.bytes, sentinel.bytes, sizeof(out.bytes)) == 0, "failed receipt import changed the output");
    require_ref(dest, first_heads[attempt], root, DML_NOT_FOUND);
    require_object(dest, DML_REC_COMMIT, root, DML_NOT_FOUND);
    require_object(dest, DML_REC_TREE, tree, DML_NOT_FOUND);
  }

  /* A different intent for the same ID would collide if either failed write
   * had left a receipt. Success here also proves the ID wasn't reserved. */
  dml_object_id out;
  require_status(dml_repo_import_commit_expected_receipt(dest, bundle, remote, NULL, id, &out, &error),
                 DML_OK, &error, "publishing after failure with a previously unused operation ID");
  require(memcmp(out.bytes, root->bytes, sizeof(out.bytes)) == 0, "receipt returned wrong root");
  require_ref(dest, remote, root, DML_OK);

  for (size_t attempt = 0; attempt < 2; attempt++) {
    out = sentinel;
    object_puts = head_puts = receipt_puts = 0;
    fail_commit = attempt == 0;
    fail_receipt_put = attempt == 1;
    dml_status status = dml_repo_import_commit_expected_receipt(dest, bundle, remote, root,
                                                                 same_tip_id, &out, &error);
    fail_receipt_put = fail_commit = false;
    require_status(status, DML_MAP_FULL, &error, "same-tip first success requires a durable receipt");
    require(object_puts == 0 && head_puts == 0 && receipt_puts == 1, "same-tip attempt wrote more than its receipt");
    require(memcmp(out.bytes, sentinel.bytes, sizeof(out.bytes)) == 0, "failed same-tip receipt changed the output");
    require_ref(dest, remote, root, DML_OK);
  }
  require_status(dml_repo_import_commit_expected_receipt(dest, bundle, remote, root, same_tip_id, &out, &error),
                 DML_OK, &error, "committing a same-tip receipt after rollback");
  fail_put = fail_commit = true;
  dml_status status = dml_repo_import_commit_expected_receipt(dest, bundle, remote, NULL, id, &out, &error);
  fail_put = fail_commit = false;
  require_status(status, DML_OK, &error, "matching receipt retry must neither write nor commit");
  require(memcmp(out.bytes, root->bytes, sizeof(out.bytes)) == 0, "receipt retry returned wrong root");
}

int main(int argc, char **argv) {
  require(argc == 4, "usage: transfer_faults SOURCE DESTINATION RECEIPT-DESTINATION");
  dml_error error = {0};
  dml_repo *source = NULL;
  dml_repo *dest = NULL;
  dml_repo_options options = {.create = true};
  require_status(dml_repo_open(argv[1], &options, &source, &error), DML_OK, &error, "opening source");
  require_status(dml_repo_open(argv[2], &options, &dest, &error), DML_OK, &error, "opening destination");
  dml_object_id tree;
  dml_object_id root = populate(source, &tree);
  dml_buffer bundle = check_export_failures(source, &root);
  const dml_bytes input = {bundle.data, bundle.len};
  check_stage_arguments(dest, input);
  check_stage_failures(dest, input, &root, &tree);
  check_apply_failures(dest, input, &root);
  require_status(dml_repo_close(&dest, &error), DML_OK, &error, "closing destination");
  require_status(dml_repo_open(argv[3], &options, &dest, &error), DML_OK, &error, "opening receipt destination");
  check_receipt_failures(dest, input, &root, &tree);
  require_status(dml_repo_close(&dest, &error), DML_OK, &error, "closing receipt destination");
  dml_buffer_free(&bundle);
  require_status(dml_repo_close(&source, &error), DML_OK, &error, "closing source");
  return EXIT_SUCCESS;
}
