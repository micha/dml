#include "endpoint_json.h"
#include "dml/cas.h"

static const char *const repo_features[] = {
    "has_batch",  "list_heads",     "push_receipts",      "atomic_batch",
    "force_push", "receipt_expiry", "reachable_recovery", "head_delete",
    "tag_delete", "native_gc",      "staging_admin"};
static bool feature_set(yyjson_val *v, bool cas) {
  const char *const cas_features[] = {"head_batch", "list_page",
                                      "delete_object", "get_range"};
  const char *const *known = cas ? cas_features : repo_features;
  size_t count = cas ? 4 : sizeof(repo_features) / sizeof(*repo_features);
  if (!yyjson_is_arr(v))
    return false;
  unsigned bits = 0;
  for (size_t i = 0; i < yyjson_arr_size(v); ++i) {
    yyjson_val *one = yyjson_arr_get(v, i);
    size_t j = 0;
    for (; j < count && !ep_eq(one, known[j]); ++j) {
    }
    if (j == count || (bits & (1u << j)))
      return false;
    bits |= 1u << j;
  }
  return cas ? (bits & 1u) && ((bits & 6u) == 0 || (bits & 6u) == 6u)
             : (bits & 15u) == 15u;
}
static bool base_limits(yyjson_val *v) {
  return ep_number(GET(v, "piece_max"), (UINT64_C(16) << 20) + 24) &&
         ep_number(GET(v, "manifest_max"), UINT64_C(2) << 30) &&
         ep_number(GET(v, "count_max"), UINT64_C(16777216)) &&
         ep_number(GET(v, "total_max"), UINT64_C(1) << 40) &&
         ep_number(GET(v, "batch_max"), 256);
}
static bool capabilities(dml_endpoint_protocol protocol, yyjson_val *v) {
  if (!ep_identity(GET(v, "identity")))
    return false;
  if (protocol == DML_ENDPOINT_CAS_STORE) {
    yyjson_val *limits = GET(v, "limits");
    uint64_t object, metadata;
    return EF(v, "protocol", "mode", "identity", "checksum", "limits",
              "features") &&
           ep_eq(GET(v, "protocol"), "dml-remote-adapter-v1") &&
           ep_eq(GET(v, "mode"), "cas-store") &&
           ep_eq(GET(v, "checksum"), "sha256") &&
           EF(limits, "object_max", "metadata_max", "batch_max") &&
           ep_uint(GET(limits, "object_max"), &object) &&
           object >= (UINT64_C(2) << 30) &&
           ep_uint(GET(limits, "metadata_max"), &metadata) &&
           metadata >= (UINT64_C(1) << 20) &&
           ep_number(GET(limits, "batch_max"), 256) &&
           feature_set(GET(v, "features"), true);
  }
  yyjson_val *refs = GET(v, "ref_kinds");
  if (!yyjson_is_arr(refs) || yyjson_arr_size(refs) != 2 ||
      !ep_eq(yyjson_arr_get(refs, 0), "head") ||
      !ep_eq(yyjson_arr_get(refs, 1), "tag") ||
      !feature_set(GET(v, "features"), false))
    return false;
  if (protocol == DML_ENDPOINT_SSH)
    return EF(v, "profile", "inventory_scope", "identity", "piece_max",
              "manifest_max", "count_max", "total_max", "ref_kinds", "features",
              "batch_max") &&
           ep_eq(GET(v, "profile"), "dml-incremental-sync-v1") &&
           ep_eq(GET(v, "inventory_scope"), "typed-sha256") && base_limits(v);
  yyjson_val *limits = GET(v, "limits");
  return EF(v, "protocol", "mode", "identity", "limits", "features",
            "ref_kinds") &&
         ep_eq(GET(v, "protocol"), "dml-remote-adapter-v1") &&
         ep_eq(GET(v, "mode"), "repository") &&
         EF(limits, "piece_max", "manifest_max", "count_max", "total_max",
            "batch_max") &&
         base_limits(limits);
}
dml_service_code
dml_endpoint_validate_capabilities(dml_endpoint_protocol protocol,
                                   dml_bytes json, dml_service_error *error) {
  if (ep_overlap(json.data, json.len, error, sizeof(*error)))
    return DML_SERVICE_INVALID_ARGUMENT;
  if (protocol < DML_ENDPOINT_SSH || protocol > DML_ENDPOINT_CAS_STORE ||
      !json.data || !json.len)
    return ep_fail(error, DML_SERVICE_INVALID_ARGUMENT, "protocol kind/input");
  yyjson_doc *doc = NULL;
  dml_service_code code = ep_parse(json, 4096, &doc, error);
  if (code)
    return code == DML_SERVICE_RESOURCE_ERROR ||
                   code == DML_SERVICE_INVALID_BOUNDS
               ? code
               : ep_fail(error, DML_SERVICE_UNSUPPORTED_PROFILE,
                         "capability JSON");
  bool valid = capabilities(protocol, yyjson_doc_get_root(doc));
  yyjson_doc_free(doc);
  if (!valid)
    return ep_fail(error, DML_SERVICE_UNSUPPORTED_PROFILE,
                   "strict current-v1 capabilities");
  dml_service_error_clear(error);
  return DML_SERVICE_OK;
}
static bool counts(yyjson_val *v, const char *const *keys, size_t count) {
  if (!ep_fields(v, keys, count))
    return false;
  for (size_t i = 0; i < count; ++i)
    if (!ep_uint(GET(v, keys[i]), NULL))
      return false;
  return true;
}
#define COUNTS(v, ...)                                                         \
  counts((v), (const char *const[]){__VA_ARGS__},                              \
         sizeof((const char *const[]){__VA_ARGS__}) / sizeof(char *))
static int text_compare(yyjson_val *a, yyjson_val *b) {
  size_t an = yyjson_get_len(a), bn = yyjson_get_len(b), n = an < bn ? an : bn;
  int c = memcmp(yyjson_get_str(a), yyjson_get_str(b), n);
  return c ? c : (an > bn) - (an < bn);
}
static bool maintenance(const char *op, yyjson_val *v) {
  if (!strcmp(op, "gc_inspect")) {
    yyjson_val *r = GET(v, "report"), *s = GET(v, "stats");
    if (!EF(v, "report", "stats", "clean") ||
        !yyjson_is_bool(GET(v, "clean")) ||
        !COUNTS(r, "refs", "broken_refs", "invalid_entries", "invalid_objects",
                "reachable_objects", "broken_reachable_edges",
                "broken_unreachable_edges", "intact_unreachable_objects",
                "broken_unreachable_objects") ||
        !COUNTS(s, "map_size", "page_size", "depth", "branch_pages",
                "leaf_pages", "overflow_pages", "entries", "snapshot_txn_id",
                "last_page_number", "last_txn_id", "max_readers", "num_readers",
                "schema", "datums", "nodes", "dags", "trees", "commits",
                "heads", "tags", "index", "tracking", "named_remotes",
                "push_receipts", "unknown_malformed"))
      return false;
    const char *damage[] = {"broken_refs",
                            "invalid_entries",
                            "invalid_objects",
                            "broken_reachable_edges",
                            "broken_unreachable_edges",
                            "broken_unreachable_objects"};
    bool clean = true;
    uint64_t n = 0;
    for (size_t i = 0; i < 6; ++i) {
      ep_uint(GET(r, damage[i]), &n);
      if (n)
        clean = false;
    }
    return yyjson_get_bool(GET(v, "clean")) == clean;
  }
  if (!strcmp(op, "gc_collect"))
    return COUNTS(v, "removed");
  if (!strcmp(op, "staging_cleanup"))
    return EF(v, "path", "removed_files", "removed_directories",
              "removed_bytes") &&
           ep_text(GET(v, "path")) && ep_uint(GET(v, "removed_files"), NULL) &&
           ep_uint(GET(v, "removed_directories"), NULL) &&
           ep_uint(GET(v, "removed_bytes"), NULL);
  if (strcmp(op, "staging_inspect"))
    return false;
  yyjson_val *tmp = GET(v, "temporary"), *paths = GET(tmp, "paths"),
             *issues = GET(v, "issues");
  if (!EF(v, "profile", "path", "present", "pieces", "manifests", "temporary",
          "issues", "cleanup_allowed", "token") ||
      !ep_eq(GET(v, "profile"), "dml-external-staging-admin-v1") ||
      !ep_text(GET(v, "path")) || !yyjson_is_bool(GET(v, "present")) ||
      !yyjson_is_bool(GET(v, "cleanup_allowed")) ||
      !COUNTS(GET(v, "pieces"), "count", "bytes") ||
      !COUNTS(GET(v, "manifests"), "count", "bytes") ||
      !EF(tmp, "files", "directories", "bytes", "paths") ||
      !ep_uint(GET(tmp, "files"), NULL) ||
      !ep_uint(GET(tmp, "directories"), NULL) ||
      !ep_uint(GET(tmp, "bytes"), NULL) || !yyjson_is_arr(paths) ||
      !yyjson_is_arr(issues))
    return false;
  yyjson_val *prior = NULL;
  for (size_t i = 0; i < yyjson_arr_size(paths); ++i) {
    yyjson_val *p = yyjson_arr_get(paths, i);
    if (!ep_text(p) || (prior && text_compare(prior, p) >= 0))
      return false;
    prior = p;
  }
  prior = NULL;
  for (size_t i = 0; i < yyjson_arr_size(issues); ++i) {
    yyjson_val *p = yyjson_arr_get(issues, i);
    if (!EF(p, "path", "reason") || !ep_text(GET(p, "path")) ||
        !ep_text(GET(p, "reason")))
      return false;
    if (prior) {
      int c = text_compare(GET(prior, "path"), GET(p, "path"));
      if (c > 0 ||
          (!c && text_compare(GET(prior, "reason"), GET(p, "reason")) >= 0))
        return false;
    }
    prior = p;
  }
  bool allowed = yyjson_arr_size(issues) == 0;
  return yyjson_get_bool(GET(v, "cleanup_allowed")) == allowed &&
         (allowed ? ep_hex(GET(v, "token"), 64)
                  : yyjson_is_null(GET(v, "token")));
}
dml_service_code dml_endpoint_validate_result(dml_bytes operation,
                                              dml_bytes json,
                                              dml_service_error *error) {
  if (!operation.data || !operation.len || operation.len > 31 ||
      memchr(operation.data, 0, operation.len) ||
      ep_overlap(operation.data, operation.len, error, sizeof(*error)))
    return DML_SERVICE_INVALID_ARGUMENT;
  char op[32];
  memcpy(op, operation.data, operation.len);
  op[operation.len] = 0;
  if (strcmp(op, "gc_inspect") && strcmp(op, "gc_collect") &&
      strcmp(op, "staging_inspect") && strcmp(op, "staging_cleanup"))
    return ep_fail(error, DML_SERVICE_INVALID_ARGUMENT,
                   "maintenance operation");
  yyjson_doc *doc = NULL;
  dml_service_code code = ep_parse(json, DML_ENDPOINT_ADMIN_MAX, &doc, error);
  if (code)
    return code;
  bool valid = maintenance(op, yyjson_doc_get_root(doc));
  yyjson_doc_free(doc);
  if (!valid)
    return ep_fail(error, DML_SERVICE_PROTOCOL_ERROR, "maintenance result");
  dml_service_error_clear(error);
  return DML_SERVICE_OK;
}
static bool descriptors(yyjson_val *rows, bool tracking) {
  if (!yyjson_is_arr(rows) || yyjson_arr_size(rows) > 256 ||
      (!tracking && !yyjson_arr_size(rows)))
    return false;
  dml_ref_update updates[256];
  dml_object_id expected[256], target[256];
  size_t n = yyjson_arr_size(rows);
  for (size_t i = 0; i < n; ++i) {
    yyjson_val *v = yyjson_arr_get(rows, i);
    if (!EF(v, "kind", "name", "op", "expected", "target") ||
        !ep_name(GET(v, "name")) ||
        (!ep_eq(GET(v, "kind"), "head") && !ep_eq(GET(v, "kind"), "tag")) ||
        (!yyjson_is_null(GET(v, "expected")) &&
         !ep_hex(GET(v, "expected"), 32)) ||
        (!yyjson_is_null(GET(v, "target")) && !ep_hex(GET(v, "target"), 32)))
      return false;
    dml_ref_update *u = &updates[i];
    memset(u, 0, sizeof(*u));
    u->name = ep_bytes(GET(v, "name"));
    u->kind = ep_eq(GET(v, "kind"), "head") ? DML_REF_HEAD : DML_REF_TAG;
    if (ep_eq(GET(v, "op"), "put"))
      u->op = DML_REF_PUT;
    else if (ep_eq(GET(v, "op"), "force_put") && !tracking)
      u->op = DML_REF_FORCE_PUT;
    else if (ep_eq(GET(v, "op"), "delete") && !tracking)
      u->op = DML_REF_DELETE;
    else
      return false;
    if (ep_hex(GET(v, "expected"), 32)) {
      ep_unhex(GET(v, "expected"), expected[i].bytes);
      u->expected = &expected[i];
    }
    if (ep_hex(GET(v, "target"), 32)) {
      ep_unhex(GET(v, "target"), target[i].bytes);
      u->target = &target[i];
    }
    if (tracking && !u->target)
      return false;
  }
  if (tracking) {
    uint8_t digest[32];
    return dml_ref_updates_digest(updates, n, digest, NULL) == DML_OK;
  }
  dml_buffer receipt = {0};
  uint8_t hash[32] = {0};
  dml_status status = dml_push_receipt_encode(updates, n, (dml_bytes){hash, 32},
                                              0, &receipt, NULL);
  if (status == DML_OUT_OF_MEMORY)
    ep_allocation_failed = true;
  bool valid = status == DML_OK;
  dml_buffer_free(&receipt);
  return valid;
}
static bool intent(yyjson_val *v) {
  yyjson_mut_doc *doc = yyjson_mut_doc_new(&ep_allocator);
  if (!doc)
    return false;
  yyjson_mut_val *copy = yyjson_val_mut_copy(doc, v);
  dml_buffer bytes = {0}, normalized = {0};
  dml_service_code code =
      copy ? ep_encode(copy, DML_OPERATION_MAX_SIZE, &bytes, NULL)
           : DML_SERVICE_RESOURCE_ERROR;
  if (!code)
    code = dml_operation_canonicalize(DML_OPERATION_INTENT,
                                      (dml_bytes){bytes.data, bytes.len}, false,
                                      &normalized, NULL);
  if (code == DML_SERVICE_RESOURCE_ERROR)
    ep_allocation_failed = true;
  bool valid = code == DML_SERVICE_OK;
  dml_buffer_free(&bytes);
  dml_buffer_free(&normalized);
  yyjson_mut_doc_free(doc);
  return valid;
}
static bool etag(yyjson_val *v) {
  if (!ep_text(v) || yyjson_get_len(v) < 2 || yyjson_get_len(v) > 256)
    return false;
  const char *s = yyjson_get_str(v);
  size_t n = yyjson_get_len(v);
  if (s[0] != '"' || s[n - 1] != '"')
    return false;
  for (size_t i = 1; i + 1 < n; ++i)
    if (s[i] < 0x21 || s[i] > 0x7e || s[i] == '"')
      return false;
  return true;
}
static bool cas_key(yyjson_val *v, bool deletion) {
  if (!ep_text(v) || !yyjson_get_len(v) || yyjson_get_len(v) > 1024)
    return false;
  if (!deletion)
    return true;
  const char *s = yyjson_get_str(v);
  size_t n = yyjson_get_len(v), prefix = 0;
  if (n == 70 && !memcmp(s, "packs/", 6))
    prefix = 6;
  else
    return false;
  for (size_t i = prefix; i < n; ++i)
    if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f')))
      return false;
  return true;
}
static bool cas_range(yyjson_val *v, uint64_t *length) {
  uint64_t start, end;
  if (!yyjson_is_arr(v) || yyjson_arr_size(v) != 2 ||
      !ep_uint(yyjson_arr_get(v, 0), &start) ||
      !ep_uint(yyjson_arr_get(v, 1), &end) || end < start ||
      end - start >= (UINT64_C(2) << 30))
    return false;
  if (length)
    *length = end - start + 1;
  return true;
}
static bool cursor(yyjson_val *v);
static bool request_shape(dml_endpoint_protocol protocol, yyjson_val *v) {
  yyjson_val *op = GET(v, "op");
  if (!ep_text(op))
    return false;
  if (ep_eq(op, "capabilities"))
    return protocol == DML_ENDPOINT_SSH
               ? EF(v, "op", "profile") &&
                     ep_eq(GET(v, "profile"), "dml-incremental-sync-v1")
               : EF(v, "op", "protocol", "backend", "target",
                    "runtime_options") &&
                     ep_eq(GET(v, "protocol"), "dml-remote-adapter-v1") &&
                     ep_name(GET(v, "backend")) &&
                     yyjson_is_obj(GET(v, "target")) &&
                     yyjson_is_obj(GET(v, "runtime_options"));
  if (ep_eq(op, "close"))
    return EF(v, "op");
  if (protocol == DML_ENDPOINT_CAS_STORE) {
    if (ep_eq(op, "head_batch")) {
      yyjson_val *a = GET(v, "keys");
      if (!EF(v, "op", "keys") || !yyjson_is_arr(a) || !yyjson_arr_size(a) ||
          yyjson_arr_size(a) > 256)
        return false;
      for (size_t i = 0; i < yyjson_arr_size(a); ++i)
        if (!cas_key(yyjson_arr_get(a, i), false))
          return false;
      return true;
    }
    if (ep_eq(op, "get"))
      return cas_key(GET(v, "key"), false) &&
             (EF(v, "op", "key") ||
              (EF(v, "op", "key", "range") && cas_range(GET(v, "range"), NULL)));
    if (ep_eq(op, "head") || ep_eq(op, "delete_object"))
      return EF(v, "op", "key") &&
             cas_key(GET(v, "key"), ep_eq(op, "delete_object"));
    if (ep_eq(op, "get_metadata"))
      return EF(v, "op");
    if (ep_eq(op, "list_page")) {
      uint64_t limit;
      return EF(v, "op", "continuation", "limit") &&
             cursor(GET(v, "continuation")) &&
             ep_uint(GET(v, "limit"), &limit) && limit >= 1 && limit <= 128;
    }
    if (ep_eq(op, "put_immutable")) {
      uint64_t size;
      return EF(v, "op", "key", "size", "sha256") &&
             cas_key(GET(v, "key"), false) && ep_uint(GET(v, "size"), &size) &&
             size > 0 && size <= (UINT64_C(2) << 30) &&
             ep_hex(GET(v, "sha256"), 64);
    }
    if (ep_eq(op, "cas_metadata")) {
      uint64_t size;
      return EF(v, "op", "expected_etag", "size") &&
             (yyjson_is_null(GET(v, "expected_etag")) ||
              etag(GET(v, "expected_etag"))) &&
             ep_uint(GET(v, "size"), &size) && size > 0 &&
             size <= DML_ENDPOINT_ADMIN_MAX;
    }
    return false;
  }
  if (ep_eq(op, "has") || ep_eq(op, "put") || ep_eq(op, "get"))
    return (protocol == DML_ENDPOINT_SSH
                ? EF(v, "op", "kind", "digest", "size", "scope") &&
                      yyjson_is_null(GET(v, "scope"))
                : EF(v, "op", "kind", "digest", "size")) &&
           ep_kind(GET(v, "kind")) && ep_hex(GET(v, "digest"), 64) &&
           ep_size(GET(v, "kind"), GET(v, "size"), !ep_eq(op, "put"));
  if (ep_eq(op, "has_batch")) {
    yyjson_val *a = GET(v, "items");
    if (!EF(v, "op", "kind", "items") || !ep_kind(GET(v, "kind")) ||
        !yyjson_is_arr(a) || !yyjson_arr_size(a) || yyjson_arr_size(a) > 256)
      return false;
    for (size_t i = 0; i < yyjson_arr_size(a); ++i) {
      yyjson_val *one = yyjson_arr_get(a, i);
      if (!EF(one, "digest", "size") || !ep_hex(GET(one, "digest"), 64) ||
          !ep_size(GET(v, "kind"), GET(one, "size"), true))
        return false;
    }
    return true;
  }
  if (ep_eq(op, "tip") || ep_eq(op, "tip_tag"))
    return EF(v, "op", "ref") && ep_name(GET(v, "ref"));
  if (ep_eq(op, "select") || ep_eq(op, "select_tag"))
    return EF(v, "op", "ref", "root") && ep_name(GET(v, "ref")) &&
           ep_hex(GET(v, "root"), 32);
  if (ep_eq(op, "delete_head") || ep_eq(op, "delete_tag"))
    return EF(v, "op", "ref", "expected") && ep_name(GET(v, "ref")) &&
           ep_hex(GET(v, "expected"), 32);
  if (ep_eq(op, "list_heads") || ep_eq(op, "list_refs") ||
      ep_eq(op, "list_receipts") || ep_eq(op, "gc_inspect") ||
      ep_eq(op, "gc_collect") || ep_eq(op, "staging_inspect"))
    return EF(v, "op");
  if (ep_eq(op, "staging_cleanup"))
    return EF(v, "op", "expected", "quiescent") &&
           ep_hex(GET(v, "expected"), 64) &&
           yyjson_is_true(GET(v, "quiescent"));
  if (ep_eq(op, "inventory"))
    return EF(v, "op", "manifest_sha256") &&
           ep_hex(GET(v, "manifest_sha256"), 64);
  if (ep_eq(op, "inspect_receipt"))
    return EF(v, "op", "operation_id") && ep_name(GET(v, "operation_id"));
  if (ep_eq(op, "prune_receipt")) {
    yyjson_val *t = GET(v, "token");
    return EF(v, "op", "operation_id", "token") &&
           ep_name(GET(v, "operation_id")) && yyjson_get_len(t) > 0 &&
           yyjson_get_len(t) <= 524288 && !(yyjson_get_len(t) % 2) &&
           ep_hex(t, yyjson_get_len(t));
  }
  if (ep_eq(op, "prune_receipts_older_than"))
    return EF(v, "op", "cutoff") && ep_uint(GET(v, "cutoff"), NULL);
  if (ep_eq(op, "select_batch"))
    return EF(v, "op", "updates") && descriptors(GET(v, "updates"), true);
  if (ep_eq(op, "publish") || ep_eq(op, "lookup") ||
      ep_eq(op, "publish_batch") || ep_eq(op, "lookup_batch")) {
    yyjson_val *value = GET(v, "intent"), *rows = GET(value, "updates");
    bool scalar = ep_eq(op, "publish") || ep_eq(op, "lookup");
    return EF(v, "op", "intent") && ep_eq(GET(value, "action"), "push") &&
           ep_hex(GET(value, "stream_sha256"), 64) &&
           ep_hex(GET(value, "manifest_sha256"), 64) && intent(value) &&
           (!scalar || (yyjson_arr_size(rows) == 1 &&
                        ep_hex(GET(yyjson_arr_get(rows, 0), "target"), 32)));
  }
  if (ep_eq(op, "recover_select"))
    return EF(v, "op", "ref_kind", "ref", "root", "stream_sha256",
              "manifest_sha256", "updates") &&
           ep_hex(GET(v, "stream_sha256"), 64) &&
           ep_hex(GET(v, "manifest_sha256"), 64) &&
           ((yyjson_is_null(GET(v, "updates")) &&
             (ep_eq(GET(v, "ref_kind"), "head") ||
              ep_eq(GET(v, "ref_kind"), "tag")) &&
             ep_name(GET(v, "ref")) && ep_hex(GET(v, "root"), 32)) ||
            (yyjson_is_null(GET(v, "ref_kind")) &&
             yyjson_is_null(GET(v, "ref")) && yyjson_is_null(GET(v, "root")) &&
             descriptors(GET(v, "updates"), true)));
  return false;
}
static size_t request_max(yyjson_val *v) {
  yyjson_val *op = GET(v, "op");
  if (ep_eq(op, "prune_receipt"))
    return DML_ENDPOINT_ADMIN_MAX;
  if (ep_eq(op, "has_batch") || ep_eq(op, "head_batch"))
    return DML_ENDPOINT_BLOCK_MAX;
  if (ep_eq(op, "select_batch") || ep_eq(op, "publish_batch") ||
      ep_eq(op, "lookup_batch") || ep_eq(op, "recover_select") ||
      ep_eq(op, "publish") || ep_eq(op, "lookup"))
    return DML_OPERATION_MAX_SIZE;
  return 4096;
}
dml_service_code dml_endpoint_validate_request(dml_endpoint_protocol protocol,
                                               dml_bytes json,
                                               dml_service_error *error) {
  if (ep_overlap(json.data, json.len, error, sizeof(*error)))
    return DML_SERVICE_INVALID_ARGUMENT;
  if (protocol < DML_ENDPOINT_SSH || protocol > DML_ENDPOINT_CAS_STORE)
    return ep_fail(error, DML_SERVICE_INVALID_ARGUMENT, "protocol kind");
  ep_allocation_failed = false;
  yyjson_doc *doc = NULL;
  dml_service_code code = ep_parse(json, DML_ENDPOINT_ADMIN_MAX, &doc, error);
  if (code)
    return code;
  yyjson_val *v = yyjson_doc_get_root(doc);
  bool valid = request_shape(protocol, v), bound = json.len <= request_max(v);
  yyjson_doc_free(doc);
  if (!bound)
    return ep_fail(error, DML_SERVICE_INVALID_BOUNDS, "request envelope");
  if (!valid)
    return ep_fail(error,
                   ep_allocation_failed ? DML_SERVICE_RESOURCE_ERROR
                                        : DML_SERVICE_PROTOCOL_ERROR,
                   "request schema");
  dml_service_error_clear(error);
  return DML_SERVICE_OK;
}
static bool ref_map(yyjson_val *v) {
  if (!yyjson_is_obj(v))
    return false;
  yyjson_obj_iter it = yyjson_obj_iter_with(v);
  yyjson_val *k;
  while ((k = yyjson_obj_iter_next(&it)))
    if (!ep_name(k) || !ep_hex(yyjson_obj_iter_get_val(k), 32))
      return false;
  return true;
}
static bool bounded_positive(yyjson_val *v, uint64_t maximum) {
  uint64_t n;
  return ep_uint(v, &n) && n > 0 && n <= maximum;
}
static bool cas_head(yyjson_val *v) {
  return (EF(v, "exists") && yyjson_is_false(GET(v, "exists"))) ||
         (EF(v, "exists", "size", "sha256") &&
          yyjson_is_true(GET(v, "exists")) &&
          bounded_positive(GET(v, "size"), UINT64_C(2) << 30) &&
          ep_hex(GET(v, "sha256"), 64));
}
static bool cursor(yyjson_val *v) {
  if (yyjson_is_null(v))
    return true;
  if (!ep_text(v) || !yyjson_get_len(v) || yyjson_get_len(v) > 2048)
    return false;
  const char *s = yyjson_get_str(v);
  for (size_t i = 0; i < yyjson_get_len(v); ++i)
    if (s[i] < 0x21 || s[i] > 0x7e)
      return false;
  return true;
}
static bool cas_reply(yyjson_val *req, yyjson_val *v) {
  yyjson_val *op = GET(req, "op");
  if (ep_eq(op, "head"))
    return cas_head(v);
  if (ep_eq(op, "head_batch")) {
    if (!yyjson_is_arr(v) ||
        yyjson_arr_size(v) != yyjson_arr_size(GET(req, "keys")))
      return false;
    for (size_t i = 0; i < yyjson_arr_size(v); ++i)
      if (!cas_head(yyjson_arr_get(v, i)))
        return false;
    return true;
  }
  if (ep_eq(op, "get")) {
    uint64_t length;
    return EF(v, "size", "sha256") &&
           bounded_positive(GET(v, "size"), UINT64_C(2) << 30) &&
           ep_hex(GET(v, "sha256"), 64) &&
           (!GET(req, "range") ||
            (cas_range(GET(req, "range"), &length) &&
             ep_number(GET(v, "size"), length)));
  }
  if (ep_eq(op, "get_metadata"))
    return (EF(v, "exists") && yyjson_is_false(GET(v, "exists"))) ||
           (EF(v, "exists", "etag", "size") &&
            yyjson_is_true(GET(v, "exists")) && etag(GET(v, "etag")) &&
            bounded_positive(GET(v, "size"), DML_ENDPOINT_ADMIN_MAX));
  if (ep_eq(op, "put_immutable"))
    return EF(v, "created") && yyjson_is_bool(GET(v, "created"));
  if (ep_eq(op, "cas_metadata"))
    return EF(v, "published") && yyjson_is_bool(GET(v, "published"));
  if (ep_eq(op, "delete_object") || ep_eq(op, "close"))
    return yyjson_is_null(v);
  if (ep_eq(op, "list_page")) {
    yyjson_val *rows = GET(v, "objects"), *next = GET(v, "continuation");
    uint64_t limit = 0;
    ep_uint(GET(req, "limit"), &limit);
    if (!EF(v, "objects", "continuation") || !yyjson_is_arr(rows) ||
        yyjson_arr_size(rows) > limit || !cursor(next) ||
        (!yyjson_is_null(next) &&
         (!yyjson_arr_size(rows) ||
          yyjson_equals(next, GET(req, "continuation")))))
      return false;
    yyjson_val *previous = NULL;
    for (size_t i = 0; i < yyjson_arr_size(rows); ++i) {
      yyjson_val *row = yyjson_arr_get(rows, i), *key = GET(row, "key");
      uint64_t size;
      if (!EF(row, "key", "size") || !ep_text(key) || !yyjson_get_len(key) ||
          yyjson_get_len(key) > 1024 || !ep_uint(GET(row, "size"), &size) ||
          size > INT64_MAX || (previous && text_compare(previous, key) >= 0))
        return false;
      previous = key;
    }
    return true;
  }
  return false;
}
static bool roots_and_pointers(yyjson_val *req, yyjson_val *v) {
  yyjson_val *rows = GET(req, "updates"), *roots = GET(v, "roots"),
             *pointers = GET(v, "pointers");
  if (!EF(v, "roots", "pointers", "manifest_sha256", "stream_sha256") ||
      !yyjson_is_arr(roots) || !yyjson_is_arr(pointers) ||
      yyjson_arr_size(roots) > 256 || yyjson_arr_size(pointers) > 256 ||
      !ep_hex(GET(v, "manifest_sha256"), 64) ||
      !ep_hex(GET(v, "stream_sha256"), 64))
    return false;
  for (size_t i = 0; i < yyjson_arr_size(roots); ++i) {
    yyjson_val *root = yyjson_arr_get(roots, i);
    bool found = false;
    if (!ep_hex(root, 32) ||
        (i && text_compare(yyjson_arr_get(roots, i - 1), root) >= 0))
      return false;
    for (size_t j = 0; j < yyjson_arr_size(rows); ++j)
      if (yyjson_equals(root, GET(yyjson_arr_get(rows, j), "target")))
        found = true;
    if (!found)
      return false;
  }
  for (size_t j = 0; j < yyjson_arr_size(rows); ++j) {
    yyjson_val *row = yyjson_arr_get(rows, j);
    bool found_root = false, found_pointer = false;
    for (size_t i = 0; i < yyjson_arr_size(roots); ++i)
      if (yyjson_equals(GET(row, "target"), yyjson_arr_get(roots, i)))
        found_root = true;
    for (size_t i = 0; i < yyjson_arr_size(pointers); ++i) {
      yyjson_val *p = yyjson_arr_get(pointers, i);
      if (yyjson_equals(GET(p, "root"), GET(row, "target")) &&
          yyjson_equals(GET(p, "ref_kind"), GET(row, "kind")))
        found_pointer = true;
    }
    if (!found_root || !found_pointer)
      return false;
  }
  for (size_t i = 0; i < yyjson_arr_size(pointers); ++i) {
    yyjson_val *p = yyjson_arr_get(pointers, i);
    bool found = false;
    if (!EF(p, "ref_kind", "root", "manifest_sha256", "stream_sha256") ||
        !ep_hex(GET(p, "root"), 32) || !ep_hex(GET(p, "manifest_sha256"), 64) ||
        !ep_hex(GET(p, "stream_sha256"), 64))
      return false;
    for (size_t j = 0; j < yyjson_arr_size(rows); ++j) {
      yyjson_val *row = yyjson_arr_get(rows, j);
      if (yyjson_equals(GET(p, "root"), GET(row, "target")) &&
          yyjson_equals(GET(p, "ref_kind"), GET(row, "kind")))
        found = true;
    }
    if (!found)
      return false;
    if (i) {
      yyjson_val *prior = yyjson_arr_get(pointers, i - 1);
      int c = text_compare(GET(prior, "ref_kind"), GET(p, "ref_kind"));
      if (c > 0 ||
          (!c && text_compare(GET(prior, "root"), GET(p, "root")) >= 0))
        return false;
    }
  }
  return true;
}
static bool batch_reply(yyjson_val *req, yyjson_val *v) {
  if (!EF(v, "heads", "tags") || !ref_map(GET(v, "heads")) ||
      !ref_map(GET(v, "tags")))
    return false;
  yyjson_val *rows = GET(GET(req, "intent"), "updates");
  size_t count = 0;
  for (size_t i = 0; i < yyjson_arr_size(rows); ++i) {
    yyjson_val *row = yyjson_arr_get(rows, i);
    if (ep_eq(GET(row, "op"), "delete"))
      continue;
    yyjson_val *map =
        GET(v, ep_eq(GET(row, "kind"), "head") ? "heads" : "tags");
    if (!yyjson_equals(GET(map, yyjson_get_str(GET(row, "name"))),
                       GET(row, "target")))
      return false;
    ++count;
  }
  return yyjson_obj_size(GET(v, "heads")) + yyjson_obj_size(GET(v, "tags")) ==
         count;
}
static bool id_equals(yyjson_val *v, const uint8_t *bytes, size_t n) {
  if (!ep_hex(v, n * 2))
    return false;
  uint8_t decoded[32];
  if (n > sizeof(decoded))
    return false;
  ep_unhex(v, decoded);
  return !memcmp(decoded, bytes, n);
}
static bool receipt_reply(yyjson_val *v) {
  yyjson_val *token = GET(v, "token"), *updates = GET(v, "updates"),
             *roots = GET(v, "roots");
  size_t length = yyjson_get_len(token);
  uint64_t created;
  if (!EF(v, "profile", "operation_id", "created_at", "updates",
          "updates_sha256", "roots", "stream_sha256", "token") ||
      !ep_eq(GET(v, "profile"), "dml-push-receipt-v1") ||
      !ep_name(GET(v, "operation_id")) ||
      !ep_uint(GET(v, "created_at"), &created) || !yyjson_is_arr(updates) ||
      !yyjson_is_arr(roots) || !length || length > 524288 || (length & 1) ||
      !ep_hex(token, length))
    return false;
  uint8_t *bytes = ep_malloc(length / 2);
  if (!bytes)
    return false;
  ep_unhex(token, bytes);
  if (yyjson_is_null(GET(v, "stream_sha256"))) {
    dml_buffer projection = {0}; dml_service_error error = {0};
    yyjson_val *id = GET(v, "operation_id");
    dml_service_code code = dml_cas_receipt_inspect_value(
        (dml_bytes){(const uint8_t *)yyjson_get_str(id), yyjson_get_len(id)},
        (dml_bytes){bytes, length / 2}, &projection, &error);
    yyjson_doc *doc = !code ? yyjson_read_opts((char *)projection.data, projection.len,
        YYJSON_READ_NUMBER_AS_RAW, &ep_allocator, NULL) : NULL;
    if (code == DML_SERVICE_RESOURCE_ERROR || (!code && !doc)) ep_allocation_failed = true;
    bool valid = doc && yyjson_equals(v, yyjson_doc_get_root(doc));
    yyjson_doc_free(doc); dml_buffer_free(&projection); free(bytes);
    return valid;
  }
  dml_push_receipt_view *view = NULL;
  dml_status status =
      dml_push_receipt_view_open((dml_bytes){bytes, length / 2}, &view, NULL);
  if (status == DML_OUT_OF_MEMORY)
    ep_allocation_failed = true;
  bool valid = status == DML_OK;
  dml_push_receipt_info info = {0};
  if (valid)
    valid = dml_push_receipt_view_info(view, &info, NULL) == DML_OK &&
            info.created_at == created &&
            yyjson_arr_size(updates) == info.update_count &&
            yyjson_arr_size(roots) == info.root_count &&
            id_equals(GET(v, "updates_sha256"), info.updates_sha256, 32) &&
            id_equals(GET(v, "stream_sha256"), info.stream_sha256, 32);
  for (size_t i = 0; valid && i < info.root_count; ++i)
    valid = id_equals(yyjson_arr_get(roots, i), info.roots[i].bytes, 16);
  size_t position = 0;
  for (size_t i = 0; valid && i < info.update_count; ++i) {
    dml_push_receipt_update row = {0};
    bool found = false;
    yyjson_val *r = yyjson_arr_get(updates, i);
    valid =
        dml_push_receipt_view_next(view, &position, &row, &found, NULL) ==
            DML_OK &&
        found && EF(r, "kind", "name", "op", "expected", "target") &&
        ep_eq(GET(r, "kind"), row.kind == DML_REF_HEAD ? "head" : "tag") &&
        ep_text(GET(r, "name")) &&
        yyjson_get_len(GET(r, "name")) == row.name.len &&
        !memcmp(yyjson_get_str(GET(r, "name")), row.name.data, row.name.len) &&
        ep_eq(GET(r, "op"), row.op == DML_REF_PUT         ? "put"
                            : row.op == DML_REF_FORCE_PUT ? "force_put"
                                                          : "delete") &&
        (row.expected_present
             ? id_equals(GET(r, "expected"), row.expected.bytes, 16)
             : yyjson_is_null(GET(r, "expected"))) &&
        (row.target_present ? id_equals(GET(r, "target"), row.target.bytes, 16)
                            : yyjson_is_null(GET(r, "target")));
  }
  dml_push_receipt_view_close(&view);
  free(bytes);
  return valid;
}
static bool reply_value(dml_endpoint_protocol protocol, yyjson_val *req,
                        yyjson_val *v) {
  yyjson_val *op = GET(req, "op");
  if (ep_eq(op, "capabilities"))
    return capabilities(protocol, v);
  if (protocol == DML_ENDPOINT_CAS_STORE)
    return cas_reply(req, v);
  if (ep_eq(op, "gc_inspect") || ep_eq(op, "gc_collect") ||
      ep_eq(op, "staging_inspect") || ep_eq(op, "staging_cleanup"))
    return maintenance(yyjson_get_str(op), v);
  if (ep_eq(op, "has"))
    return yyjson_is_bool(v);
  if (ep_eq(op, "has_batch")) {
    if (!yyjson_is_arr(v) ||
        yyjson_arr_size(v) != yyjson_arr_size(GET(req, "items")))
      return false;
    for (size_t i = 0; i < yyjson_arr_size(v); ++i)
      if (!yyjson_is_bool(yyjson_arr_get(v, i)))
        return false;
    return true;
  }
  if (ep_eq(op, "tip") || ep_eq(op, "tip_tag"))
    return ep_hex(v, 32);
  if (ep_eq(op, "list_heads"))
    return ref_map(v);
  if (ep_eq(op, "list_refs"))
    return EF(v, "heads", "tags") && ref_map(GET(v, "heads")) &&
           ref_map(GET(v, "tags"));
  if (ep_eq(op, "publish_batch") || ep_eq(op, "lookup_batch"))
    return batch_reply(req, v);
  if (ep_eq(op, "get") && protocol != DML_ENDPOINT_CAS_STORE)
    return EF(v, "size") && ep_size(GET(req, "kind"), GET(v, "size"), false) &&
           (yyjson_is_null(GET(req, "size")) ||
            yyjson_equals(GET(req, "size"), GET(v, "size")));
  if (ep_eq(op, "select") || ep_eq(op, "select_tag") ||
      (ep_eq(op, "recover_select") && yyjson_is_null(GET(req, "updates"))))
    return EF(v, "root", "manifest_sha256", "stream_sha256") &&
           yyjson_equals(GET(v, "root"), GET(req, "root")) &&
           ep_hex(GET(v, "manifest_sha256"), 64) &&
           ep_hex(GET(v, "stream_sha256"), 64) &&
           (!ep_eq(op, "recover_select") ||
            (yyjson_equals(GET(v, "manifest_sha256"),
                           GET(req, "manifest_sha256")) &&
             yyjson_equals(GET(v, "stream_sha256"),
                           GET(req, "stream_sha256"))));
  if (ep_eq(op, "select_batch") || ep_eq(op, "recover_select"))
    return roots_and_pointers(req, v) &&
           (!ep_eq(op, "recover_select") ||
            (yyjson_equals(GET(v, "manifest_sha256"),
                           GET(req, "manifest_sha256")) &&
             yyjson_equals(GET(v, "stream_sha256"),
                           GET(req, "stream_sha256"))));
  if (ep_eq(op, "publish") || ep_eq(op, "lookup"))
    return yyjson_arr_size(GET(GET(req, "intent"), "updates")) == 1 &&
           yyjson_equals(
               v, GET(yyjson_arr_get(GET(GET(req, "intent"), "updates"), 0),
                      "target"));
  if (ep_eq(op, "prune_receipts_older_than"))
    return ep_uint(v, NULL);
  if (ep_eq(op, "close") || ep_eq(op, "put") || ep_eq(op, "inventory") ||
      ep_eq(op, "delete_head") || ep_eq(op, "delete_tag") ||
      ep_eq(op, "prune_receipt"))
    return yyjson_is_null(v);
  if (ep_eq(op, "inspect_receipt"))
    return receipt_reply(v) &&
           yyjson_equals(GET(v, "operation_id"), GET(req, "operation_id"));
  if (ep_eq(op, "list_receipts")) {
    if (!yyjson_is_arr(v))
      return false;
    for (size_t i = 0; i < yyjson_arr_size(v); ++i) {
      yyjson_val *row = yyjson_arr_get(v, i);
      if (!receipt_reply(row) ||
          (i && text_compare(GET(yyjson_arr_get(v, i - 1), "operation_id"),
                             GET(row, "operation_id")) >= 0))
        return false;
    }
    return true;
  }
  return false;
}
dml_service_code dml_endpoint_validate_reply(dml_endpoint_protocol protocol,
                                             dml_bytes request, dml_bytes json,
                                             dml_service_error *error) {
  if (ep_overlap(json.data, json.len, error, sizeof(*error)) ||
      ep_overlap(request.data, request.len, error, sizeof(*error)))
    return DML_SERVICE_INVALID_ARGUMENT;
  dml_service_code code =
      dml_endpoint_validate_request(protocol, request, error);
  if (code)
    return code;
  yyjson_doc *req = NULL, *reply = NULL;
  code = ep_parse(request, DML_ENDPOINT_ADMIN_MAX, &req, error);
  if (code)
    return code;
  yyjson_val *r = yyjson_doc_get_root(req), *op = GET(r, "op");
  size_t maximum = request_max(r);
  if (ep_eq(op, "prune_receipt") || ep_eq(op, "publish") || ep_eq(op, "lookup"))
    maximum = 4096;
  if (ep_eq(op, "inspect_receipt") || ep_eq(op, "staging_inspect") ||
      ep_eq(op, "list_page"))
    maximum = DML_ENDPOINT_ADMIN_MAX;
  if (ep_eq(op, "list_heads") || ep_eq(op, "list_refs") ||
      ep_eq(op, "list_receipts"))
    maximum = DML_ENDPOINT_LIST_MAX;
  code = ep_parse(json, maximum, &reply, error);
  if (!code) {
    yyjson_val *v = yyjson_doc_get_root(reply);
    bool valid;
    if (EF(v, "ok"))
      valid = reply_value(protocol, r, GET(v, "ok"));
    else {
      valid =
          (protocol == DML_ENDPOINT_SSH ? EF(v, "error", "terminal") &&
                                              yyjson_is_bool(GET(v, "terminal"))
                                        : EF(v, "error")) &&
          ep_text(GET(v, "error"));
      const char *statuses[] = {"invalid_header",     "invalid_bounds",
                                "invalid_kind",       "invalid_payload",
                                "invalid_utf8",       "invalid_argument",
                                "invalid_state",      "not_found",
                                "unsupported_schema", "out_of_memory",
                                "map_full",           "storage_error",
                                "integrity_error",    "unsupported_profile",
                                "protocol_error"};
      const char *adapter_statuses[] = {"transport_error", "outcome_unknown",
                                        "write_rejected", "conflict",
                                        "read_error"};
      bool known = false;
      for (size_t i = 0; i < sizeof(statuses) / sizeof(*statuses); ++i)
        if (ep_eq(GET(v, "error"), statuses[i]))
          known = true;
      if (protocol != DML_ENDPOINT_SSH)
        for (size_t i = 0;
             i < sizeof(adapter_statuses) / sizeof(*adapter_statuses); ++i)
          if (ep_eq(GET(v, "error"), adapter_statuses[i]))
            known = true;
      valid = valid && known;
    }
    if (!valid)
      code = ep_fail(error,
                     ep_allocation_failed ? DML_SERVICE_RESOURCE_ERROR
                                          : DML_SERVICE_PROTOCOL_ERROR,
                     "reply envelope/schema");
  }
  yyjson_doc_free(reply);
  yyjson_doc_free(req);
  if (!code)
    dml_service_error_clear(error);
  return code;
}
