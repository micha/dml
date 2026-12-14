#define PY_SSIZE_T_CLEAN
#include "core_internal.h"
#include "dml/cas.h"
#include <stdlib.h>
#include <string.h>

#define CAS_CAPSULE DML_PYTHON_MODULE_NAME ".cas_snapshot"
typedef struct { dml_cas_snapshot *value; int busy; } cas_owner;
typedef struct { PyObject *fetch, *available, *attempt, *put, *metadata, *list, *read, *remove; } cas_callbacks;

static cas_owner *owner_get(PyObject *value) {
  return PyCapsule_GetPointer(value, CAS_CAPSULE);
}
static cas_owner *owner_open(PyObject *value) {
  cas_owner *owner = owner_get(value);
  if (owner != NULL && (owner->value == NULL || owner->busy)) {
    PyErr_SetString(PyExc_RuntimeError, owner->busy ? "CAS snapshot is busy" : "CAS snapshot is closed");
    return NULL;
  }
  return owner;
}
static void owner_destroy(PyObject *value) {
  cas_owner *owner = owner_get(value);
  if (owner != NULL) { dml_cas_snapshot_close(owner->value); PyMem_Free(owner); }
  else PyErr_Clear();
}
static PyObject *hex_copy(const uint8_t *value, size_t count) {
  static const char digits[] = "0123456789abcdef";
  char text[64];
  for (size_t i = 0; i < count; ++i) {
    text[2*i] = digits[value[i] >> 4]; text[2*i+1] = digits[value[i] & 15];
  }
  return PyUnicode_FromStringAndSize(text, (Py_ssize_t)(count*2));
}
PyObject *dml_python_pack_info(const dml_cas_pack_info *pack) {
  PyObject *sha = hex_copy(pack->sha256, 32), *index = hex_copy(pack->index_sha256, 32);
  PyObject *out = sha == NULL || index == NULL ? NULL :
      Py_BuildValue("{s:O,s:O,s:K,s:K,s:I,s:I}", "sha256", sha, "index_sha256", index,
          "size", (unsigned long long)pack->size, "index_offset", (unsigned long long)pack->index_offset,
          "records", pack->records, "chunks", pack->chunks);
  Py_XDECREF(sha); Py_XDECREF(index);
  return out;
}
static int pack_digest(PyObject *value, uint8_t out[32]) {
  if (!PyUnicode_CheckExact(value)) {
    PyErr_SetString(PyExc_TypeError, "pack digest must be a lowercase hex string"); return 0;
  }
  Py_ssize_t size = 0;
  const char *text = PyUnicode_AsUTF8AndSize(value, &size);
  if (text == NULL) return 0;
  if (size != 64) { PyErr_SetString(PyExc_ValueError, "pack digest must contain 64 lowercase hex digits"); return 0; }
  for (size_t i = 0; i < 32; ++i) {
    unsigned byte = 0;
    for (size_t j = 0; j < 2; ++j) {
      unsigned char ch = (unsigned char)text[2*i+j];
      if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) {
        PyErr_SetString(PyExc_ValueError, "pack digest must contain 64 lowercase hex digits"); return 0;
      }
      byte = byte * 16 + (ch <= '9' ? ch - '0' : ch - 'a' + 10);
    }
    out[i] = (uint8_t)byte;
  }
  return 1;
}
int dml_python_read_pack_info(PyObject *value, dml_cas_pack_info *out) {
  static const char *const names[] = {"sha256", "index_sha256", "size", "index_offset", "records", "chunks"};
  if (!PyDict_CheckExact(value) || PyDict_Size(value) != 6) {
    PyErr_SetString(PyExc_TypeError, "pack info requires exactly six fields"); return 0;
  }
  PyObject *fields[6];
  for (size_t i = 0; i < 6; ++i) {
    fields[i] = PyDict_GetItemString(value, names[i]);
    if (fields[i] == NULL) { PyErr_SetString(PyExc_ValueError, "pack info field missing"); return 0; }
    if (i >= 2 && !PyLong_CheckExact(fields[i])) {
      PyErr_SetString(PyExc_TypeError, "pack sizes and counts must be exact integers"); return 0;
    }
  }
  dml_cas_pack_info pack = {0};
  if (!pack_digest(fields[0], pack.sha256) || !pack_digest(fields[1], pack.index_sha256)) return 0;
  pack.size = PyLong_AsUnsignedLongLong(fields[2]); if (PyErr_Occurred()) return 0;
  pack.index_offset = PyLong_AsUnsignedLongLong(fields[3]); if (PyErr_Occurred()) return 0;
  unsigned long long records = PyLong_AsUnsignedLongLong(fields[4]); if (PyErr_Occurred()) return 0;
  unsigned long long chunks = PyLong_AsUnsignedLongLong(fields[5]); if (PyErr_Occurred()) return 0;
  if (records > UINT32_MAX || chunks > UINT32_MAX) {
    PyErr_SetString(PyExc_OverflowError, "pack counts exceed uint32"); return 0;
  }
  pack.records = (uint32_t)records; pack.chunks = (uint32_t)chunks;
  *out = pack; return 1;
}
static PyObject *snapshot_open(PyObject *self, PyObject *args) {
  PyObject *metadata, *etag, *target;
  if (!PyArg_ParseTuple(args, "OOO:cas_snapshot_open", &metadata, &etag, &target)) return NULL;
  dml_bytes a = {0}, b = {0}, c = {0};
  if ((metadata != Py_None && !dml_python_read_bytes(metadata, &a)) ||
      (etag != Py_None && !dml_python_read_bytes(etag, &b)) || !dml_python_read_bytes(target, &c)) return NULL;
  cas_owner *owner = PyMem_Calloc(1, sizeof(*owner));
  if (owner == NULL) return PyErr_NoMemory();
  dml_service_error error = {0};
  dml_service_code code = dml_cas_snapshot_open(a, b, c, &owner->value, &error);
  if (code != DML_SERVICE_OK) { PyMem_Free(owner); return dml_python_raise_service(self, code, &error); }
  PyObject *out = PyCapsule_New(owner, CAS_CAPSULE, owner_destroy);
  if (out == NULL) { dml_cas_snapshot_close(owner->value); PyMem_Free(owner); }
  return out;
}
static PyObject *snapshot_info(PyObject *self, PyObject *value) {
  cas_owner *owner = owner_open(value); if (owner == NULL) return NULL;
  dml_buffer metadata = {0}, etag = {0}, target = {0}; dml_service_error error = {0};
  dml_service_code code = dml_cas_snapshot_metadata(owner->value, &metadata, &error);
  if (code == DML_SERVICE_OK) code = dml_cas_snapshot_etag(owner->value, &etag, &error);
  if (code == DML_SERVICE_OK) code = dml_cas_snapshot_target(owner->value, &target, &error);
  PyObject *out = NULL, *packs = NULL, *a = NULL, *b = NULL, *c = NULL;
  if (code != DML_SERVICE_OK) goto done;
  a = PyBytes_FromStringAndSize((const char *)metadata.data, (Py_ssize_t)metadata.len);
  b = etag.len ? PyBytes_FromStringAndSize((const char *)etag.data, (Py_ssize_t)etag.len) : Py_NewRef(Py_None);
  c = PyBytes_FromStringAndSize((const char *)target.data, (Py_ssize_t)target.len);
  if (a == NULL || b == NULL || c == NULL) goto done;
  size_t count = dml_cas_snapshot_pack_count(owner->value);
  packs = PyTuple_New((Py_ssize_t)count); if (packs == NULL) goto done;
  for (size_t i = 0; i < count; ++i) {
    dml_cas_pack_info pack = {0};
    code = dml_cas_snapshot_pack(owner->value, i, &pack, &error);
    if (code != DML_SERVICE_OK) goto done;
    PyObject *row = dml_python_pack_info(&pack);
    if (row == NULL) goto done;
    PyTuple_SET_ITEM(packs, (Py_ssize_t)i, row);
  }
  out = Py_BuildValue("{s:O,s:O,s:O,s:O}", "metadata", a, "etag", b, "target", c, "packs", packs);
done:
  dml_buffer_free(&metadata); dml_buffer_free(&etag); dml_buffer_free(&target);
  Py_XDECREF(a); Py_XDECREF(b); Py_XDECREF(c); Py_XDECREF(packs);
  if (code != DML_SERVICE_OK) return dml_python_raise_service(self, code, &error);
  return out;
}
static void callback_cleanup(const dml_service_error *error) {
  if (!PyErr_Occurred() || error == NULL || !error->cleanup_native_code) return;
  PyObject *type = NULL, *value = NULL, *traceback = NULL;
  PyErr_Fetch(&type, &value, &traceback);
  PyErr_NormalizeException(&type, &value, &traceback);
  PyObject *native = PyLong_FromLong(error->cleanup_native_code);
  PyObject *detail = PyUnicode_FromString(error->cleanup_detail);
  if (value && native) (void)PyObject_SetAttrString(value, "cleanup_native_code", native);
  if (PyErr_Occurred()) PyErr_Clear();
  if (value && detail) (void)PyObject_SetAttrString(value, "cleanup_detail", detail);
  Py_XDECREF(native); Py_XDECREF(detail);
  if (PyErr_Occurred()) PyErr_Clear();
  PyErr_Restore(type, value, traceback);
}
static dml_service_code callback_error(dml_service_error *error) {
  if (!PyErr_Occurred()) PyErr_SetString(PyExc_RuntimeError, "CAS callback failed");
  if (error != NULL) { memset(error, 0, sizeof(*error)); error->code = DML_SERVICE_TRANSPORT_ERROR; }
  return DML_SERVICE_TRANSPORT_ERROR;
}
static dml_service_code fetch_callback(void *context, const uint8_t digest[32],
    uint64_t size, bool ranged, uint64_t start, uint64_t end,
    const char *destination, dml_service_error *error) {
  cas_callbacks *callbacks = context;
  PyObject *hex = hex_copy(digest, 32), *path = PyUnicode_DecodeFSDefault(destination);
  PyObject *out = hex == NULL || path == NULL ? NULL :
      PyObject_CallFunction(callbacks->fetch, "OKOKKO", hex, (unsigned long long)size,
          ranged ? Py_True : Py_False, (unsigned long long)start, (unsigned long long)end, path);
  Py_XDECREF(hex); Py_XDECREF(path);
  if (out == NULL) return callback_error(error);
  int absent = out == Py_False, valid = out == Py_None; Py_DECREF(out);
  if (absent) {
    if (error != NULL) { memset(error, 0, sizeof(*error)); error->code = DML_SERVICE_NOT_FOUND; }
    return DML_SERVICE_NOT_FOUND;
  }
  if (!valid) { PyErr_SetString(PyExc_TypeError, "CAS fetch callback must return None or exact False"); return callback_error(error); }
  return DML_SERVICE_OK;
}
static PyObject *snapshot_validate(PyObject *self, PyObject *args) {
  PyObject *value, *deep, *fetch, *parent, *map, *path = NULL;
  if (!PyArg_ParseTuple(args, "OOOOO:cas_snapshot_validate", &value, &deep, &fetch, &parent, &map)) return NULL;
  if (!PyBool_Check(deep) || !PyCallable_Check(fetch) || !PyLong_CheckExact(map)) {
    PyErr_SetString(PyExc_TypeError, "CAS validation requires bool depth, fetch and integer map size"); return NULL;
  }
  size_t map_size = PyLong_AsSize_t(map); if (PyErr_Occurred()) return NULL;
  if (parent != Py_None) {
    if (!PyUnicode_FSConverter(parent, &path)) return NULL;
    if (memchr(PyBytes_AS_STRING(path), '\0', (size_t)PyBytes_GET_SIZE(path))) {
      Py_DECREF(path); PyErr_SetString(PyExc_ValueError, "CAS scratch path contains NUL"); return NULL;
    }
  }
  cas_owner *owner = owner_open(value); if (owner == NULL) { Py_XDECREF(path); return NULL; }
  cas_callbacks callbacks = {.fetch = fetch}; dml_service_error error = {0};
  owner->busy = 1;
  dml_service_code code = dml_cas_snapshot_validate(owner->value, deep == Py_True, fetch_callback, &callbacks,
      path == NULL ? NULL : PyBytes_AS_STRING(path), map_size, &error);
  owner->busy = 0; Py_XDECREF(path);
  if (PyErr_Occurred()) { callback_cleanup(&error); return NULL; }
  if (code != DML_SERVICE_OK) return dml_python_raise_service(self, code, &error);
  Py_RETURN_NONE;
}
static PyObject *snapshot_close(PyObject *self, PyObject *value) {
  (void)self; cas_owner *owner = owner_get(value); if (owner == NULL) return NULL;
  if (owner->busy) { PyErr_SetString(PyExc_RuntimeError, "CAS snapshot is busy"); return NULL; }
  dml_cas_snapshot_close(owner->value); owner->value = NULL; Py_RETURN_NONE;
}
#define PUBLICATION_CAPSULE DML_PYTHON_MODULE_NAME ".cas_publication"
typedef struct { dml_cas_publication *value; PyObject *repository; unsigned long thread; int busy; } publication_owner;
static publication_owner *publication_get(PyObject *value, int closed) {
  if (!PyCapsule_IsValid(value, PUBLICATION_CAPSULE)) {
    PyErr_SetString(PyExc_TypeError, "expected CAS publication handle"); return NULL;
  }
  publication_owner *owner = PyCapsule_GetPointer(value, PUBLICATION_CAPSULE);
  if (owner->thread != PyThread_get_thread_ident()) {
    PyErr_SetString(PyExc_RuntimeError, "CAS publication used from another thread"); return NULL;
  }
  if (owner->busy || (!closed && owner->value == NULL)) {
    PyErr_SetString(PyExc_RuntimeError, owner->busy ? "CAS publication is busy" : "CAS publication is closed"); return NULL;
  }
  return owner;
}
static void publication_destroy(PyObject *value) {
  publication_owner *owner = PyCapsule_GetPointer(value, PUBLICATION_CAPSULE);
  if (owner != NULL) { dml_cas_publication_close(owner->value); dml_python_repo_release(owner->repository); PyMem_Free(owner); }
  else PyErr_Clear();
}
static int publication_path(PyObject *value, PyObject **out) {
  if (value == Py_None) return 1;
  if (!PyUnicode_FSConverter(value, out)) return 0;
  if (memchr(PyBytes_AS_STRING(*out), '\0', (size_t)PyBytes_GET_SIZE(*out))) {
    Py_CLEAR(*out); PyErr_SetString(PyExc_ValueError, "CAS path contains NUL"); return 0;
  }
  return 1;
}
static PyObject *publication_open(PyObject *self, PyObject *args) {
  PyObject *snapshot, *intent, *repository, *directory, *cache, *parent, *map, *now;
  PyObject *path = NULL, *data_path = NULL, *cache_path = NULL;
  if (!PyArg_ParseTuple(args, "OOOOOOOO:cas_publication_open", &snapshot, &intent, &repository,
      &directory, &cache, &parent, &map, &now)) return NULL;
  if (!PyLong_CheckExact(now) || !PyLong_CheckExact(map)) {
    PyErr_SetString(PyExc_TypeError, "CAS time and map size must be integers"); return NULL;
  }
  uint64_t timestamp = PyLong_AsUnsignedLongLong(now);
  if (PyErr_Occurred()) return NULL;
  size_t map_size = PyLong_AsSize_t(map);
  if (PyErr_Occurred()) return NULL;
  dml_bytes bytes = {0};
  if (!dml_python_read_bytes(intent, &bytes) || !publication_path(parent, &path) ||
      !publication_path(directory, &data_path) || !publication_path(cache, &cache_path)) {
    Py_XDECREF(path); Py_XDECREF(data_path); Py_XDECREF(cache_path); return NULL;
  }
  cas_owner *source = owner_open(snapshot);
  if (source == NULL) { Py_XDECREF(path); Py_XDECREF(data_path); Py_XDECREF(cache_path); return NULL; }
  publication_owner *owner = PyMem_Calloc(1, sizeof(*owner));
  if (owner == NULL) { Py_XDECREF(path); Py_XDECREF(data_path); Py_XDECREF(cache_path); return PyErr_NoMemory(); }
  owner->thread = PyThread_get_thread_ident();
  dml_cas_publication_options options = {.directory = data_path ? PyBytes_AS_STRING(data_path) : NULL,
      .pack_cache = cache_path ? PyBytes_AS_STRING(cache_path) : NULL,
      .scratch_parent = path ? PyBytes_AS_STRING(path) : NULL,
      .import_map_size = map_size, .now_epoch_s = timestamp};
  if (repository != Py_None) {
    if (!dml_python_repo_acquire(repository, &options.repository)) goto open_fail;
    owner->repository = repository;
  }
  if (!dml_python_repo_enter(owner->repository)) goto open_fail;
  dml_service_error error = {0}; source->busy = 1;
  dml_service_code code = dml_cas_publication_open(source->value, bytes, &options, &owner->value, &error);
  source->busy = 0; dml_python_repo_leave(owner->repository);
  Py_XDECREF(path); Py_XDECREF(data_path); Py_XDECREF(cache_path);
  if (code != DML_SERVICE_OK) {
    dml_python_repo_release(owner->repository); PyMem_Free(owner);
    return dml_python_raise_service(self, code, &error);
  }
  PyObject *out = PyCapsule_New(owner, PUBLICATION_CAPSULE, publication_destroy);
  if (out == NULL) {
    dml_cas_publication_close(owner->value); dml_python_repo_release(owner->repository); PyMem_Free(owner);
  }
  return out;
open_fail:
  Py_XDECREF(path); Py_XDECREF(data_path); Py_XDECREF(cache_path);
  dml_python_repo_release(owner->repository); PyMem_Free(owner); return NULL;
}
static PyObject *publication_info(PyObject *self, PyObject *value) {
  publication_owner *owner = publication_get(value, 0); if (owner == NULL) return NULL;
  if (!dml_python_repo_enter(owner->repository)) return NULL;
  dml_cas_publication_info info = {0}; dml_service_error error = {0};
  dml_service_code code = dml_cas_publication_inspect(owner->value, &info, &error);
  dml_python_repo_leave(owner->repository);
  if (code != DML_SERVICE_OK) return dml_python_raise_service(self, code, &error);
  return Py_BuildValue("{s:O,s:O,s:O,s:O,s:O,s:O}",
      "prepared", info.prepared ? Py_True : Py_False, "historical", info.historical ? Py_True : Py_False,
      "attempted", info.attempted ? Py_True : Py_False, "published", info.published ? Py_True : Py_False,
      "unknown", info.unknown ? Py_True : Py_False, "terminal", info.terminal ? Py_True : Py_False);
}
static PyObject *publication_prepare(PyObject *self, PyObject *args) {
  PyObject *value, *fetch;
  if (!PyArg_ParseTuple(args, "OO:cas_publication_prepare", &value, &fetch)) return NULL;
  if (!PyCallable_Check(fetch)) {
    PyErr_SetString(PyExc_TypeError, "CAS publication requires a fetch callback"); return NULL;
  }
  publication_owner *owner = publication_get(value, 0); if (owner == NULL) return NULL;
  if (!dml_python_repo_enter(owner->repository)) return NULL;
  cas_callbacks callbacks = {.fetch = fetch}; dml_service_error error = {0};
  owner->busy = 1;
  dml_service_code code = dml_cas_publication_prepare(owner->value, fetch_callback, &callbacks, &error);
  owner->busy = 0; dml_python_repo_leave(owner->repository);
  if (PyErr_Occurred()) { callback_cleanup(&error); return NULL; }
  if (code != DML_SERVICE_OK) return dml_python_raise_service(self, code, &error);
  Py_RETURN_NONE;
}
static PyObject *publication_pack_count(PyObject *self, PyObject *value) {
  (void)self;
  publication_owner *owner = publication_get(value, 0); if (owner == NULL) return NULL;
  if (!dml_python_repo_enter(owner->repository)) return NULL;
  size_t count = dml_cas_publication_pack_count(owner->value);
  dml_python_repo_leave(owner->repository);
  return PyLong_FromSize_t(count);
}
static PyObject *publication_pack(PyObject *self, PyObject *args) {
  PyObject *value, *index;
  if (!PyArg_ParseTuple(args, "OO:cas_publication_pack", &value, &index)) return NULL;
  if (!PyLong_CheckExact(index)) { PyErr_SetString(PyExc_TypeError, "pack index must be an integer"); return NULL; }
  size_t position = PyLong_AsSize_t(index); if (PyErr_Occurred()) return NULL;
  publication_owner *owner = publication_get(value, 0); if (owner == NULL) return NULL;
  if (!dml_python_repo_enter(owner->repository)) return NULL;
  dml_cas_pack_info pack = {0}; dml_buffer path = {0}; dml_service_error error = {0};
  dml_service_code code = dml_cas_publication_pack(owner->value, position, &pack, &path, &error);
  dml_python_repo_leave(owner->repository);
  PyObject *info = code ? NULL : dml_python_pack_info(&pack);
  PyObject *out = info ? Py_BuildValue("(Oy#)", info, path.data, (Py_ssize_t)path.len) : NULL;
  Py_XDECREF(info); dml_buffer_free(&path);
  return code ? dml_python_raise_service(self, code, &error) : out;
}
static dml_service_code available_callback(void *context,
    const dml_cas_pack_info *packs, size_t count, bool *available, dml_service_error *error) {
  cas_callbacks *callbacks = context;
  PyObject *items = PyTuple_New((Py_ssize_t)count);
  if (items == NULL) return callback_error(error);
  for (size_t i = 0; i < count; ++i) {
    PyObject *row = dml_python_pack_info(packs + i);
    if (row == NULL) { Py_DECREF(items); return callback_error(error); }
    PyTuple_SET_ITEM(items, (Py_ssize_t)i, row);
  }
  PyObject *out = PyObject_CallOneArg(callbacks->available, items);
  Py_DECREF(items);
  if (out == NULL) return callback_error(error);
  if (!PyTuple_CheckExact(out) || PyTuple_GET_SIZE(out) != (Py_ssize_t)count) {
    Py_DECREF(out); PyErr_SetString(PyExc_TypeError, "CAS availability must return exactly one bool per row"); return callback_error(error);
  }
  for (size_t i = 0; i < count; ++i) {
    PyObject *flag = PyTuple_GET_ITEM(out, (Py_ssize_t)i);
    if (!PyBool_Check(flag)) {
      Py_DECREF(out); PyErr_SetString(PyExc_TypeError, "CAS availability entries must be bool"); return callback_error(error);
    }
    available[i] = flag == Py_True;
  }
  Py_DECREF(out); return DML_SERVICE_OK;
}
static dml_service_code attempt_callback(void *context, dml_service_error *error) {
  cas_callbacks *callbacks = context;
  PyObject *out = PyObject_CallNoArgs(callbacks->attempt);
  if (out == NULL) return callback_error(error);
  int valid = out == Py_None; Py_DECREF(out);
  if (!valid) { PyErr_SetString(PyExc_TypeError, "CAS attempt callback must return None"); return callback_error(error); }
  return DML_SERVICE_OK;
}
static dml_service_code put_callback(void *context, const dml_cas_pack_info *pack,
    const char *path, bool *created, dml_service_error *error) {
  cas_callbacks *callbacks = context;
  PyObject *info = dml_python_pack_info(pack), *filename = PyUnicode_DecodeFSDefault(path);
  PyObject *out = info == NULL || filename == NULL ? NULL :
      PyObject_CallFunctionObjArgs(callbacks->put, info, filename, NULL);
  Py_XDECREF(info); Py_XDECREF(filename);
  if (out == NULL) return callback_error(error);
  if (!PyBool_Check(out)) {
    Py_DECREF(out); PyErr_SetString(PyExc_TypeError, "CAS PUT callback must return bool created"); return callback_error(error);
  }
  *created = out == Py_True; Py_DECREF(out);
  return DML_SERVICE_OK;
}
static dml_service_code metadata_callback(void *context, dml_bytes etag,
    dml_bytes metadata, bool *published, dml_service_error *error) {
  cas_callbacks *callbacks = context;
  PyObject *guard = etag.len ? PyBytes_FromStringAndSize((const char *)etag.data, (Py_ssize_t)etag.len) : Py_NewRef(Py_None);
  PyObject *bytes = PyBytes_FromStringAndSize((const char *)metadata.data, (Py_ssize_t)metadata.len);
  PyObject *out = guard == NULL || bytes == NULL ? NULL : PyObject_CallFunctionObjArgs(callbacks->metadata, guard, bytes, NULL);
  Py_XDECREF(guard); Py_XDECREF(bytes);
  if (out == NULL) return callback_error(error);
  if (!PyBool_Check(out)) {
    Py_DECREF(out); PyErr_SetString(PyExc_TypeError, "CAS metadata callback must return bool"); return callback_error(error);
  }
  *published = out == Py_True; Py_DECREF(out); return DML_SERVICE_OK;
}
static PyObject *publication_stage(PyObject *self, PyObject *args) {
  PyObject *value, *pack_value, *path_value, *available, *attempt, *put, *path = NULL;
  if (!PyArg_ParseTuple(args, "OOOOOO:cas_publication_stage", &value, &pack_value, &path_value, &available, &attempt, &put)) return NULL;
  if (!PyCallable_Check(available) || !PyCallable_Check(attempt) || !PyCallable_Check(put)) {
    PyErr_SetString(PyExc_TypeError, "CAS stage requires availability, attempt and PUT callbacks"); return NULL;
  }
  dml_cas_pack_info pack = {0};
  if (!dml_python_read_pack_info(pack_value, &pack) || !publication_path(path_value, &path)) return NULL;
  publication_owner *owner = publication_get(value, 0);
  if (owner == NULL || !dml_python_repo_enter(owner->repository)) { Py_XDECREF(path); return NULL; }
  cas_callbacks callbacks = {.available = available, .attempt = attempt, .put = put}; dml_service_error error = {0};
  owner->busy = 1;
  dml_service_code code = dml_cas_publication_stage(owner->value, &pack,
      path == NULL ? NULL : PyBytes_AS_STRING(path),
      available_callback, attempt_callback, put_callback, &callbacks, &error);
  owner->busy = 0; dml_python_repo_leave(owner->repository); Py_XDECREF(path);
  if (PyErr_Occurred()) { callback_cleanup(&error); return NULL; }
  if (code != DML_SERVICE_OK) return dml_python_raise_service(self, code, &error);
  Py_RETURN_NONE;
}
static PyObject *publication_publish(PyObject *self, PyObject *args) {
  PyObject *value, *attempt, *metadata, *now;
  if (!PyArg_ParseTuple(args, "OOOO:cas_publication_publish", &value, &attempt, &metadata, &now)) return NULL;
  if (!PyCallable_Check(attempt) || !PyCallable_Check(metadata) || !PyLong_CheckExact(now)) {
    PyErr_SetString(PyExc_TypeError, "CAS publication requires attempt, metadata callbacks and integer time"); return NULL;
  }
  uint64_t timestamp = PyLong_AsUnsignedLongLong(now); if (PyErr_Occurred()) return NULL;
  publication_owner *owner = publication_get(value, 0); if (owner == NULL) return NULL;
  if (!dml_python_repo_enter(owner->repository)) return NULL;
  cas_callbacks callbacks = {.attempt = attempt, .metadata = metadata};
  dml_service_error error = {0}; owner->busy = 1;
  dml_service_code code = dml_cas_publication_publish(owner->value,
      attempt_callback, metadata_callback, &callbacks, timestamp, &error);
  owner->busy = 0; dml_python_repo_leave(owner->repository);
  if (PyErr_Occurred()) { callback_cleanup(&error); return NULL; }
  if (code != DML_SERVICE_OK) return dml_python_raise_service(self, code, &error);
  Py_RETURN_NONE;
}
static PyObject *publication_close(PyObject *self, PyObject *value) {
  (void)self; publication_owner *owner = publication_get(value, 1); if (owner == NULL) return NULL;
  if (!dml_python_repo_enter(owner->repository)) return NULL;
  dml_cas_publication_close(owner->value); owner->value = NULL;
  dml_python_repo_leave(owner->repository);
  dml_python_repo_release(owner->repository); owner->repository = NULL; Py_RETURN_NONE;
}
/* Administration only converts owned native results and transport callbacks. */
static PyObject *admin_buffer(PyObject *self, dml_service_code code,
    dml_buffer *out, dml_service_error *error) {
  PyObject *result = NULL;
  if (code == DML_SERVICE_OK)
    result = PyBytes_FromStringAndSize((const char *)out->data, (Py_ssize_t)out->len);
  dml_buffer_free(out);
  return code == DML_SERVICE_OK ? result : dml_python_raise_service(self, code, error);
}
static PyObject *receipt_inspect_value(PyObject *self, PyObject *args) {
  PyObject *id, *value; dml_bytes name = {0}, receipt = {0};
  if (!PyArg_ParseTuple(args, "OO:cas_receipt_inspect_value", &id, &value) ||
      !dml_python_read_bytes(id, &name) || !dml_python_read_bytes(value, &receipt)) return NULL;
  dml_buffer out = {0}; dml_service_error error = {0};
  dml_service_code code = dml_cas_receipt_inspect_value(name, receipt, &out, &error);
  return admin_buffer(self, code, &out, &error);
}
static PyObject *receipt_read(PyObject *self, PyObject *args, int lookup) {
  PyObject *value, *operand; dml_bytes bytes = {0};
  if (!PyArg_ParseTuple(args, "OO", &value, &operand) || !dml_python_read_bytes(operand, &bytes)) return NULL;
  cas_owner *owner = owner_open(value); if (owner == NULL) return NULL;
  dml_buffer out = {0}; dml_service_error error = {0};
  dml_service_code code = lookup ? dml_cas_receipt_lookup(owner->value, bytes, &out, &error) :
      dml_cas_receipt_inspect(owner->value, bytes, &out, &error);
  return admin_buffer(self, code, &out, &error);
}
static PyObject *receipt_lookup_validate(PyObject *self, PyObject *args) {
  PyObject *intent, *target; dml_bytes a = {0}, b = {0};
  if (!PyArg_ParseTuple(args, "OO:cas_receipt_lookup_validate", &intent, &target) ||
      !dml_python_read_bytes(intent, &a) || !dml_python_read_bytes(target, &b)) return NULL;
  dml_service_error error = {0};
  dml_service_code code = dml_cas_receipt_lookup_validate(a, b, &error);
  if (code != DML_SERVICE_OK) return dml_python_raise_service(self, code, &error);
  Py_RETURN_NONE;
}
static PyObject *receipt_inspect(PyObject *self, PyObject *args) { return receipt_read(self, args, 0); }
static PyObject *receipt_lookup(PyObject *self, PyObject *args) { return receipt_read(self, args, 1); }
static PyObject *receipt_list(PyObject *self, PyObject *value) {
  cas_owner *owner = owner_open(value); if (owner == NULL) return NULL;
  dml_buffer out = {0}; dml_service_error error = {0};
  dml_service_code code = dml_cas_receipt_list(owner->value, &out, &error);
  return admin_buffer(self, code, &out, &error);
}
#define ADMIN_CAPSULE DML_PYTHON_MODULE_NAME ".cas_admin"
typedef struct { dml_cas_admin *value; unsigned long thread; int busy; } admin_owner;
static admin_owner *admin_get(PyObject *value, int closed) {
  if (!PyCapsule_IsValid(value, ADMIN_CAPSULE)) {
    PyErr_SetString(PyExc_TypeError, "expected CAS administration handle"); return NULL;
  }
  admin_owner *owner = PyCapsule_GetPointer(value, ADMIN_CAPSULE);
  if (owner->thread != PyThread_get_thread_ident()) {
    PyErr_SetString(PyExc_RuntimeError, "CAS administration used from another thread"); return NULL;
  }
  if (owner->busy || (!closed && owner->value == NULL)) {
    PyErr_SetString(PyExc_RuntimeError, owner->busy ? "CAS administration is busy" : "CAS administration is closed"); return NULL;
  }
  return owner;
}
static void admin_destroy(PyObject *value) {
  admin_owner *owner = PyCapsule_GetPointer(value, ADMIN_CAPSULE);
  if (owner != NULL) { dml_cas_admin_close(owner->value); PyMem_Free(owner); }
  else PyErr_Clear();
}
static int admin_operands(PyObject *args, PyObject **source, dml_cas_admin_request *request) {
  PyObject *kind, *name, *token, *ref_kind, *expected, *number, *enabled;
  if (!PyArg_ParseTuple(args, "OOOOOOOO", source, &kind, &name,
      &token, &ref_kind, &expected, &number, &enabled)) return 0;
  if (!PyLong_CheckExact(kind) || !PyLong_CheckExact(ref_kind) ||
      !PyLong_CheckExact(number) || !PyBool_Check(enabled)) {
    PyErr_SetString(PyExc_TypeError, "CAS administration requires integer kind, ref kind, value and boolean enabled"); return 0;
  }
  long k = PyLong_AsLong(kind); if (PyErr_Occurred()) return 0;
  long r = PyLong_AsLong(ref_kind); if (PyErr_Occurred()) return 0;
  if (k < 0 || k > DML_CAS_ADMIN_DELETE_REF || r < 0 || r > DML_REF_TAG) {
    PyErr_SetString(PyExc_ValueError, "invalid CAS administration kind"); return 0;
  }
  if (k == DML_CAS_ADMIN_DELETE_REF && expected == Py_None) {
    PyErr_SetString(PyExc_TypeError, "CAS ref deletion requires an explicit expected ID"); return 0;
  }
  request->kind = (dml_cas_admin_kind)k; request->ref_kind = (dml_ref_kind)r;
  request->enabled = enabled == Py_True;
  request->value = PyLong_AsUnsignedLongLong(number); if (PyErr_Occurred()) return 0;
  if ((name != Py_None && !dml_python_read_bytes(name, &request->name)) ||
      (token != Py_None && !dml_python_read_bytes(token, &request->token)) ||
      (expected != Py_None && !dml_python_read_id(expected, &request->expected))) return 0;
  return 1;
}
static PyObject *admin_validate(PyObject *self, PyObject *args) {
  PyObject *target; dml_cas_admin_request request = {0}; dml_bytes bytes = {0};
  if (!admin_operands(args, &target, &request) || !dml_python_read_bytes(target, &bytes)) return NULL;
  dml_service_error error = {0};
  dml_service_code code = dml_cas_admin_request_validate(&request, bytes, &error);
  if (code != DML_SERVICE_OK) return dml_python_raise_service(self, code, &error);
  Py_RETURN_NONE;
}
static PyObject *admin_open(PyObject *self, PyObject *args) {
  PyObject *snapshot; dml_cas_admin_request request = {0};
  if (!admin_operands(args, &snapshot, &request)) return NULL;
  cas_owner *source = owner_open(snapshot); if (source == NULL) return NULL;
  admin_owner *owner = PyMem_Calloc(1, sizeof(*owner)); if (owner == NULL) return PyErr_NoMemory();
  owner->thread = PyThread_get_thread_ident(); dml_service_error error = {0};
  dml_service_code code = dml_cas_admin_open(source->value, &request, &owner->value, &error);
  if (code != DML_SERVICE_OK) { PyMem_Free(owner); return dml_python_raise_service(self, code, &error); }
  PyObject *out = PyCapsule_New(owner, ADMIN_CAPSULE, admin_destroy);
  if (out == NULL) { dml_cas_admin_close(owner->value); PyMem_Free(owner); }
  return out;
}
static PyObject *admin_info(PyObject *self, PyObject *value) {
  admin_owner *owner = admin_get(value, 0); if (owner == NULL) return NULL;
  dml_cas_admin_info info = {0}; dml_service_error error = {0};
  dml_service_code code = dml_cas_admin_inspect(owner->value, &info, &error);
  if (code != DML_SERVICE_OK) return dml_python_raise_service(self, code, &error);
  return Py_BuildValue("{s:O,s:O,s:O,s:O,s:O,s:O,s:K}",
      "changed", info.changed ? Py_True : Py_False, "attempted", info.attempted ? Py_True : Py_False,
      "published", info.published ? Py_True : Py_False, "unknown", info.unknown ? Py_True : Py_False,
      "terminal", info.terminal ? Py_True : Py_False, "closed", info.closed ? Py_True : Py_False,
      "removed", (unsigned long long)info.removed);
}
static PyObject *admin_apply(PyObject *self, PyObject *args) {
  PyObject *value, *attempt, *metadata;
  if (!PyArg_ParseTuple(args, "OOO:cas_admin_apply", &value, &attempt, &metadata)) return NULL;
  if (!PyCallable_Check(attempt) || !PyCallable_Check(metadata)) {
    PyErr_SetString(PyExc_TypeError, "CAS administration requires attempt and metadata callbacks"); return NULL;
  }
  admin_owner *owner = admin_get(value, 0); if (owner == NULL) return NULL;
  cas_callbacks callbacks = {.attempt = attempt, .metadata = metadata};
  dml_service_error error = {0}; owner->busy = 1;
  dml_service_code code = dml_cas_admin_apply(owner->value, attempt_callback, metadata_callback, &callbacks, &error);
  owner->busy = 0;
  if (PyErr_Occurred()) { callback_cleanup(&error); return NULL; }
  if (code != DML_SERVICE_OK) return dml_python_raise_service(self, code, &error);
  Py_RETURN_NONE;
}
static PyObject *admin_finish(PyObject *self, PyObject *args) {
  PyObject *value, *clean;
  if (!PyArg_ParseTuple(args, "OO:cas_admin_finish", &value, &clean)) return NULL;
  if (!PyBool_Check(clean)) { PyErr_SetString(PyExc_TypeError, "CAS clean close must be bool"); return NULL; }
  admin_owner *owner = admin_get(value, 0); if (owner == NULL) return NULL;
  dml_service_error error = {0};
  dml_service_code code = dml_cas_admin_finish(owner->value, clean == Py_True, &error);
  if (code != DML_SERVICE_OK) return dml_python_raise_service(self, code, &error);
  Py_RETURN_NONE;
}
static PyObject *admin_recheck(PyObject *self, PyObject *args) {
  PyObject *value, *snapshot;
  if (!PyArg_ParseTuple(args, "OO:cas_admin_recheck", &value, &snapshot)) return NULL;
  admin_owner *owner = admin_get(value, 0); if (owner == NULL) return NULL;
  cas_owner *latest = owner_open(snapshot); if (latest == NULL) return NULL;
  dml_service_error error = {0};
  dml_service_code code = dml_cas_admin_recheck(owner->value, latest->value, &error);
  if (code != DML_SERVICE_OK) return dml_python_raise_service(self, code, &error);
  Py_RETURN_NONE;
}
static PyObject *admin_close(PyObject *self, PyObject *value) {
  (void)self; admin_owner *owner = admin_get(value, 1); if (owner == NULL) return NULL;
  dml_cas_admin_close(owner->value); owner->value = NULL; Py_RETURN_NONE;
}
#define GC_CAPSULE DML_PYTHON_MODULE_NAME ".cas_gc"
typedef struct { dml_cas_gc *value; unsigned long thread; int busy; } gc_owner;
static gc_owner *gc_get(PyObject *value, int closed) {
  if (!PyCapsule_IsValid(value, GC_CAPSULE)) {
    PyErr_SetString(PyExc_TypeError, "expected CAS GC handle"); return NULL;
  }
  gc_owner *owner = PyCapsule_GetPointer(value, GC_CAPSULE);
  if (owner->thread != PyThread_get_thread_ident()) {
    PyErr_SetString(PyExc_RuntimeError, "CAS GC used from another thread"); return NULL;
  }
  if (owner->busy || (!closed && owner->value == NULL)) {
    PyErr_SetString(PyExc_RuntimeError, owner->busy ? "CAS GC is busy" : "CAS GC is closed"); return NULL;
  }
  return owner;
}
static void gc_destroy(PyObject *value) {
  gc_owner *owner = PyCapsule_GetPointer(value, GC_CAPSULE);
  if (owner != NULL) { dml_cas_gc_close(owner->value); PyMem_Free(owner); }
  else PyErr_Clear();
}
static int gc_copy_bytes(PyObject *value, dml_buffer *out, size_t maximum) {
  dml_bytes bytes = {0};
  if (!dml_python_read_bytes(value, &bytes)) return 0;
  if (bytes.len > maximum) {
    PyErr_SetString(PyExc_ValueError, "CAS GC callback bytes exceed bound"); return 0;
  }
  if (bytes.len != 0) {
    out->data = malloc(bytes.len);
    if (out->data == NULL) { PyErr_NoMemory(); return 0; }
    memcpy(out->data, bytes.data, bytes.len); out->len = bytes.len;
  }
  return 1;
}
static dml_service_code gc_list_callback(void *context, dml_bytes continuation,
    size_t limit, dml_buffer *page, dml_service_error *error) {
  cas_callbacks *callbacks = context;
  PyObject *cursor = continuation.len ? PyUnicode_DecodeASCII((const char *)continuation.data,
      (Py_ssize_t)continuation.len, "strict") : Py_NewRef(Py_None);
  if (cursor == NULL) return callback_error(error);
  PyObject *out = PyObject_CallFunction(callbacks->list, "On", cursor, (Py_ssize_t)limit);
  Py_DECREF(cursor);
  if (out == NULL) return callback_error(error);
  int valid = gc_copy_bytes(out, page, DML_CAS_GC_PAGE_MAX_SIZE); Py_DECREF(out);
  return valid ? DML_SERVICE_OK : callback_error(error);
}
static dml_service_code gc_read_callback(void *context, dml_buffer *metadata,
    dml_buffer *etag, dml_service_error *error) {
  cas_callbacks *callbacks = context;
  PyObject *out = PyObject_CallNoArgs(callbacks->read);
  if (out == NULL) return callback_error(error);
  if (!PyTuple_CheckExact(out) || PyTuple_GET_SIZE(out) != 2) {
    Py_DECREF(out); PyErr_SetString(PyExc_TypeError, "CAS GC metadata callback requires (metadata, etag)");
    return callback_error(error);
  }
  PyObject *data = PyTuple_GET_ITEM(out, 0), *guard = PyTuple_GET_ITEM(out, 1);
  int valid = (data == Py_None || gc_copy_bytes(data, metadata, DML_CAS_METADATA_MAX_SIZE)) &&
      (guard == Py_None || gc_copy_bytes(guard, etag, DML_CAS_ETAG_MAX_SIZE));
  Py_DECREF(out);
  if (!valid) { dml_buffer_free(metadata); dml_buffer_free(etag); return callback_error(error); }
  return DML_SERVICE_OK;
}
static dml_service_code gc_delete_callback(void *context, dml_bytes key,
    dml_service_error *error) {
  cas_callbacks *callbacks = context;
  PyObject *text = PyUnicode_DecodeASCII((const char *)key.data, (Py_ssize_t)key.len, "strict");
  if (text == NULL) return callback_error(error);
  PyObject *out = PyObject_CallOneArg(callbacks->remove, text); Py_DECREF(text);
  if (out == NULL) return callback_error(error);
  int valid = out == Py_None; Py_DECREF(out);
  if (!valid) { PyErr_SetString(PyExc_TypeError, "CAS GC delete callback must return None"); return callback_error(error); }
  return DML_SERVICE_OK;
}
static PyObject *gc_validate(PyObject *self, PyObject *args) {
  PyObject *expected, *quiescent; dml_bytes token = {0};
  if (!PyArg_ParseTuple(args, "OO:cas_gc_validate", &expected, &quiescent) ||
      !dml_python_read_bytes(expected, &token)) return NULL;
  if (!PyBool_Check(quiescent)) { PyErr_SetString(PyExc_TypeError, "CAS GC quiescence must be bool"); return NULL; }
  dml_service_error error = {0};
  dml_service_code code = dml_cas_gc_request_validate(token, quiescent == Py_True, &error);
  if (code != DML_SERVICE_OK) return dml_python_raise_service(self, code, &error);
  Py_RETURN_NONE;
}
static PyObject *gc_open(PyObject *self, PyObject *args) {
  PyObject *snapshot, *deep, *parent, *map, *path = NULL;
  if (!PyArg_ParseTuple(args, "OOOO:cas_gc_open", &snapshot, &deep, &parent, &map)) return NULL;
  if (!PyBool_Check(deep) || !PyLong_CheckExact(map)) { PyErr_SetString(PyExc_TypeError, "CAS GC requires bool depth and integer map size"); return NULL; }
  size_t map_size = PyLong_AsSize_t(map); if (PyErr_Occurred()) return NULL;
  if (!publication_path(parent, &path)) return NULL;
  cas_owner *source = owner_open(snapshot);
  if (source == NULL) { Py_XDECREF(path); return NULL; }
  gc_owner *owner = PyMem_Calloc(1, sizeof(*owner));
  if (owner == NULL) { Py_XDECREF(path); return PyErr_NoMemory(); }
  owner->thread = PyThread_get_thread_ident(); dml_service_error error = {0};
  dml_service_code code = dml_cas_gc_open(source->value, deep == Py_True,
      path == NULL ? NULL : PyBytes_AS_STRING(path), map_size, &owner->value, &error);
  Py_XDECREF(path);
  if (code != DML_SERVICE_OK) { PyMem_Free(owner); return dml_python_raise_service(self, code, &error); }
  PyObject *out = PyCapsule_New(owner, GC_CAPSULE, gc_destroy);
  if (out == NULL) { dml_cas_gc_close(owner->value); PyMem_Free(owner); }
  return out;
}
static PyObject *gc_inspect(PyObject *self, PyObject *args) {
  PyObject *value, *list, *fetch, *available, *read;
  if (!PyArg_ParseTuple(args, "OOOOO:cas_gc_inspect", &value, &list, &fetch, &available, &read)) return NULL;
  if (!PyCallable_Check(list) || !PyCallable_Check(fetch) || !PyCallable_Check(available) || !PyCallable_Check(read)) {
    PyErr_SetString(PyExc_TypeError, "CAS GC requires list, fetch and metadata callbacks"); return NULL;
  }
  gc_owner *owner = gc_get(value, 0); if (owner == NULL) return NULL;
  cas_callbacks callbacks = {.fetch = fetch, .available = available, .list = list, .read = read};
  dml_buffer out = {0}; dml_service_error error = {0}; owner->busy = 1;
  dml_service_code code = dml_cas_gc_inspect(owner->value, gc_list_callback,
      fetch_callback, available_callback, gc_read_callback, &callbacks, &out, &error);
  owner->busy = 0;
  if (PyErr_Occurred()) { dml_buffer_free(&out); callback_cleanup(&error); return NULL; }
  return admin_buffer(self, code, &out, &error);
}
static PyObject *gc_collect(PyObject *self, PyObject *args) {
  PyObject *value, *expected, *quiescent, *now, *list, *fetch, *available, *read, *attempt, *metadata, *remove;
  if (!PyArg_ParseTuple(args, "OOOOOOOOOOO:cas_gc_collect", &value, &expected, &quiescent,
      &now, &list, &fetch, &available, &read, &attempt, &metadata, &remove)) return NULL;
  if (!PyBool_Check(quiescent) || !PyLong_CheckExact(now) || !PyCallable_Check(list) ||
      !PyCallable_Check(fetch) || !PyCallable_Check(available) || !PyCallable_Check(read) || !PyCallable_Check(attempt) ||
      !PyCallable_Check(metadata) || !PyCallable_Check(remove)) {
    PyErr_SetString(PyExc_TypeError, "CAS GC requires boolean quiescence, integer time and callable IO"); return NULL;
  }
  dml_bytes token = {0}; if (!dml_python_read_bytes(expected, &token)) return NULL;
  uint64_t timestamp = PyLong_AsUnsignedLongLong(now); if (PyErr_Occurred()) return NULL;
  gc_owner *owner = gc_get(value, 0); if (owner == NULL) return NULL;
  cas_callbacks callbacks = {.fetch = fetch, .available = available, .list = list, .read = read,
      .attempt = attempt, .metadata = metadata, .remove = remove};
  dml_buffer out = {0}; dml_service_error error = {0}; owner->busy = 1;
  dml_service_code code = dml_cas_gc_collect(owner->value, token, quiescent == Py_True,
      timestamp, gc_list_callback, fetch_callback, available_callback, gc_read_callback, attempt_callback,
      metadata_callback, gc_delete_callback, &callbacks, &out, &error);
  owner->busy = 0;
  if (PyErr_Occurred()) { dml_buffer_free(&out); callback_cleanup(&error); return NULL; }
  return admin_buffer(self, code, &out, &error);
}
static PyObject *gc_info(PyObject *self, PyObject *value) {
  gc_owner *owner = gc_get(value, 0); if (owner == NULL) return NULL;
  dml_cas_gc_info info = {0}; dml_service_error error = {0};
  dml_service_code code = dml_cas_gc_get_info(owner->value, &info, &error);
  if (code != DML_SERVICE_OK) return dml_python_raise_service(self, code, &error);
  return Py_BuildValue("{s:K,s:K,s:O,s:O,s:O,s:O}",
      "removed", (unsigned long long)info.removed, "removed_bytes", (unsigned long long)info.removed_bytes,
      "attempted", info.attempted ? Py_True : Py_False, "unknown", info.unknown ? Py_True : Py_False,
      "terminal", info.terminal ? Py_True : Py_False, "closed", info.closed ? Py_True : Py_False);
}
static PyObject *gc_report(PyObject *self, PyObject *value) {
  gc_owner *owner = gc_get(value, 0); if (owner == NULL) return NULL;
  dml_buffer out = {0}; dml_service_error error = {0};
  dml_service_code code = dml_cas_gc_report(owner->value, &out, &error);
  return admin_buffer(self, code, &out, &error);
}
static PyObject *gc_removed_key(PyObject *self, PyObject *args) {
  PyObject *value, *index;
  if (!PyArg_ParseTuple(args, "OO:cas_gc_removed_key", &value, &index)) return NULL;
  if (!PyLong_CheckExact(index)) { PyErr_SetString(PyExc_TypeError, "CAS GC removed index must be integer"); return NULL; }
  uint64_t position = PyLong_AsUnsignedLongLong(index); if (PyErr_Occurred()) return NULL;
  gc_owner *owner = gc_get(value, 0); if (owner == NULL) return NULL;
  dml_buffer out = {0}; dml_service_error error = {0};
  dml_service_code code = dml_cas_gc_removed_key(owner->value, position, &out, &error);
  return admin_buffer(self, code, &out, &error);
}
static PyObject *gc_finish(PyObject *self, PyObject *args) {
  PyObject *value, *clean;
  if (!PyArg_ParseTuple(args, "OO:cas_gc_finish", &value, &clean)) return NULL;
  if (!PyBool_Check(clean)) { PyErr_SetString(PyExc_TypeError, "CAS GC clean close must be bool"); return NULL; }
  gc_owner *owner = gc_get(value, 0); if (owner == NULL) return NULL;
  dml_service_error error = {0};
  dml_service_code code = dml_cas_gc_finish(owner->value, clean == Py_True, &error);
  if (code != DML_SERVICE_OK) return dml_python_raise_service(self, code, &error);
  Py_RETURN_NONE;
}
static PyObject *gc_close(PyObject *self, PyObject *value) {
  (void)self; gc_owner *owner = gc_get(value, 1); if (owner == NULL) return NULL;
  dml_cas_gc_close(owner->value); owner->value = NULL; Py_RETURN_NONE;
}
#define REPACK_CAPSULE DML_PYTHON_MODULE_NAME ".cas_repack"
typedef struct { dml_cas_repack *value; unsigned long thread; int busy; } repack_owner;
static repack_owner *repack_get(PyObject *value, int closed) {
  if (!PyCapsule_IsValid(value, REPACK_CAPSULE)) {
    PyErr_SetString(PyExc_TypeError, "expected CAS repack handle"); return NULL;
  }
  repack_owner *owner = PyCapsule_GetPointer(value, REPACK_CAPSULE);
  if (owner->thread != PyThread_get_thread_ident()) {
    PyErr_SetString(PyExc_RuntimeError, "CAS repack used from another thread"); return NULL;
  }
  if (owner->busy || (!closed && owner->value == NULL)) {
    PyErr_SetString(PyExc_RuntimeError, owner->busy ? "CAS repack is busy" : "CAS repack is closed"); return NULL;
  }
  return owner;
}
static void repack_destroy(PyObject *value) {
  repack_owner *owner = PyCapsule_GetPointer(value, REPACK_CAPSULE);
  if (owner != NULL) { dml_cas_repack_close(owner->value); PyMem_Free(owner); }
  else PyErr_Clear();
}
static PyObject *repack_open(PyObject *self, PyObject *args) {
  PyObject *snapshot, *cache, *parent, *map, *cache_path = NULL, *path = NULL;
  if (!PyArg_ParseTuple(args, "OOOO:cas_repack_open", &snapshot, &cache, &parent, &map)) return NULL;
  if (!PyLong_CheckExact(map)) { PyErr_SetString(PyExc_TypeError, "CAS repack map size must be integer"); return NULL; }
  size_t map_size = PyLong_AsSize_t(map); if (PyErr_Occurred()) return NULL;
  if (!publication_path(cache, &cache_path) || !publication_path(parent, &path)) {
    Py_XDECREF(cache_path); Py_XDECREF(path); return NULL;
  }
  cas_owner *source = owner_open(snapshot);
  if (source == NULL) { Py_XDECREF(cache_path); Py_XDECREF(path); return NULL; }
  repack_owner *owner = PyMem_Calloc(1, sizeof(*owner));
  if (owner == NULL) { Py_XDECREF(cache_path); Py_XDECREF(path); return PyErr_NoMemory(); }
  owner->thread = PyThread_get_thread_ident(); dml_service_error error = {0};
  source->busy = 1;
  dml_service_code code = dml_cas_repack_open(source->value,
      cache_path ? PyBytes_AS_STRING(cache_path) : NULL,
      path ? PyBytes_AS_STRING(path) : NULL, map_size, &owner->value, &error);
  source->busy = 0; Py_XDECREF(cache_path); Py_XDECREF(path);
  if (code != DML_SERVICE_OK) { PyMem_Free(owner); return dml_python_raise_service(self, code, &error); }
  PyObject *out = PyCapsule_New(owner, REPACK_CAPSULE, repack_destroy);
  if (out == NULL) { dml_cas_repack_close(owner->value); PyMem_Free(owner); }
  return out;
}
static PyObject *repack_apply(PyObject *self, PyObject *args) {
  PyObject *value, *fetch, *available, *attempt, *put, *metadata;
  if (!PyArg_ParseTuple(args, "OOOOOO:cas_repack_apply", &value, &fetch, &available, &attempt, &put, &metadata)) return NULL;
  if (!PyCallable_Check(fetch) || !PyCallable_Check(available) || !PyCallable_Check(attempt) ||
      !PyCallable_Check(put) || !PyCallable_Check(metadata)) {
    PyErr_SetString(PyExc_TypeError, "CAS repack requires fetch, availability, attempt, PUT and metadata callbacks"); return NULL;
  }
  repack_owner *owner = repack_get(value, 0); if (owner == NULL) return NULL;
  cas_callbacks callbacks = {.fetch = fetch, .available = available, .attempt = attempt, .put = put, .metadata = metadata};
  dml_service_error error = {0}; owner->busy = 1;
  dml_service_code code = dml_cas_repack_apply(owner->value, fetch_callback, available_callback,
      attempt_callback, put_callback, metadata_callback, &callbacks, &error);
  owner->busy = 0;
  if (PyErr_Occurred()) { callback_cleanup(&error); return NULL; }
  if (code != DML_SERVICE_OK) return dml_python_raise_service(self, code, &error);
  Py_RETURN_NONE;
}
static PyObject *repack_info(PyObject *self, PyObject *value) {
  repack_owner *owner = repack_get(value, 0); if (owner == NULL) return NULL;
  dml_cas_repack_info info = {0}; dml_service_error error = {0};
  dml_service_code code = dml_cas_repack_inspect(owner->value, &info, &error);
  if (code != DML_SERVICE_OK) return dml_python_raise_service(self, code, &error);
  return Py_BuildValue("{s:K,s:K,s:K,s:O,s:O,s:O,s:O,s:O}",
      "kept_packs", (unsigned long long)info.kept_packs,
      "replaced_packs", (unsigned long long)info.replaced_packs,
      "new_packs", (unsigned long long)info.new_packs,
      "attempted", info.attempted ? Py_True : Py_False, "published", info.published ? Py_True : Py_False,
      "unknown", info.unknown ? Py_True : Py_False, "terminal", info.terminal ? Py_True : Py_False,
      "closed", info.closed ? Py_True : Py_False);
}
static PyObject *repack_finish(PyObject *self, PyObject *args) {
  PyObject *value, *clean;
  if (!PyArg_ParseTuple(args, "OO:cas_repack_finish", &value, &clean)) return NULL;
  if (!PyBool_Check(clean)) { PyErr_SetString(PyExc_TypeError, "CAS repack clean close must be bool"); return NULL; }
  repack_owner *owner = repack_get(value, 0); if (owner == NULL) return NULL;
  dml_service_error error = {0};
  dml_service_code code = dml_cas_repack_finish(owner->value, clean == Py_True, &error);
  if (code != DML_SERVICE_OK) return dml_python_raise_service(self, code, &error);
  Py_RETURN_NONE;
}
static PyObject *repack_close(PyObject *self, PyObject *value) {
  (void)self; repack_owner *owner = repack_get(value, 1); if (owner == NULL) return NULL;
  dml_cas_repack_close(owner->value); owner->value = NULL; Py_RETURN_NONE;
}
static PyObject *source_validate(PyObject *self, PyObject *args, PyObject *kwargs) {
  static char *keys[] = {"txn", "roots", "scratch_parent", NULL};
  PyObject *owner, *roots, *parent = Py_None, *path = NULL;
  if (!PyArg_ParseTupleAndKeywords(args, kwargs, "OO|O:cas_source_validate", keys,
      &owner, &roots, &parent)) return NULL;
  if (!PyTuple_CheckExact(roots)) { PyErr_SetString(PyExc_TypeError, "CAS roots must be a tuple"); return NULL; }
  Py_ssize_t count = PyTuple_GET_SIZE(roots);
  if (count > 256) { PyErr_SetString(PyExc_ValueError, "CAS root count exceeds 256"); return NULL; }
  dml_object_id ids[256];
  for (Py_ssize_t i = 0; i < count; ++i)
    if (!dml_python_read_id(PyTuple_GET_ITEM(roots, i), ids+i)) return NULL;
  if (!publication_path(parent, &path)) return NULL;
  dml_txn *txn = NULL;
  if (!dml_python_get_txn(owner, &txn)) { Py_XDECREF(path); return NULL; }
  dml_service_error error = {0};
  dml_service_code code = dml_cas_source_validate(txn, count ? ids : NULL, (size_t)count,
      path ? PyBytes_AS_STRING(path) : NULL, &error);
  Py_XDECREF(path);
  if (code != DML_SERVICE_OK) return dml_python_raise_service(self, code, &error);
  Py_RETURN_NONE;
}
int dml_python_register_cas(PyObject *module) {
  static PyMethodDef methods[] = {
    {"cas_source_validate", _PyCFunction_CAST(source_validate), METH_VARARGS | METH_KEYWORDS, NULL},
    {"cas_snapshot_open", snapshot_open, METH_VARARGS, NULL},
    {"cas_snapshot_info", snapshot_info, METH_O, NULL},
    {"cas_snapshot_validate", snapshot_validate, METH_VARARGS, NULL},
    {"cas_snapshot_close", snapshot_close, METH_O, NULL},
    {"cas_publication_open", publication_open, METH_VARARGS, NULL},
    {"cas_publication_info", publication_info, METH_O, NULL},
    {"cas_publication_prepare", publication_prepare, METH_VARARGS, NULL},
    {"cas_publication_pack_count", publication_pack_count, METH_O, NULL},
    {"cas_publication_pack", publication_pack, METH_VARARGS, NULL},
    {"cas_publication_stage", publication_stage, METH_VARARGS, NULL},
    {"cas_publication_publish", publication_publish, METH_VARARGS, NULL},
    {"cas_publication_close", publication_close, METH_O, NULL},
    {"cas_receipt_inspect_value", receipt_inspect_value, METH_VARARGS, NULL},
    {"cas_receipt_inspect", receipt_inspect, METH_VARARGS, NULL},
    {"cas_receipt_lookup", receipt_lookup, METH_VARARGS, NULL},
    {"cas_receipt_lookup_validate", receipt_lookup_validate, METH_VARARGS, NULL},
    {"cas_receipt_list", receipt_list, METH_O, NULL},
    {"cas_admin_validate", admin_validate, METH_VARARGS, NULL},
    {"cas_admin_open", admin_open, METH_VARARGS, NULL},
    {"cas_admin_info", admin_info, METH_O, NULL},
    {"cas_admin_apply", admin_apply, METH_VARARGS, NULL},
    {"cas_admin_finish", admin_finish, METH_VARARGS, NULL},
    {"cas_admin_recheck", admin_recheck, METH_VARARGS, NULL},
    {"cas_admin_close", admin_close, METH_O, NULL},
    {"cas_gc_validate", gc_validate, METH_VARARGS, NULL},
    {"cas_gc_open", gc_open, METH_VARARGS, NULL},
    {"cas_gc_inspect", gc_inspect, METH_VARARGS, NULL},
    {"cas_gc_collect", gc_collect, METH_VARARGS, NULL},
    {"cas_gc_info", gc_info, METH_O, NULL},
    {"cas_gc_report", gc_report, METH_O, NULL},
    {"cas_gc_removed_key", gc_removed_key, METH_VARARGS, NULL},
    {"cas_gc_finish", gc_finish, METH_VARARGS, NULL},
    {"cas_gc_close", gc_close, METH_O, NULL},
    {"cas_repack_open", repack_open, METH_VARARGS, NULL},
    {"cas_repack_apply", repack_apply, METH_VARARGS, NULL},
    {"cas_repack_finish", repack_finish, METH_VARARGS, NULL},
    {"cas_repack_info", repack_info, METH_O, NULL},
    {"cas_repack_close", repack_close, METH_O, NULL},
    {NULL, NULL, 0, NULL}
  };
  return PyModule_AddFunctions(module, methods) < 0 ||
      PyModule_AddIntConstant(module, "CAS_METADATA_MAX_SIZE", DML_CAS_METADATA_MAX_SIZE) < 0 ? -1 : 0;
}
