#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dml/cas.h"
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "installed_pack:%d: %s\n", __LINE__, #c); exit(1); } } while (0)
static void le(uint8_t *p, uint64_t n, size_t count) { for (size_t i = 0; i < count; i++) { p[i] = (uint8_t)n; n >>= 8; } }
int main(int argc, char **argv) {
  CHECK(argc == 2); char source[4096], pack[4096], tail[4096];
  CHECK(snprintf(source, sizeof(source), "%s/installed.frames", argv[1]) > 0);
  CHECK(snprintf(pack, sizeof(pack), "%s/installed.pack", argv[1]) > 0);
  CHECK(snprintf(tail, sizeof(tail), "%s/installed.idx", argv[1]) > 0);
  dml_buffer record = {0}; dml_object_id id;
  dml_datum_input input = {.kind = DML_DATUM_I64, .value.i64 = 123};
  CHECK(dml_datum_encode(&input, &record, NULL) == DML_OK);
  CHECK(dml_datum_id(record.data, record.len, &id, NULL) == DML_OK);
  uint8_t header[16] = {'D','M','L','F',1}, frame[24] = {2};
  le(header + 8, 1, 8); le(frame + 4, record.len, 4); memcpy(frame + 8, id.bytes, 16);
  FILE *file = fopen(source, "wb"); CHECK(file != NULL);
  CHECK(fwrite(header, 1, 16, file) == 16 && fwrite(frame, 1, 24, file) == 24);
  CHECK(fwrite(record.data, 1, record.len, file) == record.len && fclose(file) == 0);
  dml_cas_pack_info info = {0}; dml_service_error error = {0};
  CHECK(dml_cas_pack_build(source, pack, argv[1], &info, &error) == DML_SERVICE_OK);
  CHECK(info.records == 1 && info.chunks == 1 && info.index_offset >= 12 && info.size > info.index_offset);
  CHECK(dml_cas_pack_validate(pack, &info, argv[1], &error) == DML_SERVICE_OK);
  file = fopen(pack, "rb"); CHECK(file != NULL);
  FILE *output = fopen(tail, "wb"); CHECK(output != NULL);
  for (uint64_t i = 0; i < info.size; i++) {
    int byte = fgetc(file); CHECK(byte != EOF);
    if (i >= info.index_offset) CHECK(fputc(byte, output) != EOF);
  }
  CHECK(fgetc(file) == EOF && fclose(file) == 0 && fclose(output) == 0);
  dml_cas_pack_index *index = NULL; dml_cas_pack_info descriptor = info; descriptor.chunks = 0;
  CHECK(dml_cas_pack_index_open(tail, &descriptor, argv[1], &index, &error) == DML_SERVICE_OK);
  uint64_t position = 0; bool found = false; dml_cas_pack_entry row = {0};
  CHECK(dml_cas_pack_index_next(index, &position, &row, &found, &error) == DML_SERVICE_OK);
  CHECK(found && position == 1 && row.type == DML_REC_DATUM && memcmp(row.id.bytes, id.bytes, 16) == 0);
  CHECK(row.frame_len == record.len + 24 && row.chunk_offset == 12 && row.offset_in_chunk == 0);
  dml_cas_pack_entry saved = row;
  CHECK(dml_cas_pack_index_next(index, &position, &row, &found, &error) == DML_SERVICE_OK);
  CHECK(!found && position == 1 && memcmp(&row, &saved, sizeof(row)) == 0);
  dml_cas_pack_index_close(index); dml_cas_pack_index_close(NULL);
  dml_buffer_free(&record);
  puts("installed DMLK build/whole validation/copied sorted index: passed"); return 0;
}
