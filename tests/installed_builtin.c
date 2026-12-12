/* External public-only builtin consumer; profiles are encoded independently. */
#include <dml/builtin.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "installed_builtin:%d: %s\n", __LINE__, #c); exit(1); } } while (0)
#define OK(c) CHECK((c) == DML_OK)
#define SERVICE(c) CHECK((c) == DML_SERVICE_OK)
#define B(s) ((dml_bytes){(const uint8_t *)(s), sizeof(s) - 1})
static const dml_builtin_limits limits = DML_BUILTIN_LIMITS_DEFAULT;
typedef struct { dml_object_id dag, datum, node; } value;
#ifdef DML_BUILTIN_NATIVE_TEST
static void native_checks(dml_repo *, dml_object_id, const dml_object_id *, value, value, value, dml_object_id);
#endif
static bool same(dml_object_id a, dml_object_id b) { return !memcmp(&a, &b, sizeof(a)); }
static bool bytes(dml_buffer actual, dml_bytes expected) {
  return actual.len == expected.len && (!actual.len || !memcmp(actual.data, expected.data, actual.len));
}
static dml_object_id object(dml_txn *tx, dml_object_input input) {
  dml_buffer packed = {0}; dml_object_id id;
  OK(dml_object_encode(&input, &packed, NULL));
  OK(dml_txn_put_object(tx, input.type, packed.data, packed.len, &id, NULL));
  dml_buffer_free(&packed); return id;
}
static dml_object_id datum(dml_txn *tx, dml_datum_input input) {
  dml_buffer packed = {0}; dml_object_id id;
  OK(dml_datum_encode(&input, &packed, NULL));
  OK(dml_txn_put_datum(tx, packed.data, packed.len, &id, NULL));
  dml_buffer_free(&packed); return id;
}
static dml_object_id node(dml_txn *tx, uint32_t kind, dml_object_id target) {
  return object(tx, (dml_object_input){.type = DML_REC_NODE, .value.node = {kind, target}});
}
static dml_object_id scalar(dml_txn *tx, uint32_t kind, dml_bytes data) {
  return node(tx, DML_NODE_LITERAL, datum(tx, (dml_datum_input){.kind = kind, .value.bytes = data}));
}
static dml_object_id profile(dml_txn *tx, dml_bytes role, dml_dag_binding *fields,
    size_t count, const dml_object_id *root) {
  dml_dag_binding all[40]; CHECK(count < 40);
  all[0] = (dml_dag_binding){B("role"), scalar(tx, DML_DATUM_STRING, role)};
  for (size_t i = 0; i < count; ++i) all[i + 1] = fields[i];
  return object(tx, (dml_object_input){.type = DML_REC_DAG,
      .value.dag = {root ? *root : all[0].node, all, count + 1}});
}
static value literal(dml_txn *tx, dml_object_id id) {
  value out = {.datum = id, .node = node(tx, DML_NODE_LITERAL, id)};
  dml_dag_binding field = {B("value"), out.node};
  out.dag = profile(tx, B("builtin-literal-v1"), &field, 1, &out.node); return out;
}
static dml_object_id binding(dml_txn *tx, dml_bytes source) {
  dml_object_id absent = node(tx, DML_NODE_LITERAL, datum(tx, (dml_datum_input){.kind = DML_DATUM_NULL}));
  dml_dag_binding fields[] = {{B("adapter"), absent}, {B("interpreter"), absent},
      {B("timeout-ms"), absent}, {B("source"), scalar(tx, DML_DATUM_URI, source)}};
  return profile(tx, B("builtin-binding-v1"), fields, 4, NULL);
}
static value arguments(dml_txn *tx, const dml_bytes *names, const value *sources, size_t count) {
  CHECK(count <= 16); dml_datum_map_entry pairs[16]; dml_dag_binding fields[33];
  char labels[32][16];
  for (size_t i = 0; i < count; ++i) {
    pairs[i].key = datum(tx, (dml_datum_input){.kind = DML_DATUM_STRING, .value.bytes = names[i]});
    pairs[i].value = sources[i].datum;
    snprintf(labels[2 * i], sizeof(labels[0]), "key-%02u", (unsigned)i);
    snprintf(labels[2 * i + 1], sizeof(labels[0]), "source-%02u", (unsigned)i);
    fields[2 * i + 1] = (dml_dag_binding){{(uint8_t *)labels[2 * i], strlen(labels[2 * i])},
        node(tx, DML_NODE_LITERAL, pairs[i].key)};
    fields[2 * i + 2] = (dml_dag_binding){{(uint8_t *)labels[2 * i + 1], strlen(labels[2 * i + 1])},
        node(tx, DML_NODE_SUBDAG, sources[i].dag)};
  }
  value out = {.datum = datum(tx, (dml_datum_input){.kind = DML_DATUM_MAP, .value.map = {pairs, count}})};
  out.node = node(tx, DML_NODE_LITERAL, out.datum); fields[0] = (dml_dag_binding){B("value"), out.node};
  out.dag = profile(tx, B("builtin-arguments-v1"), fields, 2 * count + 1, &out.node); return out;
}
static value operation(dml_txn *tx, dml_bytes func, dml_object_id bound, value args,
    dml_object_id expected) {
  dml_builtin_value result = {0};
  SERVICE(dml_builtin_evaluate(tx, func, &bound, &args.dag, &limits, &result, NULL));
  CHECK(same(result.datum, expected) && result.node_kind == DML_NODE_LITERAL);
  CHECK(same(result.node, node(tx, DML_NODE_LITERAL, expected)));
  dml_dag_binding fields[] = {{B("value"), result.node},
      {B("func"), scalar(tx, DML_DATUM_URI, func)},
      {B("binding"), node(tx, DML_NODE_SUBDAG, bound)},
      {B("arguments"), node(tx, DML_NODE_SUBDAG, args.dag)}};
  value out = {.datum = result.datum, .node = result.node};
  out.dag = profile(tx, B("builtin-operation-v1"), fields, 4, &out.node);
  dml_builtin_value_free(&result); return out;
}
static const dml_builtin_profile *find(const dml_builtin_graph *graph, dml_object_id dag) {
  for (size_t i = 0; i < graph->profile_count; ++i)
    if (same(graph->profiles[i].dag, dag)) return &graph->profiles[i];
  CHECK(false); return NULL;
}
int main(int argc, char **argv) {
  CHECK(argc == 2); dml_repo *repo = NULL; dml_txn *tx = NULL;
  OK(dml_repo_open(argv[1], &(dml_repo_options){.create = true}, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  const dml_bytes funcs[] = {B("dml://builtin/map/empty"), B("dml://builtin/map/insert"),
      B("dml://builtin/map/get"), B("dml://builtin/list/get")};
  const dml_bytes sources[] = {B("dml://source/builtin/map/empty/v1"), B("dml://source/builtin/map/insert/v1"),
      B("dml://source/builtin/map/get/v1"), B("dml://source/builtin/list/get/v1")};
  dml_object_id bindings[4];
  for (size_t i = 0; i < 4; ++i) {
    SERVICE(dml_builtin_supports(funcs[i], sources[i], NULL)); bindings[i] = binding(tx, sources[i]);
  }
  dml_object_id obsolete = binding(tx, B("dml://source/builtin/map/get/v2"));
  value seven = literal(tx, datum(tx, (dml_datum_input){.kind = DML_DATUM_I64, .value.i64 = 7}));
  value zero = literal(tx, datum(tx, (dml_datum_input){.kind = DML_DATUM_I64, .value.i64 = 0}));
  value key = literal(tx, datum(tx, (dml_datum_input){.kind = DML_DATUM_STRING, .value.bytes = B("key")}));
  dml_object_id list_id = datum(tx, (dml_datum_input){.kind = DML_DATUM_LIST, .value.ids = {&seven.datum, 1}});
  value list = literal(tx, list_id), no_args = arguments(tx, NULL, NULL, 0);
  dml_object_id empty_id = datum(tx, (dml_datum_input){.kind = DML_DATUM_MAP});
  value empty = operation(tx, funcs[0], bindings[0], no_args, empty_id);
  dml_bytes insert_names[] = {B("key"), B("map"), B("value")};
  value insert_sources[] = {key, empty, list};
  value insert_args = arguments(tx, insert_names, insert_sources, 3);
  dml_datum_map_entry pair = {key.datum, list.datum};
  dml_object_id inserted_id = datum(tx, (dml_datum_input){.kind = DML_DATUM_MAP, .value.map = {&pair, 1}});
  value inserted = operation(tx, funcs[1], bindings[1], insert_args, inserted_id);
  dml_bytes get_names[] = {B("key"), B("map")}; value get_sources[] = {key, inserted};
  value get_args = arguments(tx, get_names, get_sources, 2);
  value selected = operation(tx, funcs[2], bindings[2], get_args, list.datum);
  dml_bytes list_names[] = {B("index"), B("list")}; value list_sources[] = {zero, selected};
  value list_args = arguments(tx, list_names, list_sources, 2);
  value item = operation(tx, funcs[3], bindings[3], list_args, seven.datum);
  dml_dag_binding positions[] = {{B("call-00"), node(tx, DML_NODE_SUBDAG, item.dag)},
      {B("call-01"), node(tx, DML_NODE_SUBDAG, item.dag)}};
  dml_object_id trace = profile(tx, B("builtin-trace-v1"), positions, 2, NULL);
  dml_dag_binding returned_fields[] = {{B("value"), item.node}, {B("returned"), positions[0].node},
      {B("trace"), node(tx, DML_NODE_SUBDAG, trace)}, {B("inputs"), node(tx, DML_NODE_SUBDAG, no_args.dag)}};
  dml_object_id returned = profile(tx, B("builtin-return-v1"), returned_fields, 4, &item.node);
  dml_dag_binding named = {B("answer"), seven.node};
  dml_object_id ordinary = object(tx, (dml_object_input){.type = DML_REC_DAG,
      .value.dag = {seven.node, &named, 1}});
  dml_dag_binding named_fields[] = {{B("value"), seven.node}, {B("source"), node(tx, DML_NODE_SUBDAG, ordinary)},
      {B("name"), scalar(tx, DML_DATUM_STRING, B("answer"))}};
  dml_object_id named_source = profile(tx, B("builtin-literal-source-v1"), named_fields, 3, &seven.node);
  dml_object_id error_id = datum(tx, (dml_datum_input){.kind = DML_DATUM_ERROR,
      .value.target = datum(tx, (dml_datum_input){.kind = DML_DATUM_NULL})});
  dml_object_id error_node = node(tx, DML_NODE_ERROR, error_id);
  dml_dag_binding error_field = {B("value"), error_node};
  dml_object_id failed = profile(tx, B("builtin-literal-v1"), &error_field, 1, &error_node);
  OK(dml_txn_commit(&tx, NULL));

  OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL));
  dml_builtin_graph graph = {0}, source_graph = {0}, unknown = {0};
  SERVICE(dml_builtin_inspect(tx, &returned, &limits, NULL, 0, &graph, NULL));
  const dml_builtin_profile *return_row = find(&graph, returned), *trace_row = find(&graph, trace);
  CHECK(return_row->role == DML_BUILTIN_RETURN && same(return_row->datum, seven.datum));
  CHECK(trace_row->position_count == 2 && same(trace_row->positions[0], trace_row->positions[1]));
  value operations[] = {empty, inserted, selected, item};
  for (size_t i = 0; i < 4; ++i) {
    const dml_builtin_profile *row = find(&graph, operations[i].dag);
    CHECK(row->role == DML_BUILTIN_OPERATION && same(row->datum, operations[i].datum));
    CHECK(same(row->node, operations[i].node) && bytes(row->func_uri, funcs[i]));
    CHECK(same(row->binding, bindings[i]) && row->packed.len != 0);
  }
  SERVICE(dml_builtin_inspect(tx, &named_source, &limits, graph.reached, graph.reached_count, &source_graph, NULL));
  CHECK(source_graph.reached_count > graph.reached_count);
  CHECK(same(find(&source_graph, named_source)->source_node, seven.node));
  SERVICE(dml_builtin_inspect(tx, &obsolete, &limits, NULL, 0, &unknown, NULL));
  CHECK(bytes(find(&unknown, obsolete)->source_uri, B("dml://source/builtin/map/get/v2")));
  dml_builtin_graph rejected = {0}; dml_service_error error = {0};
  CHECK(dml_builtin_inspect(tx, &failed, &limits, NULL, 0, &rejected, &error) == DML_SERVICE_UNSUPPORTED_PROFILE);
  CHECK(!strcmp(error.stage, "builtin.computation") && !rejected.profiles);
  dml_builtin_limits reduced = limits; reduced.profiles = 1;
  CHECK(dml_builtin_inspect(tx, &returned, &reduced, NULL, 0, &rejected, &error) == DML_SERVICE_INVALID_BOUNDS);
  CHECK(!rejected.profiles && !rejected.reached);
  dml_builtin_value copied = {0};
  CHECK(dml_builtin_evaluate(tx, funcs[0], &bindings[0], &no_args.dag, &limits, &copied, &error) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(!copied.packed.data); dml_txn_abort(&tx);

  for (size_t i = 0; i < 4; ++i) {
    OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
    dml_builtin_value recomputed = {0};
    SERVICE(dml_builtin_recompute(tx, &operations[i].dag, &limits, &recomputed, NULL));
    CHECK(same(recomputed.datum, operations[i].datum) && same(recomputed.node, operations[i].node));
    CHECK(recomputed.node_kind == DML_NODE_LITERAL);
    OK(dml_txn_commit(&tx, NULL)); dml_builtin_value_free(&recomputed);
  }
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  SERVICE(dml_builtin_recompute(tx, &returned, &limits, &copied, NULL));
  CHECK(same(copied.datum, seven.datum) && same(copied.node, seven.node));
  OK(dml_txn_commit(&tx, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  dml_builtin_value rejected_value = {0};
  CHECK(dml_builtin_evaluate(tx, funcs[2], &obsolete, &get_args.dag, &limits,
      &rejected_value, &error) == DML_SERVICE_UNSUPPORTED_PROFILE);
  CHECK(!rejected_value.packed.data && !strcmp(error.detail, "unsupported builtin func/source pairing"));
  CHECK(dml_txn_commit(&tx, NULL) == DML_INVALID_STATE && !tx);
#ifdef DML_BUILTIN_NATIVE_TEST
  native_checks(repo, returned, bindings, no_args, get_args, insert_args, failed);
#endif
  OK(dml_repo_close(&repo, NULL));
  /* Every inspection/evaluation buffer and ID survives both owning handles. */
  CHECK(return_row->packed.len != 0 && copied.packed.len == return_row->packed.len);
  CHECK(!memcmp(copied.packed.data, return_row->packed.data, copied.packed.len));
  CHECK(bytes(find(&source_graph, named_source)->name, B("answer")));
  dml_builtin_value_free(&copied); dml_builtin_graph_free(&graph);
  dml_builtin_graph_free(&source_graph); dml_builtin_graph_free(&unknown);
  puts("installed builtin: PASS"); return 0;
}
