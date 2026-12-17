/* Public-only native profile consumer. No Python, private headers or LMDB. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dml/dml.h>
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "installed_profile:%d: %s\n", __LINE__, #c); exit(1); } } while (0)
#define OK(c) CHECK((c) == DML_OK)
#define SERVICE(c) do { dml_service_code s_ = (c); if (s_ != DML_SERVICE_OK) fprintf(stderr, "service: %s\n", dml_service_code_name(s_)); CHECK(s_ == DML_SERVICE_OK); } while (0)
#define B(s) ((dml_bytes){(const uint8_t *)(s), sizeof(s)-1})
static bool same(dml_object_id a, dml_object_id b) { return memcmp(&a, &b, sizeof(a)) == 0; }
static dml_object_id put(dml_txn *tx, dml_object_input in) {
  dml_buffer packed = {0}; dml_object_id id;
  OK(dml_object_encode(&in, &packed, NULL)); OK(dml_txn_put_object(tx, in.type, packed.data, packed.len, &id, NULL));
  dml_buffer_free(&packed); return id;
}
static dml_object_id data(dml_txn *tx, dml_datum_input in) {
  dml_buffer packed = {0}; dml_object_id id;
  OK(dml_datum_encode(&in, &packed, NULL)); OK(dml_txn_put_datum(tx, packed.data, packed.len, &id, NULL));
  dml_buffer_free(&packed); return id;
}
static dml_object_id node(dml_txn *tx, unsigned kind, dml_object_id target) {
  return put(tx, (dml_object_input){.type = DML_REC_NODE, .value.node = {kind, target}});
}
static dml_object_id dag(dml_txn *tx, dml_object_id root, dml_dag_binding *bindings, size_t n) {
  return put(tx, (dml_object_input){.type = DML_REC_DAG, .value.dag = {root, bindings, n}});
}
static dml_object_id role(dml_txn *tx, dml_profile_role r) {
  static const char *const expected[] = {NULL, "dml-porcelain-list-v1", "dml-porcelain-set-v1",
    "dml-porcelain-map-v1", "dml-porcelain-list-get-v1", "dml-porcelain-set-get-v1",
    "dml-porcelain-map-get-v1", "dml-porcelain-map-key-v1", "dml-porcelain-wip-v1",
    "dml-porcelain-map-insert-v1"};
  const char *s = expected[r]; CHECK(strcmp(dml_profile_role_name(r), s) == 0);
  return node(tx, DML_NODE_LITERAL, data(tx, (dml_datum_input){.kind = DML_DATUM_STRING,
      .value.bytes = {(const uint8_t *)s, strlen(s)}}));
}
static dml_object_id operation(dml_txn *tx, dml_profile_role r, dml_object_id root,
    dml_dag_binding *edges, size_t count) {
  dml_dag_binding fields[12] = {{B("role"), role(tx, r)}, {B("value"), root}};
  CHECK(count <= 10); if (count != 0) memcpy(fields + 2, edges, count * sizeof(*edges)); return dag(tx, root, fields, count + 2);
}
typedef struct {
  dml_object_id scalar, scalar_node, error, failed, error_data, index, key, list, set, map;
  dml_object_id collections[3], projections[4], wip, alias, failed_user, mixed;
  dml_object_id insertion, inserted_item, near_insertions[6];
} fixture;
static fixture create(dml_txn *tx) {
  fixture f = {0};
  f.scalar = data(tx, (dml_datum_input){.kind = DML_DATUM_I64, .value.i64 = 42});
  f.scalar_node = node(tx, DML_NODE_LITERAL, f.scalar);
  f.error = data(tx, (dml_datum_input){.kind = DML_DATUM_ERROR, .value.target = f.scalar});
  f.failed = node(tx, DML_NODE_ERROR, f.error); f.error_data = node(tx, DML_NODE_LITERAL, f.error);
  f.key = data(tx, (dml_datum_input){.kind = DML_DATUM_STRING, .value.bytes = B("key")});
  dml_object_id key_node = node(tx, DML_NODE_LITERAL, f.key);
  f.index = data(tx, (dml_datum_input){.kind = DML_DATUM_I64, .value.i64 = -1});
  dml_object_id index_node = node(tx, DML_NODE_LITERAL, f.index);
  f.list = data(tx, (dml_datum_input){.kind = DML_DATUM_LIST, .value.ids = {&f.scalar, 1}});
  f.set = data(tx, (dml_datum_input){.kind = DML_DATUM_SET, .value.ids = {&f.scalar, 1}});
  dml_datum_map_entry pair = {f.key, f.scalar};
  f.map = data(tx, (dml_datum_input){.kind = DML_DATUM_MAP, .value.map = {&pair, 1}});
  dml_object_id roots[] = {f.list, f.set, f.map};
  for (unsigned i = 0; i < 3; i++) {
    dml_dag_binding fields[] = {{B("member.0"), f.scalar_node}, {B("key.0"), key_node}, {B("item.0"), f.scalar_node}};
    f.collections[i] = operation(tx, (dml_profile_role)(DML_PROFILE_LIST + i),
        node(tx, DML_NODE_LITERAL, roots[i]), fields + (i == 2 ? 1 : 0), i == 2 ? 2 : 1);
  }
  for (unsigned i = 0; i < 4; i++) {
    unsigned collection = i < 3 ? i : 2;
    dml_dag_binding edges[] = {{B("container"), node(tx, DML_NODE_SUBDAG, f.collections[collection])},
      {i == 0 ? B("index") : B("key"), i == 0 ? index_node : i == 1 ? f.scalar_node : key_node}};
    f.projections[i] = operation(tx, (dml_profile_role)(DML_PROFILE_LIST_GET + i),
        i == 3 ? key_node : f.scalar_node, edges, 2);
  }
  dml_object_id null = node(tx, DML_NODE_LITERAL, data(tx, (dml_datum_input){.kind = DML_DATUM_NULL}));
  f.wip = operation(tx, DML_PROFILE_WIP, null, NULL, 0);
  f.alias = dag(tx, node(tx, DML_NODE_SUBDAG, f.collections[0]), NULL, 0);
  dml_dag_binding hidden = {B("hidden"), f.scalar_node};
  f.failed_user = dag(tx, f.failed, &hidden, 1);
  dml_object_id source = node(tx, DML_NODE_SUBDAG, f.failed_user), errors[] = {f.error, f.error};
  dml_object_id mixed = data(tx, (dml_datum_input){.kind = DML_DATUM_LIST, .value.ids = {errors, 2}});
  dml_dag_binding edges[] = {{B("member.0"), source}, {B("member.1"), f.error_data}};
  f.mixed = operation(tx, DML_PROFILE_LIST, node(tx, DML_NODE_LITERAL, mixed), edges, 2);
  /* Inserted failed data keeps its full source boundary; old members continue
   * through the original MAP, not freshly synthesized literal associations. */
  f.inserted_item = source;
  dml_datum_map_entry inserted[] = {{f.key, f.scalar}, {f.scalar, f.error}};
  dml_object_id result = data(tx, (dml_datum_input){.kind = DML_DATUM_MAP, .value.map = {inserted, 2}});
  dml_dag_binding insert_edges[] = {{B("container"), node(tx, DML_NODE_SUBDAG, f.collections[2])},
    {B("key"), f.scalar_node}, {B("item"), source}, {B("extra"), source}};
  dml_object_id insert_root = node(tx, DML_NODE_LITERAL, result);
  f.insertion = operation(tx, DML_PROFILE_MAP_INSERT, insert_root, insert_edges, 3);
  f.near_insertions[0] = operation(tx, DML_PROFILE_MAP_INSERT, insert_root, insert_edges, 2);
  f.near_insertions[1] = operation(tx, DML_PROFILE_MAP_INSERT, insert_root, insert_edges, 4);
  f.near_insertions[2] = operation(tx, DML_PROFILE_MAP_INSERT,
      node(tx, DML_NODE_LITERAL, f.map), insert_edges, 3);
  insert_edges[1].node = key_node; /* Duplicate original key. */
  f.near_insertions[3] = operation(tx, DML_PROFILE_MAP_INSERT, insert_root, insert_edges, 3);
  insert_edges[1].node = f.scalar_node; insert_edges[2].node = f.scalar_node;
  f.near_insertions[4] = operation(tx, DML_PROFILE_MAP_INSERT, insert_root, insert_edges, 3);
  insert_edges[2].node = source; inserted[0].value = f.error;
  result = data(tx, (dml_datum_input){.kind = DML_DATUM_MAP, .value.map = {inserted, 2}});
  f.near_insertions[5] = operation(tx, DML_PROFILE_MAP_INSERT,
      node(tx, DML_NODE_LITERAL, result), insert_edges, 3);
  return f;
}
#ifdef DML_PROFILE_NATIVE_TEST
static void native_checks(dml_repo *, fixture *);
#endif
int main(int argc, char **argv) {
  CHECK(argc == 2); dml_repo *repo = NULL; dml_txn *tx = NULL;
  OK(dml_repo_open(argv[1], &(dml_repo_options){.create = true, .map_size = 64u * 1024u * 1024u}, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL)); fixture f = create(tx);
  dml_profile_result result = {0};
  CHECK(dml_profile_resolve(tx, DML_REC_NODE, &f.scalar_node, &result, NULL) == DML_SERVICE_INVALID_ARGUMENT);
  OK(dml_txn_commit(&tx, NULL)); OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL));
  for (unsigned i = 0; i < 3; i++) {
    SERVICE(dml_profile_recognize(tx, &f.collections[i], &result, NULL));
    CHECK(result.classification == DML_PROFILE_VALID && result.role == DML_PROFILE_LIST + i);
    dml_profile_result_free(&result);
  }
  for (unsigned i = 0; i < 4; i++) {
    SERVICE(dml_profile_recognize(tx, &f.projections[i], &result, NULL));
    CHECK(result.classification == DML_PROFILE_VALID && result.role == DML_PROFILE_LIST_GET + i);
    dml_profile_result_free(&result);
  }
  SERVICE(dml_profile_recognize(tx, &f.insertion, &result, NULL));
  CHECK(result.classification == DML_PROFILE_VALID && result.role == DML_PROFILE_MAP_INSERT && result.binding_count == 5);
  dml_profile_result_free(&result);
  for (unsigned i = 0; i < 6; i++) {
    SERVICE(dml_profile_recognize(tx, &f.near_insertions[i], &result, NULL));
    CHECK(result.classification == DML_PROFILE_ORDINARY && result.role == DML_PROFILE_NONE);
    dml_profile_result_free(&result);
  }
  for (unsigned old = 0; old < 2; old++) for (unsigned map_key = 0; map_key < 2; map_key++) {
    dml_buffer selector = {0};
    OK(dml_txn_get_datum(tx, old ? &f.key : &f.scalar, &selector, NULL));
    SERVICE(dml_profile_provenance(tx, DML_REC_DAG, &f.insertion,
        (dml_bytes){selector.data, selector.len}, map_key != 0, &result, NULL));
    CHECK(same(result.datum_id, old ? (map_key ? f.key : f.scalar) : (map_key ? f.scalar : f.error)));
    CHECK(result.node_kind == (!old && !map_key ? DML_NODE_ERROR : DML_NODE_LITERAL));
    if (!old) CHECK(same(result.node_id, map_key ? f.scalar_node : f.inserted_item));
    dml_profile_result_free(&result); dml_buffer_free(&selector);
  }
  SERVICE(dml_profile_recognize(tx, &f.alias, &result, NULL)); CHECK(result.role == DML_PROFILE_NONE);
  dml_profile_result_free(&result);
  SERVICE(dml_profile_operation(tx, DML_REC_DAG, &f.alias, &result, NULL));
  CHECK(same(result.dag_id, f.collections[0])); dml_profile_result_free(&result);
  SERVICE(dml_profile_resolve(tx, DML_REC_DAG, &f.wip, &result, NULL));
  CHECK(result.classification == DML_PROFILE_INCOMPLETE && result.datum.data == NULL); dml_profile_result_free(&result);
  dml_buffer key = {0};
  OK(dml_datum_encode(&(dml_datum_input){.kind = DML_DATUM_I64, .value.i64 = 0}, &key, NULL));
  SERVICE(dml_profile_provenance(tx, DML_REC_DAG, &f.mixed, (dml_bytes){key.data, key.len}, false, &result, NULL));
  CHECK(result.classification == DML_PROFILE_FAILED && result.node_kind == DML_NODE_ERROR);
  dml_object_view source; dml_buffer packed = {0};
  OK(dml_txn_get_object(tx, DML_REC_NODE, &result.node_id, &packed, NULL));
  OK(dml_object_decode(packed.data, packed.len, &source, NULL));
  CHECK(source.node_kind == DML_NODE_SUBDAG && same(source.reference, f.failed_user));
  dml_buffer_free(&packed); dml_profile_result_free(&result); dml_buffer_free(&key);
  OK(dml_datum_encode(&(dml_datum_input){.kind = DML_DATUM_I64, .value.i64 = 1}, &key, NULL));
  SERVICE(dml_profile_provenance(tx, DML_REC_DAG, &f.mixed, (dml_bytes){key.data, key.len}, false, &result, NULL));
  CHECK(result.classification == DML_PROFILE_ORDINARY && result.node_kind == DML_NODE_LITERAL && same(result.datum_id, f.error));
  dml_profile_result_free(&result); dml_buffer_free(&key);
  dml_profile_datum_graph graph = {0}; SERVICE(dml_profile_datums(tx, &f.error, &graph, NULL));
  CHECK(graph.count == 2 && same(graph.items[0].id, f.scalar) && same(graph.items[1].id, f.error));
  SERVICE(dml_profile_recognize(tx, &f.collections[0], &result, NULL));
  dml_txn_abort(&tx); OK(dml_repo_close(&repo, NULL));
  CHECK(result.bindings[0].name[0] != 0 && result.datum.len > 40 && graph.items[0].packed.len == 48);
  dml_profile_result_free(&result); dml_profile_datum_graph_free(&graph);
#ifdef DML_PROFILE_NATIVE_TEST
  OK(dml_repo_open(argv[1], NULL, &repo, NULL)); native_checks(repo, &f); OK(dml_repo_close(&repo, NULL));
#endif
  puts("installed profile: PASS"); return 0;
}
