/* Public-only checked dependency consumer, also compiled against a test-only
 * allocator-instrumented object.c. Fixture construction stays independent of
 * the cursor and checks the existing decoder's exact rejection status. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dml/dml.h"

#define REQUIRE(condition) do { if (!(condition)) { \
  fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); exit(1); \
} } while (0)
#define OK(expression) REQUIRE((expression) == DML_OK)

#ifdef DML_DEPENDENCY_FAULT_TEST
static size_t allocation_count, allocation_size, fail_at;
void *dml_dependency_malloc(size_t size) {
  allocation_count++;
  allocation_size = size;
  if (fail_at != 0 && allocation_count == fail_at) return NULL;
  return malloc(size);
}
#endif

static dml_object_id identity(size_t value) {
  dml_object_id id = {{0}};
  /* Big-endian bytes make increasing fixtures canonically sorted. */
  for (size_t i = 0; i < sizeof(value); i++) {
    id.bytes[15 - i] = (uint8_t)(value >> (8 * i));
  }
  return id;
}

static void write32(uint8_t *data, uint32_t value) {
  for (size_t i = 0; i < 4; i++) data[i] = (uint8_t)(value >> (8 * i));
}

static void check_record(dml_buffer packed, const dml_record_type *kinds,
                         const dml_object_id *ids, size_t count) {
  dml_dependency_cursor *cursor = NULL;
  dml_error error = {0};
  OK(dml_dependencies_open((dml_bytes){packed.data, packed.len}, &cursor, &error));
  REQUIRE(cursor != NULL && error.code == DML_OK);
  for (size_t i = 0; i < count; i++) {
    bool has = false;
    dml_record_type kind = DML_REC_META;
    dml_object_id id = identity(999);
    OK(dml_dependencies_next(cursor, &has, &kind, &id, &error));
    REQUIRE(has && kind == kinds[i] && memcmp(&id, &ids[i], sizeof(id)) == 0);
  }
  for (size_t i = 0; i < 3; i++) {
    bool has = true;
    dml_record_type kind = DML_REC_META;
    dml_object_id id = identity(999), saved = id;
    OK(dml_dependencies_next(cursor, &has, &kind, &id, &error));
    REQUIRE(!has && kind == DML_REC_META && memcmp(&id, &saved, sizeof(id)) == 0);
  }
  dml_dependencies_close(cursor);
}

static void reject_record(dml_bytes packed, dml_status expected) {
  dml_dependency_cursor *cursor = NULL;
  dml_error error = {0};
  REQUIRE(dml_dependencies_open(packed, &cursor, &error) == expected);
  REQUIRE(cursor == NULL && error.code == expected);
}

static void decoder_rejection(dml_bytes packed) {
  dml_status expected = dml_record_validate(packed.data, packed.len, NULL);
  REQUIRE(expected != DML_OK);
  reject_record(packed, expected);
}

static void truncations(dml_buffer packed) {
  uint8_t *copy = malloc(packed.len);
  REQUIRE(copy != NULL);
  for (size_t len = 0; len < packed.len; len++) {
    decoder_rejection((dml_bytes){packed.data, len});
    if (len >= 20) {
      memcpy(copy, packed.data, len);
      write32(copy + 8, (uint32_t)len);
      decoder_rejection((dml_bytes){copy, len});
    }
  }
  free(copy);
}

static dml_buffer datum(dml_datum_input input) {
  dml_buffer result = {0};
  OK(dml_datum_encode(&input, &result, NULL));
  return result;
}

static dml_buffer object(dml_object_input input) {
  dml_buffer result = {0};
  OK(dml_object_encode(&input, &result, NULL));
  return result;
}

static void positive_and_truncated(void) {
  const uint8_t text[] = "hello", uri[] = "dml://example/value";
  dml_datum_input scalars[] = {
    {.kind = DML_DATUM_NULL}, {.kind = DML_DATUM_BOOL, .value.boolean = true},
    {.kind = DML_DATUM_I64, .value.i64 = -42}, {.kind = DML_DATUM_F64, .value.f64 = 1.25},
    {.kind = DML_DATUM_BYTES, .value.bytes = {text, sizeof(text) - 1}},
    {.kind = DML_DATUM_STRING, .value.bytes = {text, sizeof(text) - 1}},
    {.kind = DML_DATUM_URI, .value.bytes = {uri, sizeof(uri) - 1}},
  };
  for (size_t i = 0; i < sizeof(scalars) / sizeof(*scalars); i++) {
    dml_buffer packed = datum(scalars[i]);
    check_record(packed, NULL, NULL, 0);
    truncations(packed);
    dml_buffer_free(&packed);
  }
  dml_object_id ids[] = {identity(1), identity(2), identity(1)};
  const dml_record_type datums[] = {DML_REC_DATUM, DML_REC_DATUM, DML_REC_DATUM, DML_REC_DATUM};
  for (dml_datum_kind kind = DML_DATUM_LIST; kind <= DML_DATUM_SET; kind++) {
    for (size_t count = 0; count <= (kind == DML_DATUM_SET ? 2u : 3u); count++) {
      dml_buffer packed = datum((dml_datum_input){.kind = kind, .value.ids = {ids, count}});
      check_record(packed, datums, ids, count);
      truncations(packed);
      dml_buffer_free(&packed);
    }
  }
  for (size_t count = 0; count <= 3; count++) {
    dml_object_id sorted[] = {identity(1), identity(count == 3 ? 1 : 2), identity(2)};
    dml_buffer packed = datum((dml_datum_input){.kind = DML_DATUM_MULTISET, .value.ids = {ids, count}});
    check_record(packed, datums, sorted, count);
    truncations(packed);
    dml_buffer_free(&packed);
  }
  dml_datum_map_entry entries[] = {{identity(1), identity(3)}, {identity(2), identity(3)}};
  dml_object_id map_ids[] = {identity(1), identity(3), identity(2), identity(3)};
  for (size_t count = 0; count <= 2; count++) {
    dml_buffer packed = datum((dml_datum_input){.kind = DML_DATUM_MAP, .value.map = {entries, count}});
    check_record(packed, datums, map_ids, count * 2);
    truncations(packed);
    dml_buffer_free(&packed);
  }
  dml_buffer error = datum((dml_datum_input){.kind = DML_DATUM_ERROR, .value.target = ids[0]});
  check_record(error, datums, ids, 1);
  truncations(error);
  dml_buffer_free(&error);
  for (uint32_t kind = DML_NODE_LITERAL; kind <= DML_NODE_ERROR; kind++) {
    dml_buffer packed = object((dml_object_input){.type = DML_REC_NODE, .value.node = {kind, ids[0]}});
    dml_record_type target = kind == DML_NODE_SUBDAG ? DML_REC_DAG : DML_REC_DATUM;
    check_record(packed, &target, ids, 1);
    truncations(packed);
    dml_buffer_free(&packed);
  }
  dml_dag_binding bindings[] = {{{(const uint8_t *)"a", 1}, ids[0]},
                                {{(const uint8_t *)"b", 1}, ids[1]}};
  dml_tree_entry trees[] = {{{(const uint8_t *)"a", 1}, ids[0]},
                            {{(const uint8_t *)"b", 1}, ids[0]}};
  for (size_t count = 0; count <= 2; count++) {
    dml_buffer dag = object((dml_object_input){.type = DML_REC_DAG,
      .value.dag = {ids[0], bindings, count}});
    dml_record_type nodes[] = {DML_REC_NODE, DML_REC_NODE, DML_REC_NODE};
    dml_object_id dag_ids[] = {ids[0], ids[0], ids[1]};
    check_record(dag, nodes, dag_ids, count + 1);
    truncations(dag);
    dml_buffer_free(&dag);
    dml_buffer tree = object((dml_object_input){.type = DML_REC_TREE, .value.tree = {trees, count}});
    dml_record_type dags[] = {DML_REC_DAG, DML_REC_DAG};
    dml_object_id tree_ids[] = {ids[0], ids[0]};
    check_record(tree, dags, tree_ids, count);
    truncations(tree);
    dml_buffer_free(&tree);
    dml_object_id parents[] = {identity(3), identity(1)}; /* Ordered, not sorted. */
    dml_buffer commit = object((dml_object_input){.type = DML_REC_COMMIT,
      .value.commit = {ids[0], {parents, count}}});
    dml_record_type commits[] = {DML_REC_TREE, DML_REC_COMMIT, DML_REC_COMMIT};
    dml_object_id commit_ids[] = {ids[0], parents[0], parents[1]};
    check_record(commit, commits, commit_ids, count + 1);
    truncations(commit);
    dml_buffer_free(&commit);
  }
}

static void malformed(void) {
  dml_buffer packed = datum((dml_datum_input){.kind = DML_DATUM_STRING,
    .value.bytes = {(const uint8_t *)"abc", 3}});
  const uint16_t unsupported[] = {0, 7, 8, 9, 10, 11, UINT16_MAX};
  for (size_t i = 0; i < sizeof(unsupported) / sizeof(*unsupported); i++) {
    packed.data[6] = (uint8_t)unsupported[i];
    packed.data[7] = (uint8_t)(unsupported[i] >> 8);
    decoder_rejection((dml_bytes){packed.data, packed.len});
  }
  packed.data[6] = DML_REC_DATUM;
  packed.data[7] = 0;
  packed.data[40] = 0xff;
  decoder_rejection((dml_bytes){packed.data, packed.len});
  packed.data[40] = 'a';
  memset(packed.data + 24, 0xff, 8); /* Overlarge declared payload. */
  decoder_rejection((dml_bytes){packed.data, packed.len});
  dml_buffer_free(&packed);
  uint8_t meta[24] = {'D', 'M', 'L', '1', 1, 0, DML_REC_META};
  write32(meta + 8, sizeof(meta));
  write32(meta + 20, DML_SCHEMA_VERSION);
  OK(dml_record_validate(meta, sizeof(meta), NULL));
  reject_record((dml_bytes){meta, sizeof(meta)}, DML_INVALID_KIND);
  meta[20] = 255;
  decoder_rejection((dml_bytes){meta, sizeof(meta)});
  packed = object((dml_object_input){.type = DML_REC_NODE,
    .value.node = {DML_NODE_LITERAL, identity(1)}});
  write32(packed.data + 20, 99);
  decoder_rejection((dml_bytes){packed.data, packed.len});
  dml_buffer_free(&packed);
  dml_tree_entry items[] = {{{(const uint8_t *)"a", 1}, identity(1)},
                            {{(const uint8_t *)"b", 1}, identity(2)}};
  packed = object((dml_object_input){.type = DML_REC_TREE, .value.tree = {items, 2}});
  packed.data[28] = '.';
  decoder_rejection((dml_bytes){packed.data, packed.len});
  packed.data[28] = 'a'; packed.data[49] = 'a';
  decoder_rejection((dml_bytes){packed.data, packed.len});
  write32(packed.data + 20, UINT32_MAX);
  decoder_rejection((dml_bytes){packed.data, packed.len});
  dml_buffer_free(&packed);
  dml_object_id duplicates[] = {identity(1), identity(2)};
  packed = datum((dml_datum_input){.kind = DML_DATUM_SET, .value.ids = {duplicates, 2}});
  memcpy(packed.data + 60, packed.data + 44, 16);
  decoder_rejection((dml_bytes){packed.data, packed.len});
  dml_buffer_free(&packed);
  packed = datum((dml_datum_input){.kind = DML_DATUM_NULL});
  reject_record((dml_bytes){NULL, 1}, DML_INVALID_ARGUMENT);
  reject_record((dml_bytes){NULL, 0}, DML_INVALID_HEADER);
#if SIZE_MAX > UINT32_MAX
  reject_record((dml_bytes){packed.data, (size_t)UINT32_MAX + 1}, DML_INVALID_HEADER);
  reject_record((dml_bytes){packed.data, SIZE_MAX}, DML_INVALID_HEADER);
#endif
  dml_buffer_free(&packed);
}

static void arguments_and_lifetime(void) {
  dml_buffer packed = datum((dml_datum_input){.kind = DML_DATUM_ERROR, .value.target = identity(7)});
  dml_bytes bytes = {packed.data, packed.len};
  dml_dependency_cursor *cursor = NULL;
  REQUIRE(dml_dependencies_open(bytes, NULL, NULL) == DML_INVALID_ARGUMENT);
  REQUIRE(dml_dependencies_open(bytes, (dml_dependency_cursor **)(void *)packed.data, NULL) == DML_INVALID_ARGUMENT);
  OK(dml_dependencies_open(bytes, &cursor, NULL));
  dml_dependency_cursor *saved = cursor;
  REQUIRE(dml_dependencies_open(bytes, &cursor, NULL) == DML_INVALID_ARGUMENT && cursor == saved);
  bool has = false;
  dml_record_type kind = DML_REC_META;
  dml_object_id id = identity(999), original = id;
  REQUIRE(dml_dependencies_next(NULL, &has, &kind, &id, NULL) == DML_INVALID_ARGUMENT);
  REQUIRE(dml_dependencies_next(cursor, NULL, &kind, &id, NULL) == DML_INVALID_ARGUMENT);
  REQUIRE(dml_dependencies_next(cursor, &has, NULL, &id, NULL) == DML_INVALID_ARGUMENT);
  REQUIRE(dml_dependencies_next(cursor, &has, &kind, NULL, NULL) == DML_INVALID_ARGUMENT);
  REQUIRE(dml_dependencies_next(cursor, &has, (dml_record_type *)(void *)&id, &id, NULL) == DML_INVALID_ARGUMENT);
  REQUIRE(dml_dependencies_next(cursor, (bool *)(void *)&kind, &kind, &id, NULL) == DML_INVALID_ARGUMENT);
  REQUIRE(dml_dependencies_next(cursor, &has, &kind, (dml_object_id *)(void *)packed.data, NULL) == DML_INVALID_ARGUMENT);
  REQUIRE(dml_dependencies_next(cursor, &has, &kind, (dml_object_id *)(void *)cursor, NULL) == DML_INVALID_ARGUMENT);
  REQUIRE(!has && kind == DML_REC_META && memcmp(&id, &original, sizeof(id)) == 0);
  OK(dml_dependencies_next(cursor, &has, &kind, &id, NULL));
  REQUIRE(has && kind == DML_REC_DATUM && memcmp(&id, packed.data + 40, 16) == 0);
  dml_dependencies_close(cursor);
  dml_dependencies_close(NULL);
  dml_buffer_free(&packed);
  REQUIRE(memcmp(&id, &(dml_object_id){{0}}, 16) != 0);
  dml_object_id expected = identity(7);
  REQUIRE(memcmp(&id, &expected, sizeof(id)) == 0); /* Copy survives input release. */
}

static void names(void) {
  uint8_t name[129]; memset(name, 'a', sizeof(name));
  OK(dml_name_validate((dml_bytes){name, 128}, NULL));
  REQUIRE(dml_name_validate((dml_bytes){name, 129}, NULL) == DML_INVALID_ARGUMENT);
  REQUIRE(dml_name_validate((dml_bytes){name, 0}, NULL) == DML_INVALID_ARGUMENT);
  REQUIRE(dml_name_validate((dml_bytes){NULL, 1}, NULL) == DML_INVALID_ARGUMENT);
  const uint8_t bad[] = {'.', '_', '-', '/', 0, 0xff};
  for (size_t i = 0; i < sizeof(bad); i++) {
    name[0] = bad[i];
    REQUIRE(dml_name_validate((dml_bytes){name, 1}, NULL) == DML_INVALID_ARGUMENT);
  }
  name[0] = 'A'; name[1] = 0;
  REQUIRE(dml_name_validate((dml_bytes){name, 2}, NULL) == DML_INVALID_ARGUMENT);
  OK(dml_name_validate((dml_bytes){(const uint8_t *)"Z9._-", 5}, NULL));
}

static void resources_and_faults(void) {
  const size_t count = 1024 * 1024;
  dml_object_id *ids = malloc(count * sizeof(*ids));
  REQUIRE(ids != NULL);
  for (size_t i = 0; i < count; i++) ids[i] = identity(i);
  for (size_t variant = 0; variant < 2; variant++) {
    dml_buffer packed = variant == 0
      ? datum((dml_datum_input){.kind = DML_DATUM_LIST, .value.ids = {ids, count}})
      : object((dml_object_input){.type = DML_REC_COMMIT, .value.commit = {identity(0), {ids, count}}});
    dml_dependency_cursor *cursor = NULL;
#ifdef DML_DEPENDENCY_FAULT_TEST
    allocation_count = 0;
#endif
    OK(dml_dependencies_open((dml_bytes){packed.data, packed.len}, &cursor, NULL));
#ifdef DML_DEPENDENCY_FAULT_TEST
    REQUIRE(allocation_size <= 128 && allocation_count == variant + 1);
    size_t allocations = allocation_count;
#endif
    for (size_t i = 0; i < count + variant; i++) {
      bool has = false;
      dml_record_type kind = DML_REC_META;
      dml_object_id id;
      OK(dml_dependencies_next(cursor, &has, &kind, &id, NULL));
      REQUIRE(has);
      dml_object_id expected = identity(variant && i ? i - 1 : i);
      REQUIRE(memcmp(&id, &expected, sizeof(id)) == 0);
      REQUIRE(kind == (variant ? (i ? DML_REC_COMMIT : DML_REC_TREE) : DML_REC_DATUM));
    }
#ifdef DML_DEPENDENCY_FAULT_TEST
    REQUIRE(allocation_count == allocations); /* Iteration never allocates. */
#endif
    dml_dependencies_close(cursor);
#ifdef DML_DEPENDENCY_FAULT_TEST
    /* Both the large-parent validation scratch and cursor allocation can fail. */
    for (size_t point = 1; point <= variant + 1; point++) {
      allocation_count = 0; fail_at = point;
      reject_record((dml_bytes){packed.data, packed.len}, DML_OUT_OF_MEMORY);
      REQUIRE(allocation_count == point);
    }
    fail_at = 0;
#endif
    dml_buffer_free(&packed);
  }
  free(ids);
#ifdef DML_DEPENDENCY_FAULT_TEST
  dml_buffer packed = datum((dml_datum_input){.kind = DML_DATUM_NULL});
  allocation_count = 0; fail_at = 1;
  reject_record((dml_bytes){packed.data, packed.len}, DML_OUT_OF_MEMORY);
  REQUIRE(allocation_count == 1);
  allocation_count = 0;
  packed.data[0] = 0;
  reject_record((dml_bytes){packed.data, packed.len}, DML_INVALID_HEADER);
  REQUIRE(allocation_count == 0); /* Validation precedes cursor allocation. */
  dml_dependency_cursor *dirty = (dml_dependency_cursor *)(void *)packed.data;
  REQUIRE(dml_dependencies_open((dml_bytes){NULL, 1}, &dirty, NULL) == DML_INVALID_ARGUMENT);
  REQUIRE(allocation_count == 0);
  fail_at = 0;
  dml_buffer_free(&packed);
#endif
}

int main(void) {
  positive_and_truncated();
  malformed();
  arguments_and_lifetime();
  names();
  resources_and_faults();
  puts("Checked dependencies, exact decoder errors, names, copied lifetimes and resource checks passed.");
  return 0;
}
