#ifndef DML_EXAMPLE_TRANSFER_STREAM_H
#define DML_EXAMPLE_TRANSFER_STREAM_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dml/dml.h"

/* Informative small-example assembler, not an installed native exporter.
 * One source read transaction selects all bytes. Explicit example bounds keep
 * this recursive, in-memory traversal small; production sync uses disk indexes. */
typedef struct { dml_record_type type; dml_object_id id; bool done; } stream_seen;
typedef struct {
  dml_txn *txn;
  FILE *file;
  stream_seen *seen;
  size_t count;
  dml_error *error;
} stream_writer;
static inline void stream_le(uint8_t *out, uint64_t value, size_t n) {
  for (size_t i = 0; i < n; ++i) out[i] = (uint8_t)(value >> (8 * i));
}
static inline dml_status stream_visit(stream_writer *w, dml_record_type type,
                                       const dml_object_id *id, size_t depth) {
  for (size_t i = 0; i < w->count; ++i) {
    if (w->seen[i].type == type && memcmp(w->seen[i].id.bytes, id->bytes, 16) == 0)
      return w->seen[i].done ? DML_OK : DML_INTEGRITY_ERROR;
  }
  if (depth >= 256 || w->count == 4096) return DML_INVALID_BOUNDS;
  size_t index = w->count++;
  w->seen[index] = (stream_seen){.type = type, .id = *id};
  dml_buffer packed = {0};
  dml_status s = type == DML_REC_DATUM
    ? dml_txn_get_datum(w->txn, id, &packed, w->error)
    : dml_txn_get_object(w->txn, type, id, &packed, w->error);
  if (s == DML_OK && packed.len > (16u << 20)) s = DML_INVALID_BOUNDS;
  if (s == DML_OK && type == DML_REC_DATUM) {
    dml_datum_view view;
    s = dml_datum_decode(packed.data, packed.len, &view, w->error);
    if (s == DML_OK && (view.kind == DML_DATUM_LIST || view.kind == DML_DATUM_SET || view.kind == DML_DATUM_MAP || view.kind == DML_DATUM_ERROR)) {
      for (size_t i = 0; s == DML_OK && i < view.count; ++i) {
        if (view.kind == DML_DATUM_MAP) {
          dml_datum_map_entry entry;
          s = dml_datum_view_map_entry(&view, i, &entry, w->error);
          if (s == DML_OK) s = stream_visit(w, DML_REC_DATUM, &entry.key, depth + 1);
          if (s == DML_OK) s = stream_visit(w, DML_REC_DATUM, &entry.value, depth + 1);
        } else {
          dml_object_id member;
          s = dml_datum_view_id(&view, i, &member, w->error);
          if (s == DML_OK) s = stream_visit(w, DML_REC_DATUM, &member, depth + 1);
        }
      }
    }
  } else if (s == DML_OK) {
    dml_object_view view;
    s = dml_object_decode(packed.data, packed.len, &view, w->error);
    if (s == DML_OK && type != DML_REC_TREE) {
      dml_record_type target = type == DML_REC_NODE
        ? (view.node_kind == DML_NODE_SUBDAG ? DML_REC_DAG : DML_REC_DATUM)
        : (type == DML_REC_DAG ? DML_REC_NODE : DML_REC_TREE);
      s = stream_visit(w, target, &view.reference, depth + 1);
    }
    for (size_t i = 0; s == DML_OK && i < view.count; ++i) {
      if (type == DML_REC_TREE) {
        dml_tree_entry entry;
        s = dml_object_view_entry(&view, i, &entry, w->error);
        if (s == DML_OK) s = stream_visit(w, DML_REC_DAG, &entry.dag, depth + 1);
      } else if (type == DML_REC_DAG) {
        dml_dag_binding binding;
        s = dml_object_view_binding(&view, i, &binding, w->error);
        if (s == DML_OK) s = stream_visit(w, DML_REC_NODE, &binding.node, depth + 1);
      } else if (type == DML_REC_COMMIT) {
        dml_object_id parent;
        s = dml_object_view_parent(&view, i, &parent, w->error);
        if (s == DML_OK) s = stream_visit(w, DML_REC_COMMIT, &parent, depth + 1);
      }
    }
  }
  if (s == DML_OK) {
    uint8_t frame[24] = {0};
    stream_le(frame, type, 2); stream_le(frame + 4, packed.len, 4);
    memcpy(frame + 8, id->bytes, 16);
    if (fwrite(frame, 1, sizeof(frame), w->file) != sizeof(frame) ||
        fwrite(packed.data, 1, packed.len, w->file) != packed.len) s = DML_STORAGE_ERROR;
  }
  dml_buffer_free(&packed);
  if (s == DML_OK) w->seen[index].done = true;
  return s;
}
static inline dml_status example_export_stream(dml_repo *repo, const dml_object_id *root,
                                                 const char *path, dml_error *error) {
  stream_writer w = {.error = error};
  w.seen = calloc(4096, sizeof(*w.seen));
  if (w.seen == NULL) return DML_OUT_OF_MEMORY;
  dml_status s = dml_txn_begin(repo, DML_TXN_READ, &w.txn, error);
  if (s == DML_OK) {
    w.file = fopen(path, "wbx");
    if (w.file == NULL) s = DML_STORAGE_ERROR;
  }
  uint8_t header[40] = {'D', 'M', 'L', 'L', 1, 0, 0, 0, 1};
  memcpy(header + 24, root->bytes, 16);
  if (s == DML_OK && fwrite(header, 1, sizeof(header), w.file) != sizeof(header)) s = DML_STORAGE_ERROR;
  if (s == DML_OK) s = stream_visit(&w, DML_REC_COMMIT, root, 0);
  if (s == DML_OK) {
    stream_le(header + 16, w.count, 8);
    if (fseek(w.file, 0, SEEK_SET) != 0 || fwrite(header, 1, sizeof(header), w.file) != sizeof(header)) s = DML_STORAGE_ERROR;
  }
  if (w.file != NULL) {
    if (fclose(w.file) != 0 && s == DML_OK) s = DML_STORAGE_ERROR;
    if (s != DML_OK) (void)remove(path);
  }
  dml_txn_abort(&w.txn); free(w.seen);
  return s;
}
static inline char *example_scratch(const char *path) {
  size_t n = strlen(path);
  char *scratch = malloc(n + sizeof(".scratch"));
  if (scratch != NULL) { memcpy(scratch, path, n); memcpy(scratch + n, ".scratch", sizeof(".scratch")); }
  return scratch;
}
#endif
