/* Public installed author service; generic codecs independently check bytes. */
#include <dml/author.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "installed_author:%d: %s\n", __LINE__, #c); exit(1); } } while (0)
#define OK(c) CHECK((c) == DML_OK)
#define SERVICE(c) CHECK((c) == DML_SERVICE_OK)
#define B(s) ((dml_bytes){(const uint8_t *)(s), sizeof(s) - 1})
static bool same(dml_object_id a, dml_object_id b) { return !memcmp(&a, &b, sizeof(a)); }
static dml_object_id node(dml_txn *tx, unsigned kind, dml_object_id target) {
  dml_buffer packed = {0}; dml_object_id id = {0};
  dml_object_input input = {.type = DML_REC_NODE, .value.node = {kind, target}};
  OK(dml_object_encode(&input, &packed, NULL));
  OK(dml_txn_put_object(tx, DML_REC_NODE, packed.data, packed.len, &id, NULL));
  dml_buffer_free(&packed); return id;
}
static dml_object_id identity(dml_datum_input input) {
  dml_buffer packed = {0}; dml_object_id id;
  OK(dml_datum_encode(&input, &packed, NULL));
  OK(dml_datum_id(packed.data, packed.len, &id, NULL));
  dml_buffer_free(&packed); return id;
}
static void encoded(dml_author_plan *plan, size_t index, dml_datum_input input) {
  dml_buffer expected = {0}; dml_object_id id;
  OK(dml_datum_encode(&input, &expected, NULL));
  OK(dml_datum_id(expected.data, expected.len, &id, NULL));
  dml_bytes actual = dml_author_plan_value_packed(plan, index);
  CHECK(actual.len == expected.len && !memcmp(actual.data, expected.data, actual.len));
  CHECK(same(id, *dml_author_plan_value_id(plan, index)));
  dml_buffer_free(&expected);
}
static dml_object_id object(dml_txn *tx, dml_object_input input) {
  dml_buffer bytes = {0}; dml_object_id id = {0};
  OK(dml_object_encode(&input, &bytes, NULL));
  OK(dml_txn_put_object(tx, input.type, bytes.data, bytes.len, &id, NULL));
  dml_buffer_free(&bytes); return id;
}
static void captured_wip(dml_repo *repo, dml_object_id scalar, dml_object_id key) {
  dml_txn *tx = NULL;
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  dml_object_id tree = object(tx, (dml_object_input){.type = DML_REC_TREE});
  dml_object_id base = object(tx, (dml_object_input){.type = DML_REC_COMMIT, .value.commit.tree = tree});
  OK(dml_txn_ref_create(tx, B("main"), &base, NULL));
  OK(dml_txn_commit(&tx, NULL));
  dml_author_capture *initial = NULL, *current = NULL, *next = NULL;
  OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL));
  SERVICE(dml_author_capture_create(tx, B("main"), &base, B("work"), B("installed"), &initial, NULL));
  dml_txn_abort(&tx);
  CHECK(same(*dml_author_capture_base(initial), base) && !dml_author_capture_wip(initial));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  SERVICE(dml_author_wip_start(tx, initial, &current, NULL));
  OK(dml_txn_commit(&tx, NULL));
  CHECK(!dml_author_capture_wip(initial));
  dml_author_node row = {.kind = DML_AUTHOR_NODE_STORED, .target = scalar};
  dml_author_nodes_plan *plan = NULL;
  SERVICE(dml_author_nodes_plan_create(&row, 1, 0, NULL, 0, &plan, NULL));
  /* Mutating caller input cannot change the captured staged identity. */
  row.target = key;
  dml_author_nodes_result nodes = {0};
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  SERVICE(dml_author_wip_append(tx, current, plan, NULL, &next, &nodes, NULL));
  CHECK(nodes.count == 1 && same(nodes.root, scalar));
  OK(dml_txn_commit(&tx, NULL));
  dml_author_nodes_result_free(&nodes); dml_author_nodes_plan_free(plan); plan = NULL;
  dml_author_capture_free(current); current = next; next = NULL;
  SERVICE(dml_author_nodes_plan_create(&row, 1, 0, NULL, 0, &plan, NULL));
  dml_bytes binding = B("answer");
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  SERVICE(dml_author_wip_append(tx, current, plan, &binding, &next, &nodes, NULL));
  CHECK(same(nodes.root, key)); OK(dml_txn_commit(&tx, NULL));
  dml_author_nodes_result_free(&nodes); dml_author_nodes_plan_free(plan); plan = NULL;
  dml_author_capture_free(current); current = next; next = NULL;
  row.target = scalar;
  SERVICE(dml_author_nodes_plan_create(&row, 1, 0, NULL, 0, &plan, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  SERVICE(dml_author_wip_append(tx, current, plan, &binding, &next, &nodes, NULL));
  OK(dml_txn_commit(&tx, NULL)); dml_author_nodes_result_free(&nodes);
  size_t count = 0;
  const dml_object_id *pins = dml_author_capture_pins(next, &count);
  CHECK(count == 2 && (same(pins[0], scalar) || same(pins[1], scalar)) &&
        (same(pins[0], key) || same(pins[1], key)));
  const dml_dag_binding *bindings = dml_author_capture_bindings(next, &count);
  CHECK(count == 1 && same(bindings[0].node, scalar));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  size_t removed = 0;
  OK(dml_txn_collect_garbage(tx, &removed, NULL)); OK(dml_txn_commit(&tx, NULL));
  OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL));
  dml_buffer packed = {0}; dml_object_view view;
  OK(dml_txn_get_object(tx, DML_REC_COMMIT, dml_author_capture_wip(next), &packed, NULL));
  OK(dml_object_decode(packed.data, packed.len, &view, NULL));
  dml_object_id parent;
  OK(dml_object_view_parent(&view, 0, &parent, NULL));
  CHECK(view.count == 1 && same(parent, base)); dml_buffer_free(&packed);
  OK(dml_txn_get_object(tx, DML_REC_NODE, &key, &packed, NULL)); dml_buffer_free(&packed);
  dml_txn_abort(&tx);
  /* Original expectation cannot silently adopt a successor index. */
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  dml_author_capture *rejected = NULL;
  CHECK(dml_author_wip_append(tx, current, plan, NULL, &rejected, &nodes, NULL) == DML_SERVICE_CONFLICT);
  CHECK(!rejected && !nodes.ids && nodes.count == 0);
  CHECK(dml_txn_commit(&tx, NULL) == DML_INVALID_STATE && !tx);
  /* Finalize and independently assemble its exact ordinary records. */
  dml_author_result terminal = {0}; dml_author_capture *sealed = NULL;
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  SERVICE(dml_author_finalize(tx, next, plan, &sealed, &terminal, &nodes, NULL));
  dml_dag_binding field = {B("answer"), scalar};
  dml_object_id expected_dag = object(tx, (dml_object_input){.type = DML_REC_DAG,
      .value.dag = {scalar, &field, 1}});
  dml_tree_entry expected_entry = {B("work"), expected_dag};
  dml_object_id expected_tree = object(tx, (dml_object_input){.type = DML_REC_TREE,
      .value.tree = {&expected_entry, 1}});
  dml_object_id expected_commit = object(tx, (dml_object_input){.type = DML_REC_COMMIT,
      .value.commit = {expected_tree, {&base, 1}}});
  CHECK(same(terminal.dag, expected_dag) && same(terminal.commit, expected_commit));
  CHECK(terminal.head_updated && !terminal.index_present && same(terminal.index, (dml_object_id){0}));
  CHECK(dml_author_capture_terminal(sealed) && !dml_author_capture_terminal(next));
  OK(dml_txn_commit(&tx, NULL));
  dml_author_nodes_result_free(&nodes); dml_author_result_free(&terminal);
  dml_author_capture_free(sealed);
  dml_author_nodes_plan_free(plan); dml_author_capture_free(initial);
  dml_author_capture_free(current); dml_author_capture_free(next);

  for (unsigned operation = 0; operation < 3; ++operation) {
    initial = current = next = NULL; plan = NULL;
    OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL));
    OK(dml_txn_ref_get(tx, B("main"), &base, NULL));
    SERVICE(dml_author_capture_create(tx, B("main"), &base, B("terminal"), B("installed"), &initial, NULL));
    dml_txn_abort(&tx);
    OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
    SERVICE(dml_author_wip_start(tx, initial, &current, NULL)); OK(dml_txn_commit(&tx, NULL));
    dml_author_plan *failure = NULL;
    dml_author_value error_value = {.kind = DML_AUTHOR_ERROR, .value.error = {
        B("Failure"), B("installed"), B(""), DML_AUTHOR_ABSENT, DML_AUTHOR_ABSENT}};
    SERVICE(dml_author_plan_create(&error_value, 1, 0, &failure, NULL));
    dml_author_node failed = {.kind = DML_AUTHOR_NODE_DATUM,
        .target = *dml_author_plan_root(failure), .node_kind = DML_NODE_ERROR};
    SERVICE(dml_author_nodes_plan_create(&failed, 1, 0,
        (const dml_author_plan *const *)&failure, 1, &plan, NULL));
    dml_author_plan_free(failure);
    OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
    if (operation == 0) SERVICE(dml_author_promote(tx, current, &scalar, &next, &terminal, NULL));
    else if (operation == 1) SERVICE(dml_author_abort(tx, current, &next, &terminal, NULL));
    else SERVICE(dml_author_retain_error(tx, current, plan, &next, &terminal, &nodes, NULL));
    OK(dml_txn_commit(&tx, NULL));
    CHECK(dml_author_capture_terminal(next));
    CHECK(terminal.head_updated == (operation == 0) && terminal.index_present == (operation == 2));
    OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL));
    bool present = false; dml_object_id tip;
    OK(dml_txn_ref_read_raw(tx, DML_REF_HEAD, NULL, B("main"), &present, &tip, NULL));
    CHECK(present && same(tip, operation == 0 ? terminal.commit : base));
    present = false; tip = (dml_object_id){0};
    OK(dml_txn_ref_read_raw(tx, DML_REF_INDEX, NULL, B("installed"), &present, &tip, NULL));
    CHECK(present == (operation == 2));
    if (operation == 2) {
      CHECK(same(tip, terminal.index)); dml_profile_result failed_profile = {0};
      SERVICE(dml_profile_resolve(tx, DML_REC_DAG, &terminal.dag, &failed_profile, NULL));
      CHECK(failed_profile.classification == DML_PROFILE_INCOMPLETE);
      dml_profile_result_free(&failed_profile);
      dml_object_id envelope = terminal.dag;
      const dml_record_type types[] = {DML_REC_DAG, DML_REC_NODE, DML_REC_DAG, DML_REC_NODE};
      for (size_t i = 0; i < 4; ++i) {
        OK(dml_txn_get_object(tx, types[i], &envelope, &packed, NULL));
        OK(dml_object_decode(packed.data, packed.len, &view, NULL));
        if (i == 1) CHECK(view.node_kind == DML_NODE_SUBDAG);
        if (i == 3) CHECK(view.node_kind == DML_NODE_ERROR);
        envelope = view.reference; dml_buffer_free(&packed);
      }
    }
    dml_txn_abort(&tx);
    dml_author_capture_free(initial); dml_author_capture_free(current); dml_author_capture_free(next);
    dml_author_nodes_plan_free(plan); dml_author_nodes_result_free(&nodes); dml_author_result_free(&terminal);
  }
}
int main(int argc, char **argv) {
  CHECK(argc == 2);
  size_t list[] = {0, 1, 0}, set[] = {1, 0}, map[] = {1, 2};
  dml_author_value values[] = {
    {.kind = DML_AUTHOR_SCALAR, .value.scalar = {.kind = DML_DATUM_I64, .value.i64 = 7}},
    {.kind = DML_AUTHOR_SCALAR, .value.scalar = {.kind = DML_DATUM_STRING, .value.bytes = B("key")}},
    {.kind = DML_AUTHOR_LIST, .value.children = {list, 3}},
    {.kind = DML_AUTHOR_SET, .value.children = {set, 2}},
    {.kind = DML_AUTHOR_MAP, .value.children = {map, 2}},
    {.kind = DML_AUTHOR_ERROR, .value.error = {B("Failure"), B("e\xcc\x81"), B("trace"), DML_AUTHOR_ABSENT, DML_AUTHOR_ABSENT}},
    {.kind = DML_AUTHOR_ERROR, .value.error = {B("Outer"), B("message"), B(""), 5, DML_AUTHOR_ABSENT}},
    {.kind = DML_AUTHOR_RAW_ERROR, .value.raw_error = 0},
    {.kind = DML_AUTHOR_SCALAR, .value.scalar = {.kind = DML_DATUM_I64, .value.i64 = -1}},
    {.kind = DML_AUTHOR_SCALAR, .value.scalar = {.kind = DML_DATUM_NULL}},
    {.kind = DML_AUTHOR_LIST}
  };
  size_t roots[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
  values[10].value.children.items = roots; values[10].value.children.count = 10;
  dml_author_plan *plan = NULL;
  SERVICE(dml_author_plan_create(values, 11, 10, &plan, NULL));
  dml_object_id ids[11];
  for (size_t i = 0; i < 11; ++i) ids[i] = *dml_author_plan_value_id(plan, i);
  encoded(plan, 0, values[0].value.scalar);
  dml_object_id members[] = {ids[0], ids[1], ids[0]};
  encoded(plan, 2, (dml_datum_input){.kind = DML_DATUM_LIST, .value.ids = {members, 3}});
  dml_datum_map_entry pair = {ids[1], ids[2]};
  encoded(plan, 4, (dml_datum_input){.kind = DML_DATUM_MAP, .value.map = {&pair, 1}});
  const char *field_names[] = {"type", "message", "traceback"};
  dml_bytes field_values[] = {B("Failure"), B("\xc3\xa9"), B("trace")};
  dml_datum_map_entry error_fields[3];
  for (size_t i = 0; i < 3; ++i) {
    error_fields[i].key = identity((dml_datum_input){.kind = DML_DATUM_STRING,
        .value.bytes = {(const uint8_t *)field_names[i], strlen(field_names[i])}});
    error_fields[i].value = identity((dml_datum_input){.kind = DML_DATUM_STRING, .value.bytes = field_values[i]});
  }
  dml_object_id payload = identity((dml_datum_input){.kind = DML_DATUM_MAP, .value.map = {error_fields, 3}});
  encoded(plan, 5, (dml_datum_input){.kind = DML_DATUM_ERROR, .value.target = payload});
  const dml_profile_datum_graph *graph = dml_author_plan_datums(plan);
  dml_author_error_result diagnostics = {0};
  SERVICE(dml_author_error_inspect(graph, &ids[6], &diagnostics, NULL));
  CHECK(diagnostics.canonical && diagnostics.has_cause && same(diagnostics.cause, ids[5]));
  dml_author_error_result_free(&diagnostics);
  SERVICE(dml_author_error_inspect(graph, &ids[5], &diagnostics, NULL));
  CHECK(diagnostics.canonical && diagnostics.message.len == 2 && !memcmp(diagnostics.message.data, "\xc3\xa9", 2));
  dml_author_error_result_free(&diagnostics);
  SERVICE(dml_author_error_inspect(graph, &ids[7], &diagnostics, NULL));
  CHECK(!diagnostics.canonical); dml_author_error_result_free(&diagnostics);

  dml_repo *repo = NULL; dml_txn *tx = NULL;
  OK(dml_repo_open(argv[1], &(dml_repo_options){.create = true}, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL));
  dml_object_id output = {0};
  CHECK(dml_author_plan_write(tx, plan, &output, NULL) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(same(output, (dml_object_id){0})); dml_txn_abort(&tx);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  SERVICE(dml_author_plan_write(tx, plan, &output, NULL));
  CHECK(same(output, ids[10]));
  dml_object_id scalar = node(tx, DML_NODE_LITERAL, ids[0]);
  dml_object_id key = node(tx, DML_NODE_LITERAL, ids[1]);
  dml_object_id index = node(tx, DML_NODE_LITERAL, ids[8]);
  dml_object_id list_sources[] = {scalar, key, scalar}, set_sources[] = {key, scalar};
  dml_author_profile_result collection[3] = {0}, projections[4] = {0}, wip = {0};
  SERVICE(dml_author_profile_build(tx, DML_PROFILE_LIST, DML_NODE_LITERAL, &ids[2], list_sources, 3, &collection[0], NULL));
  SERVICE(dml_author_profile_build(tx, DML_PROFILE_SET, DML_NODE_LITERAL, &ids[3], set_sources, 2, &collection[1], NULL));
  dml_object_id map_sources[] = {key, node(tx, DML_NODE_LITERAL, ids[2])};
  SERVICE(dml_author_profile_build(tx, DML_PROFILE_MAP, DML_NODE_LITERAL, &ids[4], map_sources, 2, &collection[2], NULL));
  for (unsigned i = 0; i < 4; ++i) {
    unsigned source = i < 3 ? i : 2;
    dml_object_id sources[] = {collection[source].node_id, i == 0 ? index : i == 1 ? scalar : key};
    const dml_object_id *value = i == 2 ? &ids[2] : i == 3 ? &ids[1] : &ids[0];
    SERVICE(dml_author_profile_build(tx, (dml_profile_role)(DML_PROFILE_LIST_GET + i),
        DML_NODE_LITERAL, value, sources, 2, &projections[i], NULL));
  }
  SERVICE(dml_author_profile_build(tx, DML_PROFILE_WIP, DML_NODE_LITERAL, &ids[9],
      &collection[0].node_id, 1, &wip, NULL));
  size_t insert_members[] = {2, 3, 0, 1};
  dml_author_value insert_values[] = {
    {.kind = DML_AUTHOR_ID, .value.id = ids[0]}, {.kind = DML_AUTHOR_ID, .value.id = ids[5]},
    {.kind = DML_AUTHOR_ID, .value.id = ids[1]}, {.kind = DML_AUTHOR_ID, .value.id = ids[2]},
    {.kind = DML_AUTHOR_MAP, .value.children = {insert_members, 4}}
  };
  dml_author_plan *insert_plan = NULL;
  SERVICE(dml_author_plan_create(insert_values, 5, 4, &insert_plan, NULL));
  dml_object_id insert_datum = {0}; SERVICE(dml_author_plan_write(tx, insert_plan, &insert_datum, NULL));
  dml_object_id insert_sources[] = {collection[2].node_id, scalar, node(tx, DML_NODE_ERROR, ids[5])};
  dml_author_profile_result insertion = {0};
  SERVICE(dml_author_profile_build(tx, DML_PROFILE_MAP_INSERT, DML_NODE_LITERAL,
      &insert_datum, insert_sources, 3, &insertion, NULL));
  char source_name[DML_NAME_MAX_SIZE + 1];
  CHECK(dml_author_profile_source_name(DML_PROFILE_MAP_INSERT, 2, source_name) && !strcmp(source_name, "item"));
  CHECK(!dml_author_profile_source_name(DML_PROFILE_MAP_INSERT, 3, source_name));
  dml_author_plan_free(insert_plan);
  size_t insert_indices[] = {0, 1, 2};
  dml_author_node insert_nodes[] = {
    {.kind = DML_AUTHOR_NODE_STORED, .target = insert_sources[0]},
    {.kind = DML_AUTHOR_NODE_STORED, .target = insert_sources[1]},
    {.kind = DML_AUTHOR_NODE_STORED, .target = insert_sources[2]},
    {.kind = DML_AUTHOR_NODE_PROFILE, .target = insert_datum, .node_kind = DML_NODE_LITERAL,
     .role = DML_PROFILE_MAP_INSERT, .sources = insert_indices, .source_count = 3}
  };
  dml_author_nodes_plan *insert_staged = NULL;
  for (size_t arity = 0; arity < 3; arity++) {
    insert_nodes[3].source_count = arity;
    CHECK(dml_author_nodes_plan_create(insert_nodes, 4, 3, NULL, 0, &insert_staged, NULL) == DML_SERVICE_INVALID_ARGUMENT && !insert_staged);
  }
  insert_nodes[3].source_count = 3;
  SERVICE(dml_author_nodes_plan_create(insert_nodes, 4, 3, NULL, 0, &insert_staged, NULL));
  dml_author_nodes_result insert_written = {0};
  SERVICE(dml_author_nodes_write(tx, insert_staged, &insert_written, NULL));
  CHECK(same(insert_written.root, insertion.node_id));
  dml_author_nodes_result_free(&insert_written); dml_author_nodes_plan_free(insert_staged);
  OK(dml_txn_commit(&tx, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  dml_author_profile_result rejected = {0};
  CHECK(dml_author_profile_build(tx, DML_PROFILE_MAP_INSERT, DML_NODE_LITERAL,
      &insert_datum, insert_sources, 2, &rejected, NULL) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(same(rejected.node_id, (dml_object_id){0})); dml_txn_abort(&tx);
  OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL));
  for (unsigned i = 0; i < 3; ++i) {
    dml_profile_result result = {0};
    SERVICE(dml_profile_recognize(tx, &collection[i].dag_id, &result, NULL));
    CHECK(result.classification == DML_PROFILE_VALID && result.role == DML_PROFILE_LIST + i);
    dml_profile_result_free(&result);
  }
  for (unsigned i = 0; i < 4; ++i) {
    dml_profile_result result = {0};
    SERVICE(dml_profile_recognize(tx, &projections[i].dag_id, &result, NULL));
    CHECK(result.classification == DML_PROFILE_VALID && result.role == DML_PROFILE_LIST_GET + i);
    dml_profile_result_free(&result);
  }
  dml_profile_result inserted = {0};
  SERVICE(dml_profile_recognize(tx, &insertion.dag_id, &inserted, NULL));
  CHECK(inserted.classification == DML_PROFILE_VALID && inserted.role == DML_PROFILE_MAP_INSERT);
  dml_profile_result_free(&inserted);
  SERVICE(dml_profile_provenance(tx, DML_REC_DAG, &insertion.dag_id,
      dml_author_plan_value_packed(plan, 0), false, &inserted, NULL));
  CHECK(inserted.classification == DML_PROFILE_FAILED && same(inserted.node_id, insert_sources[2]));
  dml_profile_result_free(&inserted);
  dml_profile_result provenance = {0};
  dml_bytes selector = dml_author_plan_value_packed(plan, 8);
  SERVICE(dml_profile_provenance(tx, DML_REC_DAG, &collection[0].dag_id, selector, false, &provenance, NULL));
  CHECK(same(provenance.node_id, scalar));
  dml_txn_abort(&tx);
  captured_wip(repo, scalar, key);
  OK(dml_repo_close(&repo, NULL));
  CHECK(same(*dml_author_plan_root(plan), output));
  CHECK(provenance.datum.len != 0); dml_profile_result_free(&provenance);
  dml_author_plan_free(plan);
  puts("installed author: PASS"); return 0;
}
