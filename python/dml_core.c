#define PY_SSIZE_T_CLEAN
#include <Python.h>

#include <stdint.h>
#include <string.h>

#include "dml/dml.h"
#include "dml/repo.h"
#include "dml/transfer.h"
#include "dml/history.h"
#include "core_internal.h"

#ifdef Py_GIL_DISABLED
#error "DML requires a GIL-enabled CPython build"
#endif

/* The private test build adds observations of C output slots on failure. */
#ifdef DML_PRIVATE_REPLAY
#define MODULE_NAME "_dml_core"
#define MODULE_INIT PyInit__dml_core
#else
#define MODULE_NAME "daggerml.core"
#define MODULE_INIT PyInit_core
#endif
#define REPO_CAPSULE MODULE_NAME ".repo"
#define TXN_CAPSULE MODULE_NAME ".txn"
#define VIEW_CAPSULE MODULE_NAME ".object_view"
#define HISTORY_CAPSULE MODULE_NAME ".history"

typedef struct {
  PyObject *error;
} module_state;

typedef struct {
  dml_repo *repo;
  dml_txn *abandoned;
  uint64_t owner_thread;
  size_t service_borrows;
  bool active;
  bool service_busy;
} repo_handle;

typedef struct {
  dml_txn *txn;
  PyObject *repo;
  uint64_t owner_thread;
  size_t histories;
} txn_handle;

typedef struct {
  dml_history_cursor *cursor;
  PyObject *txn;
  uint64_t owner_thread;
} history_handle;

typedef struct {
  dml_object_view view;
  PyObject *packed;
} object_handle;

static PyObject *raise_status(PyObject *module, dml_status status, const dml_error *error) {
  module_state *state = PyModule_GetState(module);
  PyObject *args = Py_BuildValue("(sis)", dml_status_name(status), error->native_code, error->detail);
  if (args != NULL) {
    PyErr_SetObject(state->error, args);
    Py_DECREF(args);
  }
  return NULL;
}

static uint64_t thread_id(void) {
  return PyThreadState_GetID(PyThreadState_Get());
}

static bool on_owner_thread(uint64_t owner_thread) {
  if (thread_id() == owner_thread) return true;
  PyErr_SetString(PyExc_RuntimeError, "DML handle must be used on its creating thread");
  return false;
}

static void *get_handle(PyObject *owner, const char *name) {
  if (!PyCapsule_IsValid(owner, name)) {
    PyErr_Format(PyExc_TypeError, "expected a %s handle", name);
    return NULL;
  }
  return PyCapsule_GetPointer(owner, name);
}

static repo_handle *get_repo(PyObject *owner) {
  repo_handle *handle = get_handle(owner, REPO_CAPSULE);
  if (handle == NULL || !on_owner_thread(handle->owner_thread)) return NULL;
  if (handle->service_busy) {
    PyErr_SetString(PyExc_RuntimeError, "DML repository is busy in a native service");
    return NULL;
  }
  return handle;
}

int dml_python_repo_acquire(PyObject *owner, dml_repo **out) {
  repo_handle *handle = get_repo(owner);
  if (handle == NULL) return 0;
  if (handle->repo == NULL || handle->active || handle->abandoned != NULL) {
    PyErr_SetString(PyExc_RuntimeError, "native service requires an open repository without a transaction");
    return 0;
  }
  if (handle->service_borrows == SIZE_MAX) {
    PyErr_SetString(PyExc_OverflowError, "repository service borrow count overflow");
    return 0;
  }
  ++handle->service_borrows;
  Py_INCREF(owner);
  *out = handle->repo;
  return 1;
}

void dml_python_repo_release(PyObject *owner) {
  if (owner == NULL) return;
  repo_handle *handle = PyCapsule_GetPointer(owner, REPO_CAPSULE);
  --handle->service_borrows;
  Py_DECREF(owner);
}

int dml_python_repo_enter(PyObject *owner) {
  if (owner == NULL) return 1;
  repo_handle *handle = get_repo(owner);
  if (handle == NULL) return 0;
  if (handle->repo == NULL || handle->active || handle->abandoned != NULL) {
    PyErr_SetString(PyExc_RuntimeError, "native service cannot enter a repository with an active transaction");
    return 0;
  }
  handle->service_busy = true;
  return 1;
}

void dml_python_repo_leave(PyObject *owner) {
  if (owner == NULL) return;
  repo_handle *handle = PyCapsule_GetPointer(owner, REPO_CAPSULE);
  handle->service_busy = false;
}

static txn_handle *get_txn(PyObject *owner) {
  txn_handle *handle = get_handle(owner, TXN_CAPSULE);
  return handle != NULL && on_owner_thread(handle->owner_thread) ? handle : NULL;
}

int dml_python_get_txn(PyObject *owner, dml_txn **out) {
  txn_handle *handle = get_txn(owner);
  if (handle == NULL) return 0;
  *out = handle->txn;
  return 1;
}

PyObject *dml_python_txn_repo(PyObject *owner) {
  txn_handle *handle = get_txn(owner);
  if (handle == NULL) return NULL;
  if (handle->txn == NULL || handle->repo == NULL) {
    PyErr_SetString(PyExc_ValueError, "transaction is closed");
    return NULL;
  }
  return handle->repo;
}

static void reap_abandoned(repo_handle *handle) {
  if (handle->abandoned == NULL) return;
  dml_txn_abort(&handle->abandoned);
  handle->active = false;
}

static void destroy_repo(PyObject *capsule) {
  repo_handle *handle = PyCapsule_GetPointer(capsule, REPO_CAPSULE);
  if (handle->abandoned == NULL || handle->owner_thread == thread_id()) {
    reap_abandoned(handle);
    if (handle->repo != NULL) dml_repo_close(&handle->repo, NULL);
  } else {
    /* No owner remains to abort this transaction safely. Leave native state
     * alone rather than ending the LMDB transaction from the wrong thread. */
#if PY_VERSION_HEX >= 0x030c0000
    PyObject *saved = PyErr_GetRaisedException();
#else
    PyObject *type, *value, *traceback;
    PyErr_Fetch(&type, &value, &traceback);
#endif
    PyErr_SetString(PyExc_RuntimeError, "DML repository and live transaction abandoned on foreign thread");
    PyErr_WriteUnraisable(NULL);
#if PY_VERSION_HEX >= 0x030c0000
    PyErr_SetRaisedException(saved);
#else
    PyErr_Restore(type, value, traceback);
#endif
  }
  PyMem_Free(handle);
}

static void detach_txn(txn_handle *handle) {
  repo_handle *repo = PyCapsule_GetPointer(handle->repo, REPO_CAPSULE);
  repo->active = false;
  Py_CLEAR(handle->repo);
}

static void destroy_txn(PyObject *capsule) {
  txn_handle *handle = PyCapsule_GetPointer(capsule, TXN_CAPSULE);
  if (handle->txn != NULL) {
    if (handle->owner_thread == thread_id()) {
      dml_txn_abort(&handle->txn);
      detach_txn(handle);
    } else {
      repo_handle *repo = PyCapsule_GetPointer(handle->repo, REPO_CAPSULE);
      repo->abandoned = handle->txn;
    }
  }
  Py_XDECREF(handle->repo);
  PyMem_Free(handle);
}

static dml_service_code release_history(history_handle *handle, dml_service_error *error) {
  dml_service_code code = dml_history_close(&handle->cursor, error);
  if (handle->txn != NULL) {
    txn_handle *txn = PyCapsule_GetPointer(handle->txn, TXN_CAPSULE);
    --txn->histories;
    Py_CLEAR(handle->txn);
  }
  return code;
}

static void destroy_history(PyObject *capsule) {
  history_handle *handle = PyCapsule_GetPointer(capsule, HISTORY_CAPSULE);
  /* Scratch uses MDB_NOTLS; closing it never touches the caller's snapshot. */
  (void)release_history(handle, NULL);
  PyMem_Free(handle);
}

static void destroy_view(PyObject *capsule) {
  object_handle *handle = PyCapsule_GetPointer(capsule, VIEW_CAPSULE);
  Py_DECREF(handle->packed);
  PyMem_Free(handle);
}

static int read_bytes(PyObject *obj, dml_bytes *out) {
  char *data;
  Py_ssize_t len;
  if (PyBytes_AsStringAndSize(obj, &data, &len) < 0) return 0;
  out->data = (const uint8_t *)data;
  out->len = (size_t)len;
  return 1;
}

static int read_epoch(PyObject *obj, uint64_t *out) {
  if (!PyLong_Check(obj) || PyBool_Check(obj)) {
    PyErr_SetString(PyExc_TypeError, "epoch/duration must be an integer");
    return 0;
  }
  unsigned long long value = PyLong_AsUnsignedLongLong(obj);
  if (PyErr_Occurred()) return 0;
  *out = (uint64_t)value;
  return 1;
}

static int read_force(PyObject *obj) {
  if (PyBool_Check(obj)) return 1;
  PyErr_SetString(PyExc_TypeError, "force must be a bool");
  return 0;
}

static int read_id(PyObject *obj, dml_object_id *id) {
  dml_bytes bytes;
  if (!read_bytes(obj, &bytes)) return 0;
  if (bytes.len != sizeof(id->bytes)) {
    PyErr_SetString(PyExc_ValueError, "object ID must contain 16 bytes");
    return 0;
  }
  memcpy(id->bytes, bytes.data, bytes.len);
  return 1;
}

int dml_python_read_bytes(PyObject *value, dml_bytes *out) {
  return read_bytes(value, out);
}

int dml_python_read_id(PyObject *value, dml_object_id *out) {
  return read_id(value, out);
}

static PyObject *id_bytes(const dml_object_id *id) {
  return PyBytes_FromStringAndSize((const char *)id->bytes, sizeof(id->bytes));
}

static PyObject *take_buffer(dml_buffer *buffer) {
  PyObject *result;
  if ((buffer->data == NULL) != (buffer->len == 0)) {
    PyErr_SetString(PyExc_RuntimeError, "DML returned an inconsistent buffer");
    result = NULL;
  } else if (buffer->len > (size_t)PY_SSIZE_T_MAX) {
    PyErr_SetString(PyExc_OverflowError, "record exceeds Python bytes size");
    result = NULL;
  } else {
    result = PyBytes_FromStringAndSize((const char *)buffer->data, (Py_ssize_t)buffer->len);
  }
  dml_buffer_free(buffer);
  return result;
}

static PyObject *open_repo_path(PyObject *self, PyObject *path, const dml_repo_options *options) {
  PyObject *encoded;
  if (!PyUnicode_FSConverter(path, &encoded)) return NULL;
  repo_handle *handle = PyMem_Calloc(1, sizeof(*handle));
  if (handle == NULL) {
    Py_DECREF(encoded);
    return PyErr_NoMemory();
  }
  handle->owner_thread = thread_id();
  PyObject *capsule = PyCapsule_New(handle, REPO_CAPSULE, destroy_repo);
  if (capsule == NULL) {
    Py_DECREF(encoded);
    PyMem_Free(handle);
    return NULL;
  }
  dml_error error = {0};
  dml_status status = options == NULL
    ? dml_repo_open_readonly(PyBytes_AS_STRING(encoded), &handle->repo, &error)
    : dml_repo_open(PyBytes_AS_STRING(encoded), options, &handle->repo, &error);
  Py_DECREF(encoded);
  if (status != DML_OK) {
    Py_DECREF(capsule);
    return raise_status(self, status, &error);
  }
  return capsule;
}

static PyObject *repo_open(PyObject *self, PyObject *args) {
  PyObject *path, *create, *size = NULL;
  if (!PyArg_ParseTuple(args, "OO|O:repo_open", &path, &create, &size)) return NULL;
  if (!PyBool_Check(create)) {
    PyErr_SetString(PyExc_TypeError, "create must be a bool");
    return NULL;
  }
  dml_repo_options options = {.create = create == Py_True};
  if (size != NULL) {
    options.map_size = PyLong_AsSize_t(size);
    if (PyErr_Occurred()) return NULL;
  }
  return open_repo_path(self, path, &options);
}

static PyObject *repo_open_readonly(PyObject *self, PyObject *path) {
  return open_repo_path(self, path, NULL);
}

static PyObject *repo_close(PyObject *self, PyObject *capsule) {
  repo_handle *handle = get_repo(capsule);
  if (handle == NULL) return NULL;
  if (handle->service_borrows != 0) {
    PyErr_SetString(PyExc_RuntimeError, "DML repository is borrowed by a native service");
    return NULL;
  }
  reap_abandoned(handle);
  dml_error error = {0};
  dml_status status = dml_repo_close(&handle->repo, &error);
  if (status != DML_OK) return raise_status(self, status, &error);
  Py_RETURN_NONE;
}

static PyObject *repo_schema(PyObject *self, PyObject *capsule) {
  repo_handle *handle = get_repo(capsule);
  if (handle == NULL) return NULL;
  uint32_t schema;
  dml_error error = {0};
  dml_status status = dml_repo_schema(handle->repo, &schema, &error);
  return status == DML_OK ? PyLong_FromUnsignedLong(schema) : raise_status(self, status, &error);
}

static PyObject *repo_compact(PyObject *self, PyObject *args) {
  PyObject *owner, *path;
  if (!PyArg_ParseTuple(args, "OO:repo_compact", &owner, &path)) return NULL;
  repo_handle *repo = get_repo(owner);
  if (repo == NULL) return NULL;
  PyObject *encoded;
  if (!PyUnicode_FSConverter(path, &encoded)) return NULL;
  dml_error error = {0};
  dml_status status = dml_repo_compact(repo->repo, PyBytes_AS_STRING(encoded), &error);
  Py_DECREF(encoded);
  if (status != DML_OK) return raise_status(self, status, &error);
  Py_RETURN_NONE;
}

static PyObject *txn_stats(PyObject *self, PyObject *owner) {
  txn_handle *txn = get_txn(owner);
  if (txn == NULL) return NULL;
  dml_repo_stats stats;
  dml_error error = {0};
  dml_status status = dml_txn_stats(txn->txn, &stats, &error);
  if (status != DML_OK) return raise_status(self, status, &error);
  PyObject *result = PyDict_New();
  if (result == NULL) return NULL;
#define ADD_STAT(name) do { \
  PyObject *number = PyLong_FromSize_t(stats.name); \
  if (number == NULL) { Py_DECREF(result); return NULL; } \
  int added = PyDict_SetItemString(result, #name, number); \
  Py_DECREF(number); \
  if (added < 0) { Py_DECREF(result); return NULL; } \
} while (0)
  ADD_STAT(map_size); ADD_STAT(page_size); ADD_STAT(depth);
  ADD_STAT(branch_pages); ADD_STAT(leaf_pages); ADD_STAT(overflow_pages); ADD_STAT(entries);
  ADD_STAT(snapshot_txn_id); ADD_STAT(last_page_number); ADD_STAT(last_txn_id);
  ADD_STAT(max_readers); ADD_STAT(num_readers); ADD_STAT(schema);
  ADD_STAT(datums); ADD_STAT(nodes); ADD_STAT(dags); ADD_STAT(trees); ADD_STAT(commits);
  ADD_STAT(heads); ADD_STAT(tags); ADD_STAT(index); ADD_STAT(tracking); ADD_STAT(named_remotes); ADD_STAT(push_receipts);
  ADD_STAT(unknown_malformed);
#undef ADD_STAT
  return result;
}

static PyObject *uri_canonicalize(PyObject *self, PyObject *value) {
  dml_bytes bytes;
  if (!read_bytes(value, &bytes)) return NULL;
  dml_buffer canonical = {0};
  dml_error error = {0};
  dml_status status = dml_uri_canonicalize(bytes.data, bytes.len, &canonical, &error);
  return status == DML_OK ? take_buffer(&canonical) : raise_status(self, status, &error);
}

static PyObject *txn_begin(PyObject *self, PyObject *args) {
  PyObject *owner;
  int mode;
  if (!PyArg_ParseTuple(args, "Oi", &owner, &mode)) return NULL;
  repo_handle *repo = get_repo(owner);
  if (repo == NULL) return NULL;
  reap_abandoned(repo);
  if (repo->active) {
    PyErr_SetString(PyExc_RuntimeError, "end the active transaction before beginning another");
    return NULL;
  }
  txn_handle *handle = PyMem_Calloc(1, sizeof(*handle));
  if (handle == NULL) return PyErr_NoMemory();
  handle->owner_thread = repo->owner_thread;
  PyObject *capsule = PyCapsule_New(handle, TXN_CAPSULE, destroy_txn);
  if (capsule == NULL) {
    PyMem_Free(handle);
    return NULL;
  }
  dml_error error = {0};
  dml_status status = dml_txn_begin(repo->repo, (dml_txn_mode)mode, &handle->txn, &error);
  if (status != DML_OK) {
    Py_DECREF(capsule);
    return raise_status(self, status, &error);
  }
  repo->active = true;
  handle->repo = Py_NewRef(owner);
  return capsule;
}

static PyObject *txn_commit(PyObject *self, PyObject *capsule) {
  txn_handle *handle = get_txn(capsule);
  if (handle == NULL) return NULL;
  if (handle->histories != 0) {
    PyErr_SetString(PyExc_RuntimeError, "close history cursors before ending their transaction");
    return NULL;
  }
  dml_error error = {0};
  dml_status status = dml_txn_commit(&handle->txn, &error);
  if (handle->repo != NULL) detach_txn(handle);
  if (status != DML_OK) return raise_status(self, status, &error);
  Py_RETURN_NONE;
}

static PyObject *txn_abort(PyObject *self, PyObject *capsule) {
  (void)self;
  txn_handle *handle = get_txn(capsule);
  if (handle == NULL) return NULL;
  if (handle->histories != 0) {
    PyErr_SetString(PyExc_RuntimeError, "close history cursors before ending their transaction");
    return NULL;
  }
  dml_txn_abort(&handle->txn);
  if (handle->repo != NULL) detach_txn(handle);
  Py_RETURN_NONE;
}

/* Semantic service errors retain their core cause without extending dml_status. */
static PyObject *raise_service(PyObject *module, dml_service_code code,
                               const dml_service_error *error) {
  module_state *state = PyModule_GetState(module);
  PyObject *args = Py_BuildValue("(sis)", dml_service_code_name(code), error->native_code, error->detail);
  if (args == NULL) return NULL;
  PyObject *exception = PyObject_CallObject(state->error, args);
  Py_DECREF(args);
  if (exception == NULL) return NULL;
  PyObject *cause = PyUnicode_FromString(dml_status_name(error->cause));
  PyObject *stage = PyUnicode_FromString(error->stage);
  PyObject *cleanup_code = PyLong_FromLong(error->cleanup_native_code);
  PyObject *cleanup_detail = PyUnicode_FromString(error->cleanup_detail);
  if (cause != NULL && stage != NULL && cleanup_code != NULL && cleanup_detail != NULL &&
      PyObject_SetAttrString(exception, "cause", cause) == 0 &&
      PyObject_SetAttrString(exception, "stage", stage) == 0 &&
      PyObject_SetAttrString(exception, "cleanup_native_code", cleanup_code) == 0 &&
      PyObject_SetAttrString(exception, "cleanup_detail", cleanup_detail) == 0) {
    PyErr_SetObject(state->error, exception);
  }
  Py_XDECREF(cause);
  Py_XDECREF(stage);
  Py_XDECREF(cleanup_code);
  Py_XDECREF(cleanup_detail);
  Py_DECREF(exception);
  return NULL;
}

PyObject *dml_python_raise_service(PyObject *module, dml_service_code code,
    const dml_service_error *error) {
  return raise_service(module, code, error);
}

static PyObject *history_open(PyObject *self, PyObject *args) {
  PyObject *owner, *root_obj, *all_obj, *limit_obj;
  if (!PyArg_ParseTuple(args, "OOOO:history_open", &owner, &root_obj, &all_obj, &limit_obj)) return NULL;
  txn_handle *txn = get_txn(owner);
  if (txn == NULL) return NULL;
  dml_object_id root;
  if (!read_id(root_obj, &root)) return NULL;
  if (!PyBool_Check(all_obj)) {
    PyErr_SetString(PyExc_TypeError, "all_parents must be a bool");
    return NULL;
  }
  if (limit_obj != Py_None && (!PyLong_Check(limit_obj) || PyBool_Check(limit_obj))) {
    PyErr_SetString(PyExc_TypeError, "history limit must be an integer or None");
    return NULL;
  }
  dml_history_options options = {
    .mode = all_obj == Py_True ? DML_HISTORY_ALL_PARENTS : DML_HISTORY_FIRST_PARENT,
    .limit = UINT64_MAX,
  };
  if (limit_obj != Py_None && !read_epoch(limit_obj, &options.limit)) return NULL;
  history_handle *handle = PyMem_Calloc(1, sizeof(*handle));
  if (handle == NULL) return PyErr_NoMemory();
  handle->owner_thread = txn->owner_thread;
  PyObject *capsule = PyCapsule_New(handle, HISTORY_CAPSULE, destroy_history);
  if (capsule == NULL) {
    PyMem_Free(handle);
    return NULL;
  }
  dml_service_error error = {0};
  dml_service_code code = dml_history_open(txn->txn, &root, &options, &handle->cursor, &error);
  if (code != DML_SERVICE_OK) {
    Py_DECREF(capsule);
    return raise_service(self, code, &error);
  }
  handle->txn = Py_NewRef(owner);
  ++txn->histories;
  return capsule;
}

static PyObject *history_next(PyObject *self, PyObject *capsule) {
  history_handle *handle = get_handle(capsule, HISTORY_CAPSULE);
  if (handle == NULL || !on_owner_thread(handle->owner_thread)) return NULL;
  dml_history_row row = {0};
  dml_history_state state = DML_HISTORY_END;
  dml_service_error error = {0};
  dml_service_code code = dml_history_next(handle->cursor, &row, &state, &error);
  if (code != DML_SERVICE_OK) return raise_service(self, code, &error);
  if (state != DML_HISTORY_ROW) {
    return Py_BuildValue("(sO)", state == DML_HISTORY_LIMIT ? "limit" : "end", Py_None);
  }
  PyObject *parents = PyTuple_New((Py_ssize_t)row.parent_count);
  if (parents != NULL) {
    for (size_t i = 0; i < row.parent_count; ++i) {
      PyObject *id = PyBytes_FromStringAndSize((const char *)row.parents[i].bytes, 16);
      if (id == NULL) { Py_CLEAR(parents); break; }
      PyTuple_SET_ITEM(parents, (Py_ssize_t)i, id);
    }
  }
  PyObject *value = parents == NULL ? NULL : Py_BuildValue("{s:y#,s:y#,s:O}",
    "id", row.id.bytes, (Py_ssize_t)16, "tree", row.tree.bytes, (Py_ssize_t)16,
    "parents", parents);
  dml_history_row_free(&row);
  Py_XDECREF(parents);
  if (value == NULL) return NULL;
  PyObject *result = Py_BuildValue("(sO)", "row", value);
  Py_DECREF(value);
  return result;
}

static PyObject *history_close(PyObject *self, PyObject *capsule) {
  history_handle *handle = get_handle(capsule, HISTORY_CAPSULE);
  if (handle == NULL || !on_owner_thread(handle->owner_thread)) return NULL;
  dml_service_error error = {0};
  dml_service_code code = release_history(handle, &error);
  if (code != DML_SERVICE_OK) return raise_service(self, code, &error);
  Py_RETURN_NONE;
}

static int read_map_input(PyObject *value, dml_map_array *map, void **allocated) {
  bool tuple = PyTuple_Check(value);
  if (!tuple && !PyList_Check(value)) {
    PyErr_SetString(PyExc_TypeError, "map entries must be a list or tuple");
    return 0;
  }
  Py_ssize_t count = tuple ? PyTuple_GET_SIZE(value) : PyList_GET_SIZE(value);
  if (count == 0) return 1;
  dml_datum_map_entry *entries = PyMem_Calloc((size_t)count, sizeof(*entries));
  if (entries == NULL) {
    PyErr_NoMemory();
    return 0;
  }
  *allocated = entries;
  for (Py_ssize_t i = 0; i < count; i++) {
    PyObject *pair = tuple ? PyTuple_GET_ITEM(value, i) : PyList_GET_ITEM(value, i);
    if (!PyTuple_Check(pair) || PyTuple_GET_SIZE(pair) != 2) {
      PyErr_SetString(PyExc_TypeError, "each map entry must be a (key ID, value ID) tuple");
      return 0;
    }
    if (!read_id(PyTuple_GET_ITEM(pair, 0), &entries[i].key) ||
        !read_id(PyTuple_GET_ITEM(pair, 1), &entries[i].value)) return 0;
  }
  *map = (dml_map_array){.items = entries, .count = (size_t)count};
  return 1;
}

static int read_list_input(PyObject *value, dml_id_array *list, void **allocated) {
  bool tuple = PyTuple_Check(value);
  if (!tuple && !PyList_Check(value)) {
    PyErr_SetString(PyExc_TypeError, "collection members must be a list or tuple");
    return 0;
  }
  Py_ssize_t count = tuple ? PyTuple_GET_SIZE(value) : PyList_GET_SIZE(value);
  if (count == 0) return 1;
  dml_object_id *ids = PyMem_Calloc((size_t)count, sizeof(*ids));
  if (ids == NULL) {
    PyErr_NoMemory();
    return 0;
  }
  *allocated = ids;
  for (Py_ssize_t i = 0; i < count; i++) {
    PyObject *item = tuple ? PyTuple_GET_ITEM(value, i) : PyList_GET_ITEM(value, i);
    if (!read_id(item, &ids[i])) return 0;
  }
  *list = (dml_id_array){.items = ids, .count = (size_t)count};
  return 1;
}

static PyObject *datum_encode(PyObject *self, PyObject *args) {
  int kind;
  PyObject *value;
  if (!PyArg_ParseTuple(args, "iO", &kind, &value)) return NULL;
  dml_datum_input input = {.kind = (dml_datum_kind)kind};
  void *allocated = NULL;
  if (kind == DML_DATUM_NULL) {
    if (value != Py_None) {
      PyErr_SetString(PyExc_TypeError, "NULL datum value must be None");
      return NULL;
    }
  } else if (kind == DML_DATUM_BOOL) {
    if (!PyBool_Check(value)) {
      PyErr_SetString(PyExc_TypeError, "BOOL datum value must be a bool");
      return NULL;
    }
    input.value.boolean = value == Py_True;
  } else if (kind == DML_DATUM_I64) {
    long long number = PyLong_AsLongLong(value);
    if (number == -1 && PyErr_Occurred()) return NULL;
    input.value.i64 = (int64_t)number;
  } else if (kind == DML_DATUM_F64) {
    if (!PyFloat_Check(value)) {
      PyErr_SetString(PyExc_TypeError, "F64 datum value must be a float");
      return NULL;
    }
    input.value.f64 = PyFloat_AS_DOUBLE(value);
  } else if (kind == DML_DATUM_BYTES || kind == DML_DATUM_STRING || kind == DML_DATUM_URI) {
    if (!read_bytes(value, &input.value.bytes)) return NULL;
  } else if (kind == DML_DATUM_LIST || kind == DML_DATUM_SET || kind == DML_DATUM_MULTISET) {
    if (!read_list_input(value, &input.value.ids, &allocated)) {
      PyMem_Free(allocated);
      return NULL;
    }
  } else if (kind == DML_DATUM_ERROR) {
    if (!read_id(value, &input.value.target)) return NULL;
  } else if (kind == DML_DATUM_MAP) {
    if (!read_map_input(value, &input.value.map, &allocated)) {
      PyMem_Free(allocated);
      return NULL;
    }
  } else {
    PyErr_SetString(PyExc_ValueError, "unsupported datum encoder kind");
    return NULL;
  }
  dml_buffer packed = {0};
  dml_error error = {0};
  dml_status status = dml_datum_encode(&input, &packed, &error);
  PyMem_Free(allocated);
  return status == DML_OK ? take_buffer(&packed) : raise_status(self, status, &error);
}

static int read_named_id(PyObject *args, Py_ssize_t index, dml_bytes *name, dml_object_id *target) {
  return read_bytes(PyTuple_GET_ITEM(args, index), name) && read_id(PyTuple_GET_ITEM(args, index + 1), target);
}

static int read_dag_input(PyObject *args, dml_object_input *input, void **allocated) {
  if (!read_id(PyTuple_GET_ITEM(args, 1), &input->value.dag.root)) return 0;
  Py_ssize_t count = (PyTuple_GET_SIZE(args) - 2) / 2;
  if (count == 0) return 1;
  dml_dag_binding *bindings = PyMem_Calloc((size_t)count, sizeof(*bindings));
  if (bindings == NULL) {
    PyErr_NoMemory();
    return 0;
  }
  *allocated = bindings;
  for (Py_ssize_t i = 0; i < count; i++) {
    if (!read_named_id(args, 2 + 2 * i, &bindings[i].name, &bindings[i].node)) return 0;
  }
  input->value.dag.items = bindings;
  input->value.dag.count = (size_t)count;
  return 1;
}

static int read_tree_input(PyObject *args, dml_object_input *input, void **allocated) {
  Py_ssize_t count = (PyTuple_GET_SIZE(args) - 1) / 2;
  if (count == 0) return 1;
  dml_tree_entry *entries = PyMem_Calloc((size_t)count, sizeof(*entries));
  if (entries == NULL) {
    PyErr_NoMemory();
    return 0;
  }
  *allocated = entries;
  for (Py_ssize_t i = 0; i < count; i++) {
    if (!read_named_id(args, 1 + 2 * i, &entries[i].name, &entries[i].dag)) return 0;
  }
  input->value.tree.items = entries;
  input->value.tree.count = (size_t)count;
  return 1;
}

static int read_commit_input(PyObject *args, dml_object_input *input, void **allocated) {
  if (!read_id(PyTuple_GET_ITEM(args, 1), &input->value.commit.tree)) return 0;
  Py_ssize_t count = PyTuple_GET_SIZE(args) - 2;
  if (count == 0) return 1;
  dml_object_id *parents = PyMem_Calloc((size_t)count, sizeof(*parents));
  if (parents == NULL) {
    PyErr_NoMemory();
    return 0;
  }
  *allocated = parents;
  for (Py_ssize_t i = 0; i < count; i++) {
    if (!read_id(PyTuple_GET_ITEM(args, 2 + i), &parents[i])) return 0;
  }
  input->value.commit.parents = (dml_id_array){.items = parents, .count = (size_t)count};
  return 1;
}

static int read_object_input(PyObject *args, long type, dml_object_input *input, void **allocated) {
  Py_ssize_t count = PyTuple_GET_SIZE(args) - 1;
  switch (type) {
    case DML_REC_NODE:
      if (count == 1 || count == 2) {
        long kind = count == 1 ? DML_NODE_LITERAL : PyLong_AsLong(PyTuple_GET_ITEM(args, 1));
        if (kind == -1 && PyErr_Occurred()) return 0;
        if (kind != DML_NODE_LITERAL && kind != DML_NODE_SUBDAG && kind != DML_NODE_ERROR) break;
        input->value.node.kind = (uint32_t)kind;
        return read_id(PyTuple_GET_ITEM(args, count), &input->value.node.target);
      }
      break;
    case DML_REC_DAG:
      if (count >= 1 && count % 2 == 1) return read_dag_input(args, input, allocated);
      break;
    case DML_REC_TREE:
      if (count % 2 == 0) return read_tree_input(args, input, allocated);
      break;
    case DML_REC_COMMIT:
      if (count >= 1) return read_commit_input(args, input, allocated);
      break;
  }
  PyErr_SetString(PyExc_ValueError, "unsupported object encoder arguments");
  return 0;
}

/* Borrow Python tuple bytes for names; arrays only live through encoding. */
static PyObject *object_encode(PyObject *self, PyObject *args) {
  if (PyTuple_GET_SIZE(args) == 0) {
    PyErr_SetString(PyExc_TypeError, "object encoder requires a record type");
    return NULL;
  }
  long type = PyLong_AsLong(PyTuple_GET_ITEM(args, 0));
  if (type == -1 && PyErr_Occurred()) return NULL;
  dml_object_input input = {.type = (dml_record_type)type};
  void *allocated = NULL;
  if (!read_object_input(args, type, &input, &allocated)) {
    PyMem_Free(allocated);
    return NULL;
  }
  dml_buffer packed = {0};
  dml_error error = {0};
  dml_status status = dml_object_encode(&input, &packed, &error);
  PyMem_Free(allocated);
  return status == DML_OK ? take_buffer(&packed) : raise_status(self, status, &error);
}

static PyObject *placed_id(PyObject *self, PyObject *result, const dml_object_id *id,
                            dml_status status, const dml_error *error) {
  if (status == DML_OK) {
    memcpy(PyBytes_AS_STRING(result), id->bytes, sizeof(id->bytes));
    return result;
  }
  Py_DECREF(result);
  return raise_status(self, status, error);
}

static PyObject *txn_put_datum(PyObject *self, PyObject *args) {
  PyObject *capsule, *record;
  if (!PyArg_ParseTuple(args, "OO", &capsule, &record)) return NULL;
  txn_handle *handle = get_txn(capsule);
  dml_bytes packed;
  if (handle == NULL || !read_bytes(record, &packed)) return NULL;
  dml_object_id id;
  PyObject *result = PyBytes_FromStringAndSize(NULL, sizeof(id.bytes));
  if (result == NULL) return NULL;
  dml_error error = {0};
  dml_status status = dml_txn_put_datum(handle->txn, packed.data, packed.len, &id, &error);
  return placed_id(self, result, &id, status, &error);
}

static PyObject *txn_put_object(PyObject *self, PyObject *args) {
  PyObject *capsule, *record;
  int type;
  if (!PyArg_ParseTuple(args, "OiO", &capsule, &type, &record)) return NULL;
  txn_handle *handle = get_txn(capsule);
  dml_bytes packed;
  if (handle == NULL || !read_bytes(record, &packed)) return NULL;
  dml_object_id id;
  PyObject *result = PyBytes_FromStringAndSize(NULL, sizeof(id.bytes));
  if (result == NULL) return NULL;
  dml_error error = {0};
  dml_status status = dml_txn_put_object(handle->txn, (dml_record_type)type, packed.data, packed.len,
                                         &id, &error);
  return placed_id(self, result, &id, status, &error);
}

static PyObject *txn_get_object(PyObject *self, PyObject *args) {
  PyObject *capsule, *id_obj;
  int type;
  if (!PyArg_ParseTuple(args, "OiO", &capsule, &type, &id_obj)) return NULL;
  txn_handle *handle = get_txn(capsule);
  dml_object_id id;
  if (handle == NULL || !read_id(id_obj, &id)) return NULL;
  dml_buffer packed = {0};
  dml_error error = {0};
  dml_status status = dml_txn_get_object(handle->txn, (dml_record_type)type, &id, &packed, &error);
  return status == DML_OK ? take_buffer(&packed) : raise_status(self, status, &error);
}

static int read_ref_expected(PyObject *obj, dml_ref_expected *out) {
  *out = (dml_ref_expected){0};
  out->present = obj != Py_None;
  return !out->present || read_id(obj, &out->id);
}

static PyObject *txn_ref_read_raw(PyObject *self, PyObject *args) {
  PyObject *capsule, *remote_obj, *name_obj;
  int kind;
  if (!PyArg_ParseTuple(args, "OiOO:txn_ref_read_raw", &capsule, &kind, &remote_obj, &name_obj)) return NULL;
  txn_handle *handle = get_txn(capsule);
  dml_bytes remote, name;
  if (handle == NULL || !read_bytes(name_obj, &name) ||
      (remote_obj != Py_None && !read_bytes(remote_obj, &remote))) return NULL;
  bool present = false;
  dml_object_id id = {0};
  dml_error error = {0};
  dml_status status = dml_txn_ref_read_raw(handle->txn, (dml_ref_kind)kind,
    remote_obj == Py_None ? NULL : &remote, name, &present, &id, &error);
  if (status != DML_OK) return raise_status(self, status, &error);
  if (!present) Py_RETURN_NONE;
  return id_bytes(&id);
}

static PyObject *txn_ref_check_expected(PyObject *self, PyObject *args) {
  PyObject *capsule, *remote_obj, *name_obj, *expected_obj;
  int kind;
  if (!PyArg_ParseTuple(args, "OiOOO:txn_ref_check_expected", &capsule, &kind,
                       &remote_obj, &name_obj, &expected_obj)) return NULL;
  txn_handle *handle = get_txn(capsule);
  dml_bytes remote, name;
  dml_ref_expected expected;
  if (handle == NULL || !read_bytes(name_obj, &name) ||
      (remote_obj != Py_None && !read_bytes(remote_obj, &remote)) ||
      !read_ref_expected(expected_obj, &expected)) return NULL;
  dml_error error = {0};
  dml_status status = dml_txn_ref_check_expected(handle->txn, (dml_ref_kind)kind,
    remote_obj == Py_None ? NULL : &remote, name, &expected, &error);
  if (status != DML_OK) return raise_status(self, status, &error);
  Py_RETURN_NONE;
}

static PyObject *txn_ref_update_expected(PyObject *self, PyObject *args) {
  PyObject *capsule, *name_obj, *target_obj, *expected_obj;
  int kind;
  if (!PyArg_ParseTuple(args, "OiOOO:txn_ref_update_expected", &capsule, &kind,
                       &name_obj, &target_obj, &expected_obj)) return NULL;
  txn_handle *handle = get_txn(capsule);
  dml_bytes name;
  dml_object_id target;
  dml_ref_expected expected;
  if (handle == NULL || !read_bytes(name_obj, &name) ||
      (target_obj != Py_None && !read_id(target_obj, &target)) ||
      !read_ref_expected(expected_obj, &expected)) return NULL;
  dml_error error = {0};
  dml_status status = dml_txn_ref_update_expected(handle->txn, (dml_ref_kind)kind,
    name, target_obj == Py_None ? NULL : &target, &expected, &error);
  if (status != DML_OK) return raise_status(self, status, &error);
  Py_RETURN_NONE;
}

static int read_remote_expected(PyObject *obj, dml_remote_expected *out) {
  *out = (dml_remote_expected){0};
  if (obj == Py_None) return 1;
  if (!PyTuple_Check(obj) || PyTuple_GET_SIZE(obj) != 2) {
    PyErr_SetString(PyExc_TypeError, "definition must be None or a (backend, target) tuple");
    return 0;
  }
  out->present = true;
  return read_bytes(PyTuple_GET_ITEM(obj, 0), &out->backend) &&
         read_bytes(PyTuple_GET_ITEM(obj, 1), &out->target);
}

static PyObject *txn_remote_apply_expected(PyObject *self, PyObject *args) {
  PyObject *capsule, *name_obj, *expected_obj, *replacement_obj, *rows_obj;
  int action;
  if (!PyArg_ParseTuple(args, "OOOiOO:txn_remote_apply_expected", &capsule, &name_obj,
                       &expected_obj, &action, &replacement_obj, &rows_obj)) return NULL;
  txn_handle *handle = get_txn(capsule);
  dml_bytes name;
  dml_remote_expected expected, replacement;
  if (handle == NULL || !read_bytes(name_obj, &name) ||
      !read_remote_expected(expected_obj, &expected) ||
      !read_remote_expected(replacement_obj, &replacement)) return NULL;
  /* Require a finite sequence before allocating the bounded native operand array.
   * The sequence owns all borrowed bytes until the single native call returns. */
  if (!PyList_Check(rows_obj) && !PyTuple_Check(rows_obj)) {
    PyErr_SetString(PyExc_TypeError, "tracking updates must be a list or tuple");
    return NULL;
  }
  Py_ssize_t count = PyList_Check(rows_obj) ? PyList_GET_SIZE(rows_obj) : PyTuple_GET_SIZE(rows_obj);
  if (count > DML_TRACKING_UPDATE_MAX) {
    PyErr_SetString(PyExc_ValueError, "tracking update count exceeds 256");
    return NULL;
  }
  /* Integer conversion may invoke __index__. Snapshot mutable lists before
   * converting any row so callbacks cannot invalidate subsequent item access. */
  PyObject *rows = PyList_Check(rows_obj) ? PyList_AsTuple(rows_obj) : Py_NewRef(rows_obj);
  if (rows == NULL) return NULL;
  dml_tracking_update *updates = count == 0 ? NULL : PyMem_Calloc((size_t)count, sizeof(*updates));
  if (count != 0 && updates == NULL) {
    Py_DECREF(rows);
    return PyErr_NoMemory();
  }
  for (Py_ssize_t i = 0; i < count; ++i) {
    PyObject *row = PyTuple_GET_ITEM(rows, i);
    PyObject *row_name, *row_expected, *row_target;
    int kind, row_action;
    if (!PyTuple_Check(row) || !PyArg_ParseTuple(row, "iOOiO:tracking update", &kind,
         &row_name, &row_expected, &row_action, &row_target)) goto conversion_failed;
    updates[i].kind = (dml_ref_kind)kind;
    updates[i].action = (dml_tracking_action)row_action;
    if (!read_bytes(row_name, &updates[i].name) ||
        !read_ref_expected(row_expected, &updates[i].expected)) goto conversion_failed;
    if (row_action == DML_TRACKING_PUT) {
      if (!read_id(row_target, &updates[i].target)) goto conversion_failed;
    } else if (row_target != Py_None) {
      PyErr_SetString(PyExc_ValueError, "non-put tracking update target must be None");
      goto conversion_failed;
    }
  }
  dml_error error = {0};
  dml_status status = dml_txn_remote_apply_expected(handle->txn, name, &expected,
    (dml_remote_action)action, replacement_obj == Py_None ? NULL : &replacement,
    updates, (size_t)count, &error);
  PyMem_Free(updates);
  Py_DECREF(rows);
  if (status != DML_OK) return raise_status(self, status, &error);
  Py_RETURN_NONE;
conversion_failed:
  if (!PyErr_Occurred()) PyErr_SetString(PyExc_TypeError, "tracking update must be a five-item tuple");
  PyMem_Free(updates);
  Py_DECREF(rows);
  return NULL;
}

typedef dml_status (*ref_write_fn)(dml_txn *, dml_bytes, const dml_object_id *, dml_error *);

static PyObject *ref_write(PyObject *self, PyObject *args, ref_write_fn write) {
  PyObject *capsule, *name_obj, *id_obj;
  if (!PyArg_ParseTuple(args, "OOO", &capsule, &name_obj, &id_obj)) return NULL;
  txn_handle *handle = get_txn(capsule);
  dml_bytes name;
  dml_object_id id;
  if (handle == NULL || !read_bytes(name_obj, &name) || !read_id(id_obj, &id)) return NULL;
  dml_error error = {0};
  dml_status status = write(handle->txn, name, &id, &error);
  if (status != DML_OK) return raise_status(self, status, &error);
  Py_RETURN_NONE;
}

static PyObject *txn_ref_create(PyObject *self, PyObject *args) {
  return ref_write(self, args, dml_txn_ref_create);
}

static PyObject *txn_ref_update(PyObject *self, PyObject *args) {
  return ref_write(self, args, dml_txn_ref_update);
}

static PyObject *txn_ref_delete_expected(PyObject *self, PyObject *args) {
  return ref_write(self, args, dml_txn_ref_delete_expected);
}

static PyObject *txn_index_create(PyObject *self, PyObject *args) {
  return ref_write(self, args, dml_txn_index_create);
}

static PyObject *txn_index_update(PyObject *self, PyObject *args) {
  return ref_write(self, args, dml_txn_index_update);
}

static PyObject *txn_index_delete_expected(PyObject *self, PyObject *args) {
  return ref_write(self, args, dml_txn_index_delete_expected);
}

static PyObject *txn_index_get(PyObject *self, PyObject *args) {
  PyObject *capsule, *name_obj;
  if (!PyArg_ParseTuple(args, "OO:txn_index_get", &capsule, &name_obj)) return NULL;
  txn_handle *handle = get_txn(capsule);
  dml_bytes name;
  if (handle == NULL || !read_bytes(name_obj, &name)) return NULL;
  dml_object_id id;
  dml_error error = {0};
  dml_status status = dml_txn_index_get(handle->txn, name, &id, &error);
  return status == DML_OK ? id_bytes(&id) : raise_status(self, status, &error);
}

static PyObject *txn_tag_create(PyObject *self, PyObject *args) {
  return ref_write(self, args, dml_txn_tag_create);
}

static PyObject *txn_tag_delete_expected(PyObject *self, PyObject *args) {
  return ref_write(self, args, dml_txn_tag_delete_expected);
}

static PyObject *txn_ref_get(PyObject *self, PyObject *args) {
  PyObject *capsule, *name_obj;
  if (!PyArg_ParseTuple(args, "OO", &capsule, &name_obj)) return NULL;
  txn_handle *handle = get_txn(capsule);
  dml_bytes name;
  if (handle == NULL || !read_bytes(name_obj, &name)) return NULL;
  dml_object_id id;
  dml_error error = {0};
  dml_status status = dml_txn_ref_get(handle->txn, name, &id, &error);
  return status == DML_OK ? id_bytes(&id) : raise_status(self, status, &error);
}

static PyObject *txn_tag_get(PyObject *self, PyObject *args) {
  PyObject *capsule, *name_obj;
  if (!PyArg_ParseTuple(args, "OO:txn_tag_get", &capsule, &name_obj)) return NULL;
  txn_handle *handle = get_txn(capsule);
  dml_bytes name;
  if (handle == NULL || !read_bytes(name_obj, &name)) return NULL;
  dml_object_id id;
  dml_error error = {0};
  dml_status status = dml_txn_tag_get(handle->txn, name, &id, &error);
  return status == DML_OK ? id_bytes(&id) : raise_status(self, status, &error);
}

typedef dml_status (*tracking_get_fn)(dml_txn *, dml_bytes, dml_bytes, dml_object_id *, dml_error *);
typedef dml_status (*tracking_delete_fn)(dml_txn *, dml_bytes, dml_bytes, const dml_object_id *, dml_error *);
typedef dml_status (*tracking_advance_fn)(dml_txn *, dml_bytes, dml_bytes, const dml_object_id *,
                                          const dml_object_id *, dml_error *);

static PyObject *tracking_get(PyObject *self, PyObject *args, tracking_get_fn get) {
  PyObject *capsule, *remote_obj, *name_obj;
  if (!PyArg_ParseTuple(args, "OOO", &capsule, &remote_obj, &name_obj)) return NULL;
  txn_handle *handle = get_txn(capsule);
  dml_bytes remote, name;
  if (handle == NULL || !read_bytes(remote_obj, &remote) || !read_bytes(name_obj, &name)) return NULL;
  dml_object_id id;
  dml_error error = {0};
  dml_status status = get(handle->txn, remote, name, &id, &error);
  return status == DML_OK ? id_bytes(&id) : raise_status(self, status, &error);
}

static PyObject *txn_tracking_ref_get(PyObject *self, PyObject *args) {
  return tracking_get(self, args, dml_txn_tracking_ref_get);
}

static PyObject *txn_tracking_tag_get(PyObject *self, PyObject *args) {
  return tracking_get(self, args, dml_txn_tracking_tag_get);
}

static PyObject *tracking_delete(PyObject *self, PyObject *args, tracking_delete_fn delete) {
  PyObject *capsule, *remote_obj, *name_obj, *expected_obj;
  if (!PyArg_ParseTuple(args, "OOOO", &capsule, &remote_obj, &name_obj, &expected_obj)) return NULL;
  txn_handle *handle = get_txn(capsule);
  dml_bytes remote, name;
  dml_object_id expected;
  if (handle == NULL || !read_bytes(remote_obj, &remote) || !read_bytes(name_obj, &name) ||
      !read_id(expected_obj, &expected)) return NULL;
  dml_error error = {0};
  dml_status status = delete(handle->txn, remote, name, &expected, &error);
  if (status != DML_OK) return raise_status(self, status, &error);
  Py_RETURN_NONE;
}

static PyObject *txn_tracking_ref_delete_expected(PyObject *self, PyObject *args) {
  return tracking_delete(self, args, dml_txn_tracking_ref_delete_expected);
}

static PyObject *txn_tracking_tag_delete_expected(PyObject *self, PyObject *args) {
  return tracking_delete(self, args, dml_txn_tracking_tag_delete_expected);
}

static PyObject *tracking_advance(PyObject *self, PyObject *args, tracking_advance_fn advance) {
  PyObject *capsule, *remote_obj, *name_obj, *target_obj, *expected_obj;
  if (!PyArg_ParseTuple(args, "OOOOO", &capsule, &remote_obj, &name_obj, &target_obj, &expected_obj)) return NULL;
  txn_handle *handle = get_txn(capsule);
  dml_bytes remote, name;
  dml_object_id target, expected;
  if (handle == NULL || !read_bytes(remote_obj, &remote) || !read_bytes(name_obj, &name) ||
      !read_id(target_obj, &target) || (expected_obj != Py_None && !read_id(expected_obj, &expected))) return NULL;
  dml_error error = {0};
  dml_status status = advance(handle->txn, remote, name, &target,
                              expected_obj == Py_None ? NULL : &expected, &error);
  if (status != DML_OK) return raise_status(self, status, &error);
  Py_RETURN_NONE;
}

static PyObject *txn_tracking_ref_advance_expected(PyObject *self, PyObject *args) {
  return tracking_advance(self, args, dml_txn_tracking_ref_advance_expected);
}

static PyObject *txn_tracking_tag_advance_expected(PyObject *self, PyObject *args) {
  return tracking_advance(self, args, dml_txn_tracking_tag_advance_expected);
}

static dml_status append_ref(void *context, dml_bytes name, const dml_object_id *target,
                             dml_error *error) {
  (void)error;
  PyObject *row = Py_BuildValue("(y#y#)", (const char *)name.data, (Py_ssize_t)name.len,
                               (const char *)target->bytes, (Py_ssize_t)sizeof(target->bytes));
  if (row == NULL) return DML_OUT_OF_MEMORY;
  int result = PyList_Append(context, row);
  Py_DECREF(row);
  return result == 0 ? DML_OK : DML_OUT_OF_MEMORY;
}

static dml_status append_tracking_ref(void *context, dml_bytes remote, dml_bytes name,
                                      const dml_object_id *target, dml_error *error) {
  (void)error;
  PyObject *row = Py_BuildValue("(y#y#y#)", (const char *)remote.data, (Py_ssize_t)remote.len,
                               (const char *)name.data, (Py_ssize_t)name.len,
                               (const char *)target->bytes, (Py_ssize_t)sizeof(target->bytes));
  if (row == NULL) return DML_OUT_OF_MEMORY;
  int result = PyList_Append(context, row);
  Py_DECREF(row);
  return result == 0 ? DML_OK : DML_OUT_OF_MEMORY;
}

static PyObject *txn_ref_list(PyObject *self, PyObject *capsule) {
  txn_handle *handle = get_txn(capsule);
  if (handle == NULL) return NULL;
  PyObject *rows = PyList_New(0);
  if (rows == NULL) return NULL;
  dml_error error = {0};
  dml_status status = dml_txn_ref_list(handle->txn, append_ref, rows, &error);
  if (status == DML_OK) return rows;
  Py_DECREF(rows);
  return PyErr_Occurred() ? NULL : raise_status(self, status, &error);
}

static PyObject *txn_index_list(PyObject *self, PyObject *capsule) {
  txn_handle *handle = get_txn(capsule);
  if (handle == NULL) return NULL;
  PyObject *rows = PyList_New(0);
  if (rows == NULL) return NULL;
  dml_error error = {0};
  dml_status status = dml_txn_index_list(handle->txn, append_ref, rows, &error);
  if (status == DML_OK) return rows;
  Py_DECREF(rows);
  return PyErr_Occurred() ? NULL : raise_status(self, status, &error);
}

static PyObject *txn_tag_list(PyObject *self, PyObject *capsule) {
  txn_handle *handle = get_txn(capsule);
  if (handle == NULL) return NULL;
  PyObject *rows = PyList_New(0);
  if (rows == NULL) return NULL;
  dml_error error = {0};
  dml_status status = dml_txn_tag_list(handle->txn, append_ref, rows, &error);
  if (status == DML_OK) return rows;
  Py_DECREF(rows);
  return PyErr_Occurred() ? NULL : raise_status(self, status, &error);
}

typedef dml_status (*tracking_list_fn)(dml_txn *, const dml_bytes *, dml_tracking_ref_visitor,
                                       void *, dml_error *);

static PyObject *tracking_list(PyObject *self, PyObject *args, tracking_list_fn list) {
  PyObject *capsule, *remote_obj = Py_None;
  if (!PyArg_ParseTuple(args, "O|O", &capsule, &remote_obj)) return NULL;
  txn_handle *handle = get_txn(capsule);
  dml_bytes remote;
  if (handle == NULL || (remote_obj != Py_None && !read_bytes(remote_obj, &remote))) return NULL;
  PyObject *rows = PyList_New(0);
  if (rows == NULL) return NULL;
  dml_error error = {0};
  dml_status status = list(handle->txn, remote_obj == Py_None ? NULL : &remote,
                            append_tracking_ref, rows, &error);
  if (status == DML_OK) return rows;
  Py_DECREF(rows);
  return PyErr_Occurred() ? NULL : raise_status(self, status, &error);
}

static PyObject *txn_tracking_ref_list(PyObject *self, PyObject *args) {
  return tracking_list(self, args, dml_txn_tracking_ref_list);
}

static PyObject *txn_tracking_tag_list(PyObject *self, PyObject *args) {
  return tracking_list(self, args, dml_txn_tracking_tag_list);
}

static PyObject *remote_write(PyObject *self, PyObject *args, bool create) {
  PyObject *capsule, *name_obj, *backend_obj, *target_obj;
  if (!PyArg_ParseTuple(args, "OOOO", &capsule, &name_obj, &backend_obj, &target_obj)) return NULL;
  txn_handle *handle = get_txn(capsule);
  dml_bytes name, backend, target;
  if (handle == NULL || !read_bytes(name_obj, &name) || !read_bytes(backend_obj, &backend) ||
      !read_bytes(target_obj, &target)) return NULL;
  dml_error error = {0};
  dml_status status = create ? dml_txn_remote_create(handle->txn, name, backend, target, &error)
    : dml_txn_remote_delete_expected(handle->txn, name, backend, target, &error);
  if (status != DML_OK) return raise_status(self, status, &error);
  Py_RETURN_NONE;
}

static PyObject *txn_remote_create(PyObject *self, PyObject *args) {
  return remote_write(self, args, true);
}

static PyObject *txn_remote_delete_expected(PyObject *self, PyObject *args) {
  return remote_write(self, args, false);
}

static PyObject *txn_remote_get(PyObject *self, PyObject *args) {
  PyObject *capsule, *name_obj;
  if (!PyArg_ParseTuple(args, "OO:txn_remote_get", &capsule, &name_obj)) return NULL;
  txn_handle *handle = get_txn(capsule);
  dml_bytes name;
  if (handle == NULL || !read_bytes(name_obj, &name)) return NULL;
  dml_buffer backend = {0}, target = {0};
  dml_error error = {0};
  dml_status status = dml_txn_remote_get(handle->txn, name, &backend, &target, &error);
  if (status != DML_OK) return raise_status(self, status, &error);
  PyObject *result = Py_BuildValue("(y#y#)", (const char *)backend.data, (Py_ssize_t)backend.len,
                                  (const char *)target.data, (Py_ssize_t)target.len);
  dml_buffer_free(&backend);
  dml_buffer_free(&target);
  return result;
}

static dml_status append_remote(void *context, dml_bytes name, dml_bytes backend,
                                dml_bytes target, dml_error *error) {
  (void)error;
  PyObject *row = Py_BuildValue("(y#y#y#)", (const char *)name.data, (Py_ssize_t)name.len,
    (const char *)backend.data, (Py_ssize_t)backend.len, (const char *)target.data, (Py_ssize_t)target.len);
  if (row == NULL) return DML_OUT_OF_MEMORY;
  int result = PyList_Append(context, row);
  Py_DECREF(row);
  return result == 0 ? DML_OK : DML_OUT_OF_MEMORY;
}

static PyObject *txn_remote_list(PyObject *self, PyObject *capsule) {
  txn_handle *handle = get_txn(capsule);
  if (handle == NULL) return NULL;
  PyObject *rows = PyList_New(0);
  if (rows == NULL) return NULL;
  dml_error error = {0};
  dml_status status = dml_txn_remote_list(handle->txn, append_remote, rows, &error);
  if (status == DML_OK) return rows;
  Py_DECREF(rows);
  return PyErr_Occurred() ? NULL : raise_status(self, status, &error);
}

static PyObject *txn_push_receipt_get(PyObject *self, PyObject *args) {
  PyObject *capsule, *id_obj;
  if (!PyArg_ParseTuple(args, "OO:txn_push_receipt_get", &capsule, &id_obj)) return NULL;
  txn_handle *handle = get_txn(capsule);
  dml_bytes id;
  if (handle == NULL || !read_bytes(id_obj, &id)) return NULL;
  dml_buffer receipt = {0};
  dml_error error = {0};
  dml_status status = dml_txn_push_receipt_get(handle->txn, id, &receipt, &error);
  if (status != DML_OK) return raise_status(self, status, &error);
  PyObject *result = PyBytes_FromStringAndSize((const char *)receipt.data, (Py_ssize_t)receipt.len);
  dml_buffer_free(&receipt);
  return result;
}

typedef struct { PyObject *rows; size_t minimum_json; } receipt_list_context;
static dml_status append_push_receipt(void *context, dml_bytes id, dml_bytes receipt, dml_error *error) {
  receipt_list_context *list = context;
  /* A projected row contains at least these token/name bytes. Bound temporary
   * raw copies too; the complete projected JSON envelope is checked by Python. */
  size_t size = receipt.len * 2 + id.len + 2;
  if (size > (10u << 20) - list->minimum_json) {
    if (error != NULL) *error = (dml_error){.code = DML_INVALID_BOUNDS, .detail = "receipt list envelope exceeds 10 MiB"};
    return DML_INVALID_BOUNDS;
  }
  PyObject *row = Py_BuildValue("(y#y#)", (const char *)id.data, (Py_ssize_t)id.len,
                               (const char *)receipt.data, (Py_ssize_t)receipt.len);
  if (row == NULL) return DML_OUT_OF_MEMORY;
  int result = PyList_Append(list->rows, row);
  Py_DECREF(row);
  if (result == 0) list->minimum_json += size;
  return result == 0 ? DML_OK : DML_OUT_OF_MEMORY;
}

static PyObject *txn_push_receipt_list(PyObject *self, PyObject *capsule) {
  txn_handle *handle = get_txn(capsule);
  if (handle == NULL) return NULL;
  PyObject *rows = PyList_New(0);
  if (rows == NULL) return NULL;
  dml_error error = {0};
  receipt_list_context context = {.rows = rows, .minimum_json = 9};
  dml_status status = dml_txn_push_receipt_list(handle->txn, append_push_receipt, &context, &error);
  if (status == DML_OK) return rows;
  Py_DECREF(rows);
  return PyErr_Occurred() ? NULL : raise_status(self, status, &error);
}

static PyObject *txn_push_receipt_delete_expected(PyObject *self, PyObject *args) {
  PyObject *capsule, *id_obj, *expected_obj;
  if (!PyArg_ParseTuple(args, "OOO:txn_push_receipt_delete_expected", &capsule, &id_obj, &expected_obj)) return NULL;
  txn_handle *handle = get_txn(capsule);
  dml_bytes id, expected;
  if (handle == NULL || !read_bytes(id_obj, &id) || !read_bytes(expected_obj, &expected)) return NULL;
  dml_error error = {0};
  dml_status status = dml_txn_push_receipt_delete_expected(handle->txn, id, expected, &error);
  if (status != DML_OK) return raise_status(self, status, &error);
  Py_RETURN_NONE;
}

static PyObject *object_decode(PyObject *self, PyObject *record) {
  dml_bytes packed;
  if (!read_bytes(record, &packed)) return NULL;
  object_handle *handle = PyMem_Malloc(sizeof(*handle));
  if (handle == NULL) return PyErr_NoMemory();
  /* A bytes subclass could refer back to the capsule, hiding a cycle from GC. */
  handle->packed = PyBytes_CheckExact(record) ? Py_NewRef(record) :
    PyBytes_FromStringAndSize((const char *)packed.data, (Py_ssize_t)packed.len);
  if (handle->packed == NULL) {
    PyMem_Free(handle);
    return NULL;
  }
  dml_error error = {0};
  const uint8_t *data = (const uint8_t *)PyBytes_AS_STRING(handle->packed);
  dml_status status = dml_object_decode(data, packed.len, &handle->view, &error);
  if (status != DML_OK) {
    Py_DECREF(handle->packed);
    PyMem_Free(handle);
    return raise_status(self, status, &error);
  }
  PyObject *capsule = PyCapsule_New(handle, VIEW_CAPSULE, destroy_view);
  if (capsule == NULL) {
    Py_DECREF(handle->packed);
    PyMem_Free(handle);
    return NULL;
  }
  PyObject *reference = id_bytes(&handle->view.reference);
  PyObject *count = PyLong_FromSize_t(handle->view.count);
  PyObject *result = NULL;
  if (reference != NULL && count != NULL) result = PyTuple_Pack(3, capsule, reference, count);
  Py_XDECREF(count);
  Py_XDECREF(reference);
  Py_DECREF(capsule);
  return result;
}

static PyObject *object_view_parent(PyObject *self, PyObject *args) {
  PyObject *capsule;
  Py_ssize_t index;
  if (!PyArg_ParseTuple(args, "On", &capsule, &index)) return NULL;
  object_handle *handle = get_handle(capsule, VIEW_CAPSULE);
  if (handle == NULL) return NULL;
  if (index < 0) {
    PyErr_SetString(PyExc_ValueError, "parent index must be nonnegative");
    return NULL;
  }
  dml_object_id id;
  dml_error error = {0};
  dml_status status = dml_object_view_parent(&handle->view, (size_t)index, &id, &error);
  return status == DML_OK ? id_bytes(&id) : raise_status(self, status, &error);
}

#ifdef DML_PRIVATE_REPLAY
static PyObject *output_result(dml_status status, PyObject *output) {
  if (output == NULL) return NULL;
  return Py_BuildValue("(sN)", dml_status_name(status), output);
}

#endif

static PyObject *txn_export_record_file(PyObject *self, PyObject *args) {
  PyObject *owner, *id_obj, *path;
  int type;
  if (!PyArg_ParseTuple(args, "OiOO:txn_export_record_file", &owner, &type, &id_obj, &path)) return NULL;
  txn_handle *txn = get_txn(owner);
  dml_object_id id;
  if (txn == NULL || !read_id(id_obj, &id)) return NULL;
  PyObject *encoded_path = NULL;
  if (!PyUnicode_FSConverter(path, &encoded_path)) return NULL;
  dml_error error = {0};
  dml_status status = dml_txn_export_record_file(txn->txn, (dml_record_type)type, &id,
                                                PyBytes_AS_STRING(encoded_path), &error);
  Py_DECREF(encoded_path);
  if (status != DML_OK) return raise_status(self, status, &error);
  Py_RETURN_NONE;
}

static PyObject *txn_import_frames_file(PyObject *self, PyObject *args) {
  PyObject *owner, *path;
  if (!PyArg_ParseTuple(args, "OO:txn_import_frames_file", &owner, &path)) return NULL;
  txn_handle *txn = get_txn(owner);
  if (txn == NULL) return NULL;
  PyObject *encoded_path = NULL;
  if (!PyUnicode_FSConverter(path, &encoded_path)) return NULL;
  dml_error error = {0};
  dml_status status = dml_txn_import_frames_file(txn->txn,
                                                PyBytes_AS_STRING(encoded_path), &error);
  Py_DECREF(encoded_path);
  if (status != DML_OK) return raise_status(self, status, &error);
  Py_RETURN_NONE;
}

/* Disk transfer paths use the filesystem converter, like repo_open. The
 * return allocation precedes any filesystem/repository mutation. */
static PyObject *file_transfer(PyObject *self, PyObject *args, int operation) {
  PyObject *owner, *path, *scratch, *remote = NULL, *name = NULL;
  PyObject *expected = Py_None, *operation_id = NULL, *backend = NULL, *target = NULL;
  PyObject *force = Py_False, *now_obj = NULL, *ttl_obj = NULL;
  uint64_t now = 0, ttl = 0;
  if (operation == 0) {
    if (!PyArg_ParseTuple(args, "OOO", &owner, &path, &scratch)) return NULL;
  } else if (operation == 1) {
    if (!PyArg_ParseTuple(args, "OOOO", &owner, &path, &scratch, &name)) return NULL;
  } else if (operation == 2 || operation == 9) {
    if (!PyArg_ParseTuple(args, "OOOOO", &owner, &path, &scratch, &name, &expected)) return NULL;
  } else if (operation == 3) {
    if (!PyArg_ParseTuple(args, "OOOOOOOOO", &owner, &path, &scratch, &name, &expected,
        &operation_id, &force, &now_obj, &ttl_obj)) return NULL;
  } else if (operation == 5) {
    if (!PyArg_ParseTuple(args, "OOOOOOO", &owner, &path, &scratch, &name, &operation_id,
        &now_obj, &ttl_obj)) return NULL;
  } else if (operation == 7 || operation == 8) {
    if (!PyArg_ParseTuple(args, "OOOOOOOO", &owner, &path, &scratch, &remote, &name, &expected, &backend, &target)) return NULL;
  } else {
    if (!PyArg_ParseTuple(args, "OOOOOO", &owner, &path, &scratch, &remote, &name, &expected)) return NULL;
  }
  repo_handle *repo = get_repo(owner);
  if (repo == NULL || !read_force(force) ||
      (now_obj != NULL && (!read_epoch(now_obj, &now) || !read_epoch(ttl_obj, &ttl)))) return NULL;
  dml_object_id guard, root;
  dml_bytes head = {0}, label, id, expected_backend, expected_target;
  if (repo == NULL || (name != NULL && !read_bytes(name, &head)) ||
      (backend != NULL && !read_bytes(backend, &expected_backend)) ||
      (target != NULL && !read_bytes(target, &expected_target)) ||
      (remote != NULL && !read_bytes(remote, &label)) ||
      (operation_id != NULL && !read_bytes(operation_id, &id)) ||
      (expected != Py_None && !read_id(expected, &guard))) return NULL;
  PyObject *encoded_path = NULL, *encoded_scratch = NULL;
  if (!PyUnicode_FSConverter(path, &encoded_path) || !PyUnicode_FSConverter(scratch, &encoded_scratch)) {
    Py_XDECREF(encoded_path); return NULL;
  }
  PyObject *result = PyBytes_FromStringAndSize(NULL, sizeof(root.bytes));
  if (result == NULL) { Py_DECREF(encoded_path); Py_DECREF(encoded_scratch); return NULL; }
  const char *p = PyBytes_AS_STRING(encoded_path), *s = PyBytes_AS_STRING(encoded_scratch);
  dml_error error = {0}; dml_status status;
  const dml_object_id *g = expected == Py_None ? NULL : &guard;
#ifdef DML_PRIVATE_REPLAY
  memset(root.bytes, 0xa5, sizeof(root.bytes));
#endif
  if (operation == 0) status = dml_repo_import_file(repo->repo, p, s, &root, &error);
  else if (operation == 1) status = dml_repo_import_file_staged(repo->repo, p, s, head, &root, &error);
  else if (operation == 2) status = dml_repo_import_file_expected(repo->repo, p, s, head, g, &root, &error);
  else if (operation == 3) status = dml_repo_import_incremental_file_expected_receipt(repo->repo, p, s, head, g, id,
                                                                                  force == Py_True, now, ttl, &root, &error);
  else if (operation == 4) status = dml_repo_import_file_tracking(repo->repo, p, s, label, head, g, &root, &error);
  else if (operation == 5) status = dml_repo_import_incremental_file_tag_receipt(repo->repo, p, s, head, id, now, ttl, &root, &error);
  else if (operation == 6) status = dml_repo_import_file_tracking_tag(repo->repo, p, s, label, head, g, &root, &error);
  else if (operation == 7) status = dml_repo_import_file_tracking_remote_expected(repo->repo, p, s, label, head, g,
                                                                              expected_backend, expected_target, &root, &error);
  else if (operation == 8) status = dml_repo_import_file_tracking_tag_remote_expected(repo->repo, p, s, label, head, g,
                                                                  expected_backend, expected_target, &root, &error);
  else status = dml_repo_import_file_expected_force(repo->repo, p, s, head, g, &root, &error);
  Py_DECREF(encoded_path); Py_DECREF(encoded_scratch);
#ifdef DML_PRIVATE_REPLAY
  (void)self;
  Py_DECREF(result);
  return output_result(status, id_bytes(&root));
#else
  if (status != DML_OK) { Py_DECREF(result); return raise_status(self, status, &error); }
  memcpy(PyBytes_AS_STRING(result), root.bytes, sizeof(root.bytes));
  return result;
#endif
}
static PyObject *repo_import_file(PyObject *self, PyObject *args) { return file_transfer(self, args, 0); }
static PyObject *repo_import_file_staged(PyObject *self, PyObject *args) { return file_transfer(self, args, 1); }
static PyObject *repo_import_file_expected(PyObject *self, PyObject *args) { return file_transfer(self, args, 2); }
static PyObject *repo_import_file_expected_force(PyObject *self, PyObject *args) { return file_transfer(self, args, 9); }
static PyObject *repo_import_incremental_file_expected_receipt(PyObject *self, PyObject *args) { return file_transfer(self, args, 3); }
static PyObject *repo_import_file_tracking(PyObject *self, PyObject *args) { return file_transfer(self, args, 4); }
static PyObject *repo_import_incremental_file_tag_receipt(PyObject *self, PyObject *args) { return file_transfer(self, args, 5); }
static PyObject *repo_import_file_tracking_tag(PyObject *self, PyObject *args) { return file_transfer(self, args, 6); }
static PyObject *repo_import_file_tracking_remote_expected(PyObject *self, PyObject *args) { return file_transfer(self, args, 7); }
static PyObject *repo_import_file_tracking_tag_remote_expected(PyObject *self, PyObject *args) { return file_transfer(self, args, 8); }
static PyObject *lookup_file_push_receipt(PyObject *self, PyObject *args, bool tag) {
  PyObject *owner, *operation, *name, *expected = Py_None, *root, *hash, *force = Py_False;
  if (tag) {
    if (!PyArg_ParseTuple(args, "OOOOO", &owner, &operation, &name, &root, &hash)) return NULL;
  } else if (!PyArg_ParseTuple(args, "OOOOOOO", &owner, &operation, &name, &expected, &root, &hash, &force)) return NULL;
  if (!read_force(force)) return NULL;
  repo_handle *repo = get_repo(owner); dml_object_id guard, selected, result;
  dml_bytes id, head, digest;
  if (repo == NULL || !read_bytes(operation, &id) || !read_bytes(name, &head) ||
      (expected != Py_None && !read_id(expected, &guard)) || !read_id(root, &selected) || !read_bytes(hash, &digest)) return NULL;
  dml_error error = {0};
#ifdef DML_PRIVATE_REPLAY
  memset(result.bytes, 0xa5, sizeof(result.bytes));
#endif
  dml_status status = tag ? dml_repo_lookup_incremental_file_tag_push_receipt(repo->repo, id, head,
    &selected, digest, &result, &error) : dml_repo_lookup_incremental_file_push_receipt(repo->repo, id, head,
    expected == Py_None ? NULL : &guard, &selected, digest, force == Py_True, &result, &error);
#ifdef DML_PRIVATE_REPLAY
  (void)self;
  return output_result(status, id_bytes(&result));
#else
  return status == DML_OK ? id_bytes(&result) : raise_status(self, status, &error);
#endif
}

static PyObject *repo_lookup_incremental_file_push_receipt(PyObject *self, PyObject *args) {
  return lookup_file_push_receipt(self, args, false);
}
static PyObject *repo_lookup_incremental_file_tag_push_receipt(PyObject *self, PyObject *args) {
  return lookup_file_push_receipt(self, args, true);
}

static int batch_hex_id(PyObject *obj, dml_object_id *id) {
  if (!PyUnicode_CheckExact(obj)) {
    PyErr_SetString(PyExc_TypeError, "batch ID must be lowercase hexadecimal text or None"); return 0;
  }
  Py_ssize_t n; const char *hex = PyUnicode_AsUTF8AndSize(obj, &n);
  if (hex == NULL) return 0;
  if (n != 32) { PyErr_SetString(PyExc_ValueError, "batch ID must have 32 lowercase hexadecimal characters"); return 0; }
  for (Py_ssize_t i = 0; i < n; ++i)
    if (!((hex[i] >= '0' && hex[i] <= '9') || (hex[i] >= 'a' && hex[i] <= 'f'))) {
      PyErr_SetString(PyExc_ValueError, "batch ID must be lowercase hexadecimal"); return 0;
    }
  return dml_object_id_parse(hex, (size_t)n, id, NULL) == DML_OK;
}
static int read_batch(PyObject *rows, dml_ref_update updates[DML_REF_BATCH_MAX],
    dml_object_id expected[DML_REF_BATCH_MAX], dml_object_id targets[DML_REF_BATCH_MAX], size_t *count) {
  if (!PyList_CheckExact(rows) && !PyTuple_CheckExact(rows)) {
    PyErr_SetString(PyExc_TypeError, "batch updates must be a list or tuple"); return 0;
  }
  Py_ssize_t n = PySequence_Size(rows);
  if (n > DML_REF_BATCH_MAX) { PyErr_SetString(PyExc_ValueError, "batch exceeds 256 updates"); return 0; }
  *count = (size_t)n;
  for (Py_ssize_t i = 0; i < n; ++i) {
    PyObject *row = PyList_CheckExact(rows) ? PyList_GET_ITEM(rows, i) : PyTuple_GET_ITEM(rows, i);
    if (!PyDict_CheckExact(row) || PyDict_Size(row) != 5) {
      PyErr_SetString(PyExc_TypeError, "batch descriptor must contain kind, name, op, expected and target"); return 0;
    }
    PyObject *kind = PyDict_GetItemString(row, "kind"), *name = PyDict_GetItemString(row, "name");
    PyObject *op = PyDict_GetItemString(row, "op"), *guard = PyDict_GetItemString(row, "expected");
    PyObject *target = PyDict_GetItemString(row, "target");
    if (kind == NULL || name == NULL || op == NULL || guard == NULL || target == NULL ||
        !PyUnicode_CheckExact(kind) || !PyUnicode_CheckExact(name) || !PyUnicode_CheckExact(op)) {
      PyErr_SetString(PyExc_TypeError, "batch kind/name/op must be text and all fields required"); return 0;
    }
    const char *k = PyUnicode_AsUTF8(kind), *o = PyUnicode_AsUTF8(op); Py_ssize_t length;
    const char *text = PyUnicode_AsUTF8AndSize(name, &length);
    if (k == NULL || o == NULL || text == NULL) return 0;
    int kind_index = PyUnicode_CompareWithASCIIString(kind, "head") == 0 ? 0 :
      PyUnicode_CompareWithASCIIString(kind, "tag") == 0 ? 1 : -1;
    int op_index = PyUnicode_CompareWithASCIIString(op, "put") == 0 ? 0 :
      PyUnicode_CompareWithASCIIString(op, "force_put") == 0 ? 1 :
      PyUnicode_CompareWithASCIIString(op, "delete") == 0 ? 2 : -1;
    if (kind_index < 0 || op_index < 0) { PyErr_SetString(PyExc_ValueError, "unknown batch kind or op"); return 0; }
    updates[i] = (dml_ref_update){.kind = (dml_ref_kind)kind_index,
      .name = {(const uint8_t *)text, (size_t)length}, .op = (dml_ref_update_op)op_index};
    if (guard != Py_None) { if (!batch_hex_id(guard, &expected[i])) return 0; updates[i].expected = &expected[i]; }
    if (target != Py_None) { if (!batch_hex_id(target, &targets[i])) return 0; updates[i].target = &targets[i]; }
  }
  return 1;
}
/* Receipt projections copy all borrowed cursor fields while the input/view are
 * alive. No Python offset parser or digest reconstruction is involved. */
static PyObject *receipt_hex(const uint8_t *bytes, size_t size) {
  static const char hex[] = "0123456789abcdef";
  char text[512];
  if (size <= sizeof(text) / 2) {
    for (size_t i = 0; i < size; ++i) {
      text[2 * i] = hex[bytes[i] >> 4]; text[2 * i + 1] = hex[bytes[i] & 15];
    }
    return PyUnicode_FromStringAndSize(text, (Py_ssize_t)(size * 2));
  }
  PyObject *raw = PyBytes_FromStringAndSize((const char *)bytes, (Py_ssize_t)size);
  if (raw == NULL) return NULL;
  PyObject *result = PyObject_CallMethod(raw, "hex", NULL);
  Py_DECREF(raw);
  return result;
}
static PyObject *receipt_projection(PyObject *self, dml_bytes bytes, const dml_bytes *operation_id) {
  dml_push_receipt_view *view = NULL; dml_push_receipt_info info = {0}; dml_error error = {0};
  dml_status status = dml_push_receipt_view_open(bytes, &view, &error);
  if (status == DML_OK) status = dml_push_receipt_view_info(view, &info, &error);
  if (status != DML_OK) { dml_push_receipt_view_close(&view); return raise_status(self, status, &error); }
  PyObject *updates = PyList_New(0), *roots = PyList_New(0), *result = NULL;
  PyObject *updates_hash = NULL, *stream_hash = NULL, *token = NULL, *name = NULL;
  if (updates == NULL || roots == NULL) goto done;
  size_t position = 0;
  for (size_t i = 0; i < info.update_count; ++i) {
    dml_push_receipt_update row = {0}; bool found = false;
    status = dml_push_receipt_view_next(view, &position, &row, &found, &error);
    if (status != DML_OK) { raise_status(self, status, &error); goto done; }
    if (!found) { PyErr_SetString(PyExc_RuntimeError, "validated receipt cursor ended early"); goto done; }
    PyObject *expected = row.expected_present ? receipt_hex(row.expected.bytes, 16) : Py_NewRef(Py_None);
    PyObject *target = row.target_present ? receipt_hex(row.target.bytes, 16) : Py_NewRef(Py_None);
    if (expected == NULL || target == NULL) { Py_XDECREF(expected); Py_XDECREF(target); goto done; }
    PyObject *item = Py_BuildValue("{s:s,s:s#,s:s,s:O,s:O}", "kind", row.kind == DML_REF_HEAD ? "head" : "tag",
      "name", (const char *)row.name.data, (Py_ssize_t)row.name.len,
      "op", row.op == DML_REF_PUT ? "put" : row.op == DML_REF_FORCE_PUT ? "force_put" : "delete",
      "expected", expected, "target", target);
    Py_DECREF(expected); Py_DECREF(target);
    if (item == NULL) goto done;
    int added = PyList_Append(updates, item); Py_DECREF(item);
    if (added < 0) goto done;
  }
  for (size_t i = 0; i < info.root_count; ++i) {
    PyObject *id = receipt_hex(info.roots[i].bytes, 16);
    if (id == NULL) goto done;
    int added = PyList_Append(roots, id); Py_DECREF(id);
    if (added < 0) goto done;
  }
  updates_hash = receipt_hex(info.updates_sha256, 32);
  if (updates_hash == NULL) goto done;
  if (operation_id == NULL) {
    result = Py_BuildValue("{s:O,s:O,s:O}", "updates", updates, "updates_sha256", updates_hash, "roots", roots);
  } else {
    stream_hash = receipt_hex(info.stream_sha256, 32); token = receipt_hex(bytes.data, bytes.len);
    name = PyUnicode_DecodeASCII((const char *)operation_id->data, (Py_ssize_t)operation_id->len, NULL);
    if (stream_hash == NULL || token == NULL || name == NULL) goto done;
    result = Py_BuildValue("{s:s,s:O,s:K,s:O,s:O,s:O,s:O,s:O}", "profile", "dml-push-receipt-v1",
      "operation_id", name, "created_at", (unsigned long long)info.created_at,
      "updates", updates, "updates_sha256", updates_hash, "roots", roots,
      "stream_sha256", stream_hash, "token", token);
  }
done:
  dml_push_receipt_view_close(&view);
  Py_XDECREF(updates); Py_XDECREF(roots); Py_XDECREF(updates_hash);
  Py_XDECREF(stream_hash); Py_XDECREF(token); Py_XDECREF(name);
  return result;
}
static PyObject *push_receipt_inspect(PyObject *self, PyObject *args) {
  PyObject *id_obj, *value_obj; dml_bytes id, value;
  if (!PyArg_ParseTuple(args, "OO:push_receipt_inspect", &id_obj, &value_obj) ||
      !read_bytes(id_obj, &id) || !read_bytes(value_obj, &value)) return NULL;
  dml_error error = {0}; dml_status status = dml_name_validate(id, &error);
  if (status != DML_OK) return raise_status(self, status, &error);
  if (value.len > (512u << 10) / 2) {
    PyErr_SetString(PyExc_ValueError, "receipt token exceeds 512 KiB hexadecimal bound"); return NULL;
  }
  return receipt_projection(self, value, &id);
}
static PyObject *ref_updates_inspect(PyObject *self, PyObject *rows) {
  dml_ref_update updates[DML_REF_BATCH_MAX];
  dml_object_id expected[DML_REF_BATCH_MAX], targets[DML_REF_BATCH_MAX]; size_t count;
  if (!read_batch(rows, updates, expected, targets, &count)) return NULL;
  uint8_t digest[32] = {0}; dml_buffer bytes = {0}; dml_error error = {0};
  dml_status status = dml_push_receipt_encode(updates, count, (dml_bytes){digest, sizeof(digest)}, 0, &bytes, &error);
  if (status != DML_OK) return raise_status(self, status, &error);
  PyObject *result = receipt_projection(self, (dml_bytes){bytes.data, bytes.len}, NULL);
  dml_buffer_free(&bytes);
  return result;
}
static PyObject *ref_updates_digest(PyObject *self, PyObject *rows) {
  dml_ref_update updates[DML_REF_BATCH_MAX];
  dml_object_id expected[DML_REF_BATCH_MAX], targets[DML_REF_BATCH_MAX]; size_t count;
  if (!read_batch(rows, updates, expected, targets, &count)) return NULL;
  uint8_t digest[32]; dml_error error = {0};
  dml_status status = dml_ref_updates_digest(updates, count, digest, &error);
  if (status != DML_OK) return raise_status(self, status, &error);
  return PyBytes_FromStringAndSize((const char *)digest, sizeof(digest));
}
static PyObject *batch_transfer(PyObject *self, PyObject *args, int operation) {
  PyObject *owner, *path = NULL, *scratch = NULL, *rows, *id = NULL;
  PyObject *remote = NULL, *backend = NULL, *target = NULL, *hash = NULL, *now_obj = NULL, *ttl_obj = NULL;
  if (operation == 0) {
    if (!PyArg_ParseTuple(args, "OOOOOO|O:repo_apply_batch_file_receipt", &owner, &path, &scratch,
        &rows, &id, &now_obj, &ttl_obj)) return NULL;
  } else if (operation == 1) {
    if (!PyArg_ParseTuple(args, "OOOO:repo_lookup_batch_push_receipt", &owner, &id, &rows, &hash)) return NULL;
  } else if (!PyArg_ParseTuple(args, "OOOOOOO:repo_import_file_tracking_batch_remote_expected",
      &owner, &path, &scratch, &remote, &rows, &backend, &target)) return NULL;
  dml_ref_update updates[DML_REF_BATCH_MAX];
  dml_object_id expected[DML_REF_BATCH_MAX], targets[DML_REF_BATCH_MAX]; size_t count;
  dml_bytes operation_id = {0}, label = {0}, expected_backend = {0}, expected_target = {0}, digest = {0};
  uint64_t now = 0, ttl = 0;
  if ((id != NULL && !read_bytes(id, &operation_id)) ||
      (remote != NULL && !read_bytes(remote, &label)) ||
      (backend != NULL && !read_bytes(backend, &expected_backend)) ||
      (target != NULL && !read_bytes(target, &expected_target)) ||
      (hash != NULL && !read_bytes(hash, &digest)) ||
      (now_obj != NULL && !read_epoch(now_obj, &now)) ||
      (ttl_obj != NULL && !read_epoch(ttl_obj, &ttl))) return NULL;
  PyObject *encoded_path = NULL, *encoded_scratch = NULL;
  if (path != NULL && (!PyUnicode_FSConverter(path, &encoded_path) ||
      !PyUnicode_FSConverter(scratch, &encoded_scratch))) {
    Py_XDECREF(encoded_path); return NULL;
  }
  /* __fspath__ may execute arbitrary Python and mutate nested descriptors or
   * close the repository. Borrow descriptor bytes only AFTER both conversions,
   * then revalidate the handle immediately before native IO. */
  if (!read_batch(rows, updates, expected, targets, &count)) {
    Py_XDECREF(encoded_path); Py_XDECREF(encoded_scratch); return NULL;
  }
  repo_handle *repo = get_repo(owner);
  if (repo == NULL) { Py_XDECREF(encoded_path); Py_XDECREF(encoded_scratch); return NULL; }
  dml_error error = {0}; dml_status status;
  if (operation == 0) status = dml_repo_apply_batch_file_receipt(repo->repo,
    PyBytes_AS_STRING(encoded_path), PyBytes_AS_STRING(encoded_scratch), updates, count, operation_id, now, ttl, &error);
  else if (operation == 1) status = dml_repo_lookup_batch_push_receipt(repo->repo, operation_id, updates, count, digest, &error);
  else status = dml_repo_import_file_tracking_batch_remote_expected(repo->repo,
    PyBytes_AS_STRING(encoded_path), PyBytes_AS_STRING(encoded_scratch), label, updates, count,
    expected_backend, expected_target, &error);
  Py_XDECREF(encoded_path); Py_XDECREF(encoded_scratch);
#ifdef DML_PRIVATE_REPLAY
  (void)self;
  return output_result(status, Py_NewRef(Py_None));
#else
  if (status != DML_OK) return raise_status(self, status, &error);
  Py_RETURN_NONE;
#endif
}
static PyObject *repo_apply_batch_file_receipt(PyObject *self, PyObject *args) { return batch_transfer(self, args, 0); }
static PyObject *repo_lookup_batch_push_receipt(PyObject *self, PyObject *args) { return batch_transfer(self, args, 1); }
static PyObject *repo_import_file_tracking_batch_remote_expected(PyObject *self, PyObject *args) { return batch_transfer(self, args, 2); }

static PyObject *repo_apply_tracking(PyObject *self, PyObject *args) {
  PyObject *capsule, *remote_obj, *tracking_name_obj, *tracking_obj, *name_obj, *head_obj;
  if (!PyArg_ParseTuple(args, "OOOOOO:repo_apply_tracking", &capsule, &remote_obj, &tracking_name_obj,
                        &tracking_obj, &name_obj, &head_obj)) return NULL;
  repo_handle *repo = get_repo(capsule);
  dml_bytes remote, tracking_name, name;
  dml_object_id tracking, head;
  if (repo == NULL || !read_bytes(remote_obj, &remote) || !read_bytes(tracking_name_obj, &tracking_name) ||
      !read_id(tracking_obj, &tracking) || !read_bytes(name_obj, &name) ||
      (head_obj != Py_None && !read_id(head_obj, &head))) return NULL;
  dml_error error = {0};
  dml_status status = dml_repo_apply_tracking(repo->repo, remote, tracking_name, &tracking, name,
                                               head_obj == Py_None ? NULL : &head, &error);
  if (status != DML_OK) return raise_status(self, status, &error);
  Py_RETURN_NONE;
}

static PyObject *txn_collect_garbage(PyObject *self, PyObject *capsule) {
  txn_handle *handle = get_txn(capsule);
  if (handle == NULL) return NULL;
  size_t removed = 123456789; /* Sentinel observed by private replay on failure. */
  dml_error error = {0};
  dml_status status = dml_txn_collect_garbage(handle->txn, &removed, &error);
#ifdef DML_PRIVATE_REPLAY
  (void)self;
  return output_result(status, PyLong_FromSize_t(removed));
#else
  return status == DML_OK ? PyLong_FromSize_t(removed) : raise_status(self, status, &error);
#endif
}

static PyObject *txn_push_receipt_prune_older_than(PyObject *self, PyObject *args) {
  PyObject *owner, *cutoff_obj;
  if (!PyArg_ParseTuple(args, "OO:txn_push_receipt_prune_older_than", &owner, &cutoff_obj)) return NULL;
  txn_handle *handle = get_txn(owner); uint64_t cutoff;
  if (handle == NULL || !read_epoch(cutoff_obj, &cutoff)) return NULL;
  size_t removed = 123456789;
  dml_error error = {0};
  dml_status status = dml_txn_push_receipt_prune_older_than(handle->txn, cutoff, &removed, &error);
#ifdef DML_PRIVATE_REPLAY
  (void)self;
  return output_result(status, PyLong_FromSize_t(removed));
#else
  return status == DML_OK ? PyLong_FromSize_t(removed) : raise_status(self, status, &error);
#endif
}

static PyObject *txn_get_datum(PyObject *self, PyObject *args) {
  PyObject *capsule, *id_obj;
  if (!PyArg_ParseTuple(args, "OO", &capsule, &id_obj)) return NULL;
  txn_handle *handle = get_txn(capsule);
  dml_object_id id;
  if (handle == NULL || !read_id(id_obj, &id)) return NULL;
  dml_buffer packed = {0};
  dml_error error = {0};
  dml_status status = dml_txn_get_datum(handle->txn, &id, &packed, &error);
  return status == DML_OK ? take_buffer(&packed) : raise_status(self, status, &error);
}

static PyObject *name_validate(PyObject *self, PyObject *name) {
  dml_bytes bytes;
  if (!read_bytes(name, &bytes)) return NULL;
  dml_error error = {0};
  dml_status status = dml_name_validate(bytes, &error);
  if (status != DML_OK) return raise_status(self, status, &error);
  Py_RETURN_NONE;
}

static PyObject *record_dependencies(PyObject *self, PyObject *record) {
  dml_bytes packed;
  if (!read_bytes(record, &packed)) return NULL;
  dml_dependency_cursor *cursor = NULL;
  dml_error error = {0};
  dml_status status = dml_dependencies_open(packed, &cursor, &error);
  if (status != DML_OK) return raise_status(self, status, &error);
  /* The argument keeps immutable bytes alive until all copied IDs are owned by
   * Python. No native cursor or borrowed view escapes this call. */
  PyObject *members = PyList_New(0);
  if (members == NULL) {
    dml_dependencies_close(cursor);
    return NULL;
  }
  for (;;) {
    bool has_value;
    dml_record_type kind;
    dml_object_id id;
    status = dml_dependencies_next(cursor, &has_value, &kind, &id, &error);
    if (status != DML_OK || !has_value) break;
    PyObject *member = Py_BuildValue("(iy#)", (int)kind, (const char *)id.bytes,
                                    (Py_ssize_t)sizeof(id.bytes));
    if (member == NULL || PyList_Append(members, member) < 0) {
      Py_XDECREF(member);
      Py_DECREF(members);
      dml_dependencies_close(cursor);
      return NULL;
    }
    Py_DECREF(member);
  }
  dml_dependencies_close(cursor);
  if (status != DML_OK) {
    Py_DECREF(members);
    return raise_status(self, status, &error);
  }
  PyObject *result = PyList_AsTuple(members);
  Py_DECREF(members);
  return result;
}

static PyObject *datum_id(PyObject *self, PyObject *record) {
  dml_bytes packed;
  if (!read_bytes(record, &packed)) return NULL;
  dml_object_id id;
  dml_error error = {0};
  dml_status status = dml_datum_id(packed.data, packed.len, &id, &error);
  return status == DML_OK ? id_bytes(&id) : raise_status(self, status, &error);
}

static PyObject *datum_decode(PyObject *self, PyObject *record) {
  dml_bytes packed;
  if (!read_bytes(record, &packed)) return NULL;
  dml_datum_view view;
  dml_error error = {0};
  dml_status status = dml_datum_decode(packed.data, packed.len, &view, &error);
  if (status != DML_OK) return raise_status(self, status, &error);
  return Py_BuildValue("(y#i)", (const char *)view.payload, (Py_ssize_t)view.payload_len, (int)view.kind);
}

static PyObject *datum_member(PyObject *self, const dml_datum_view *view, size_t index) {
  dml_error error = {0};
  if (view->kind == DML_DATUM_LIST || view->kind == DML_DATUM_SET || view->kind == DML_DATUM_MULTISET || view->kind == DML_DATUM_ERROR) {
    dml_object_id id;
    dml_status status = dml_datum_view_id(view, index, &id, &error);
    return status == DML_OK ? id_bytes(&id) : raise_status(self, status, &error);
  }
  dml_datum_map_entry entry;
  dml_status status = dml_datum_view_map_entry(view, index, &entry, &error);
  if (status != DML_OK) return raise_status(self, status, &error);
  return Py_BuildValue("(y#y#)", (const char *)entry.key.bytes, (Py_ssize_t)sizeof(entry.key.bytes),
                       (const char *)entry.value.bytes, (Py_ssize_t)sizeof(entry.value.bytes));
}

static PyObject *datum_members(PyObject *self, PyObject *record) {
  dml_bytes packed;
  if (!read_bytes(record, &packed)) return NULL;
  dml_datum_view view;
  dml_error error = {0};
  dml_status status = dml_datum_decode(packed.data, packed.len, &view, &error);
  if (status != DML_OK) return raise_status(self, status, &error);
  if (view.kind != DML_DATUM_LIST && view.kind != DML_DATUM_SET && view.kind != DML_DATUM_MULTISET && view.kind != DML_DATUM_MAP && view.kind != DML_DATUM_ERROR) {
    PyErr_SetString(PyExc_ValueError, "datum members require a LIST, SET, MULTISET, MAP or ERROR");
    return NULL;
  }
  /* Each validated member occupies bytes in the original Python bytes object. */
  PyObject *members = PyTuple_New((Py_ssize_t)view.count);
  if (members == NULL) return NULL;
  for (size_t i = 0; i < view.count; i++) {
    PyObject *member = datum_member(self, &view, i);
    if (member == NULL) {
      Py_DECREF(members);
      return NULL;
    }
    PyTuple_SET_ITEM(members, (Py_ssize_t)i, member);
  }
  return members;
}

static PyObject *txn_lookup_node(PyObject *self, PyObject *args) {
  PyObject *capsule, *id_obj, *name_obj;
  if (!PyArg_ParseTuple(args, "OOO", &capsule, &id_obj, &name_obj)) return NULL;
  txn_handle *handle = get_txn(capsule);
  dml_object_id dag, node;
  dml_bytes name;
  if (handle == NULL || !read_id(id_obj, &dag) || !read_bytes(name_obj, &name)) return NULL;
  dml_error error = {0};
  dml_status status = dml_txn_lookup_node(handle->txn, &dag, name, &node, &error);
  return status == DML_OK ? id_bytes(&node) : raise_status(self, status, &error);
}

static PyObject *object_view_entry(PyObject *self, PyObject *args) {
  PyObject *capsule;
  Py_ssize_t index;
  if (!PyArg_ParseTuple(args, "On", &capsule, &index)) return NULL;
  object_handle *handle = get_handle(capsule, VIEW_CAPSULE);
  if (handle == NULL) return NULL;
  if (index < 0) {
    PyErr_SetString(PyExc_ValueError, "tree index must be nonnegative");
    return NULL;
  }
  dml_tree_entry entry;
  dml_error error = {0};
  dml_status status = dml_object_view_entry(&handle->view, (size_t)index, &entry, &error);
  if (status != DML_OK) return raise_status(self, status, &error);
  return Py_BuildValue("(y#y#)", (const char *)entry.dag.bytes, (Py_ssize_t)sizeof(entry.dag.bytes),
                       (const char *)entry.name.data, (Py_ssize_t)entry.name.len);
}

static PyObject *object_view_binding(PyObject *self, PyObject *args) {
  PyObject *capsule;
  Py_ssize_t index;
  if (!PyArg_ParseTuple(args, "On:object_view_binding", &capsule, &index)) return NULL;
  object_handle *handle = get_handle(capsule, VIEW_CAPSULE);
  if (handle == NULL) return NULL;
  if (index < 0) {
    PyErr_SetString(PyExc_ValueError, "DAG index must be nonnegative");
    return NULL;
  }
  dml_dag_binding binding;
  dml_error error = {0};
  dml_status status = dml_object_view_binding(&handle->view, (size_t)index, &binding, &error);
  if (status != DML_OK) return raise_status(self, status, &error);
  return Py_BuildValue("(y#y#)", (const char *)binding.node.bytes, (Py_ssize_t)sizeof(binding.node.bytes),
                       (const char *)binding.name.data, (Py_ssize_t)binding.name.len);
}

static PyObject *object_view_info(PyObject *self, PyObject *capsule) {
  (void)self;
  object_handle *handle = get_handle(capsule, VIEW_CAPSULE);
  if (handle == NULL) return NULL;
  return Py_BuildValue("(iI)", (int)handle->view.type, (unsigned int)handle->view.node_kind);
}

typedef struct {
  PyObject *visited;
  bool failed;
} integrity_visitor;

static void observe_unreachable(void *context, dml_record_type type, const dml_object_id *id) {
  integrity_visitor *visitor = context;
  if (visitor->failed) return;
  PyObject *item = Py_BuildValue("(iN)", (int)type, id_bytes(id));
  visitor->failed = item == NULL || PyList_Append(visitor->visited, item) < 0;
  Py_XDECREF(item);
}

static PyObject *txn_check_integrity(PyObject *self, PyObject *args) {
  PyObject *capsule, *include = Py_False;
  if (!PyArg_ParseTuple(args, "O|O:txn_check_integrity", &capsule, &include)) return NULL;
  txn_handle *handle = get_txn(capsule);
  if (handle == NULL) return NULL;
  if (!PyBool_Check(include)) {
    PyErr_SetString(PyExc_TypeError, "include_unreachable must be a bool");
    return NULL;
  }
#ifdef DML_PRIVATE_REPLAY
  /* Preserve the private runner's original all-observations result. */
  include = Py_True;
#endif
  integrity_visitor visitor = {0};
  if (include == Py_True) {
    visitor.visited = PyList_New(0);
    if (visitor.visited == NULL) return NULL;
  }
  dml_repo_integrity report;
  dml_error error = {0};
  dml_status status = dml_txn_check_integrity(handle->txn, &report,
    include == Py_True ? observe_unreachable : NULL, &visitor, &error);
  if (status != DML_OK || visitor.failed) {
    Py_XDECREF(visitor.visited);
    return visitor.failed ? NULL : raise_status(self, status, &error);
  }
#ifdef DML_PRIVATE_REPLAY
  return Py_BuildValue("((KKKKKKKKK)N)", (unsigned long long)report.refs,
                       (unsigned long long)report.broken_refs, (unsigned long long)report.invalid_entries,
                       (unsigned long long)report.invalid_objects, (unsigned long long)report.reachable_objects,
                       (unsigned long long)report.broken_reachable_edges,
                       (unsigned long long)report.broken_unreachable_edges,
                       (unsigned long long)report.intact_unreachable_objects,
                       (unsigned long long)report.broken_unreachable_objects, visitor.visited);
#else
  PyObject *result = Py_BuildValue("{sK,sK,sK,sK,sK,sK,sK,sK,sK}",
    "refs", (unsigned long long)report.refs,
    "broken_refs", (unsigned long long)report.broken_refs,
    "invalid_entries", (unsigned long long)report.invalid_entries,
    "invalid_objects", (unsigned long long)report.invalid_objects,
    "reachable_objects", (unsigned long long)report.reachable_objects,
    "broken_reachable_edges", (unsigned long long)report.broken_reachable_edges,
    "broken_unreachable_edges", (unsigned long long)report.broken_unreachable_edges,
    "intact_unreachable_objects", (unsigned long long)report.intact_unreachable_objects,
    "broken_unreachable_objects", (unsigned long long)report.broken_unreachable_objects);
  if (result == NULL) {
    Py_XDECREF(visitor.visited);
    return NULL;
  }
  return include == Py_True ? Py_BuildValue("(NN)", result, visitor.visited) : result;
#endif
}

static PyMethodDef methods[] = {
  {"repo_open", repo_open, METH_VARARGS, NULL},
  {"repo_close", repo_close, METH_O, NULL},
  {"repo_schema", repo_schema, METH_O, NULL},
  {"repo_open_readonly", repo_open_readonly, METH_O, NULL},
  {"repo_compact", repo_compact, METH_VARARGS, NULL},
  {"txn_stats", txn_stats, METH_O, NULL},
  {"uri_canonicalize", uri_canonicalize, METH_O, NULL},
  {"txn_begin", txn_begin, METH_VARARGS, NULL},
  {"txn_commit", txn_commit, METH_O, NULL},
  {"txn_abort", txn_abort, METH_O, NULL},
  {"datum_encode", datum_encode, METH_VARARGS, NULL},
  {"object_encode", object_encode, METH_VARARGS, NULL},
  {"txn_put_datum", txn_put_datum, METH_VARARGS, NULL},
  {"txn_put_object", txn_put_object, METH_VARARGS, NULL},
  {"txn_get_object", txn_get_object, METH_VARARGS, NULL},
  {"history_open", history_open, METH_VARARGS, NULL},
  {"history_next", history_next, METH_O, NULL},
  {"history_close", history_close, METH_O, NULL},
  {"txn_index_create", txn_index_create, METH_VARARGS, NULL},
  {"txn_index_update", txn_index_update, METH_VARARGS, NULL},
  {"txn_index_get", txn_index_get, METH_VARARGS, NULL},
  {"txn_index_list", txn_index_list, METH_O, NULL},
  {"txn_index_delete_expected", txn_index_delete_expected, METH_VARARGS, NULL},
  {"txn_tag_create", txn_tag_create, METH_VARARGS, NULL},
  {"txn_tag_get", txn_tag_get, METH_VARARGS, NULL},
  {"txn_tag_list", txn_tag_list, METH_O, NULL},
  {"txn_tag_delete_expected", txn_tag_delete_expected, METH_VARARGS, NULL},
  {"txn_ref_read_raw", txn_ref_read_raw, METH_VARARGS, NULL},
  {"txn_ref_check_expected", txn_ref_check_expected, METH_VARARGS, NULL},
  {"txn_ref_update_expected", txn_ref_update_expected, METH_VARARGS, NULL},
  {"txn_remote_apply_expected", txn_remote_apply_expected, METH_VARARGS, NULL},
  {"txn_ref_create", txn_ref_create, METH_VARARGS, NULL},
  {"txn_ref_update", txn_ref_update, METH_VARARGS, NULL},
  {"txn_ref_get", txn_ref_get, METH_VARARGS, NULL},
  {"txn_tracking_ref_get", txn_tracking_ref_get, METH_VARARGS, NULL},
  {"txn_ref_list", txn_ref_list, METH_O, NULL},
  {"txn_remote_create", txn_remote_create, METH_VARARGS, NULL},
  {"txn_remote_get", txn_remote_get, METH_VARARGS, NULL},
  {"txn_remote_list", txn_remote_list, METH_O, NULL},
  {"push_receipt_inspect", push_receipt_inspect, METH_VARARGS, NULL},
  {"ref_updates_inspect", ref_updates_inspect, METH_O, NULL},
  {"ref_updates_digest", ref_updates_digest, METH_O, NULL},
  {"txn_push_receipt_get", txn_push_receipt_get, METH_VARARGS, NULL},
  {"txn_push_receipt_list", txn_push_receipt_list, METH_O, NULL},
  {"txn_push_receipt_delete_expected", txn_push_receipt_delete_expected, METH_VARARGS, NULL},
  {"txn_push_receipt_prune_older_than", txn_push_receipt_prune_older_than, METH_VARARGS, NULL},
  {"txn_remote_delete_expected", txn_remote_delete_expected, METH_VARARGS, NULL},
  {"txn_tracking_ref_list", txn_tracking_ref_list, METH_VARARGS, NULL},
  {"txn_tracking_ref_delete_expected", txn_tracking_ref_delete_expected, METH_VARARGS, NULL},
  {"txn_tracking_ref_advance_expected", txn_tracking_ref_advance_expected, METH_VARARGS, NULL},
  {"txn_tracking_tag_get", txn_tracking_tag_get, METH_VARARGS, NULL},
  {"txn_tracking_tag_list", txn_tracking_tag_list, METH_VARARGS, NULL},
  {"txn_tracking_tag_delete_expected", txn_tracking_tag_delete_expected, METH_VARARGS, NULL},
  {"txn_tracking_tag_advance_expected", txn_tracking_tag_advance_expected, METH_VARARGS, NULL},
  {"object_decode", object_decode, METH_O, NULL},
  {"object_view_parent", object_view_parent, METH_VARARGS, NULL},
  {"object_view_entry", object_view_entry, METH_VARARGS, NULL},
  {"object_view_binding", object_view_binding, METH_VARARGS, NULL},
  {"object_view_info", object_view_info, METH_O, NULL},
  {"txn_ref_delete_expected", txn_ref_delete_expected, METH_VARARGS, NULL},
  {"txn_get_datum", txn_get_datum, METH_VARARGS, NULL},
  {"datum_decode", datum_decode, METH_O, NULL},
  {"datum_members", datum_members, METH_O, NULL},
  {"datum_id", datum_id, METH_O, NULL},
  {"name_validate", name_validate, METH_O, NULL},
  {"record_dependencies", record_dependencies, METH_O, NULL},
  {"txn_lookup_node", txn_lookup_node, METH_VARARGS, NULL},
  {"txn_export_record_file", txn_export_record_file, METH_VARARGS, NULL},
  {"txn_import_frames_file", txn_import_frames_file, METH_VARARGS, NULL},
  {"repo_import_incremental_file_expected_receipt", repo_import_incremental_file_expected_receipt, METH_VARARGS, NULL},
  {"repo_lookup_incremental_file_push_receipt", repo_lookup_incremental_file_push_receipt, METH_VARARGS, NULL},
  {"repo_import_file", repo_import_file, METH_VARARGS, NULL},
  {"repo_import_file_staged", repo_import_file_staged, METH_VARARGS, NULL},
  {"repo_import_file_expected", repo_import_file_expected, METH_VARARGS, NULL},
  {"repo_import_file_expected_force", repo_import_file_expected_force, METH_VARARGS, NULL},
  {"repo_import_file_tracking", repo_import_file_tracking, METH_VARARGS, NULL},
  {"repo_import_file_tracking_tag", repo_import_file_tracking_tag, METH_VARARGS, NULL},
  {"repo_import_file_tracking_remote_expected", repo_import_file_tracking_remote_expected, METH_VARARGS, NULL},
  {"repo_import_file_tracking_tag_remote_expected", repo_import_file_tracking_tag_remote_expected, METH_VARARGS, NULL},
  {"repo_import_incremental_file_tag_receipt", repo_import_incremental_file_tag_receipt, METH_VARARGS, NULL},
  {"repo_lookup_incremental_file_tag_push_receipt", repo_lookup_incremental_file_tag_push_receipt, METH_VARARGS, NULL},
  {"repo_apply_batch_file_receipt", repo_apply_batch_file_receipt, METH_VARARGS, NULL},
  {"repo_lookup_batch_push_receipt", repo_lookup_batch_push_receipt, METH_VARARGS, NULL},
  {"repo_import_file_tracking_batch_remote_expected", repo_import_file_tracking_batch_remote_expected, METH_VARARGS, NULL},
  {"repo_apply_tracking", repo_apply_tracking, METH_VARARGS, NULL},
  {"txn_collect_garbage", txn_collect_garbage, METH_O, NULL},
  {"txn_check_integrity", txn_check_integrity, METH_VARARGS, NULL},
#ifdef DML_PRIVATE_REPLAY
#endif
  {NULL, NULL, 0, NULL},
};

static int module_traverse(PyObject *self, visitproc visit, void *arg) {
  module_state *state = PyModule_GetState(self);
  Py_VISIT(state->error);
  return 0;
}

static int module_clear(PyObject *self) {
  module_state *state = PyModule_GetState(self);
  if (state != NULL) Py_CLEAR(state->error);
  return 0;
}

static void module_free(void *self) {
  module_clear(self);
}

static struct PyModuleDef module = {
  .m_base = PyModuleDef_HEAD_INIT,
  .m_name = MODULE_NAME,
  .m_doc = "Direct operations on the DML C core.",
  .m_size = sizeof(module_state),
  .m_methods = methods,
  .m_traverse = module_traverse,
  .m_clear = module_clear,
  .m_free = module_free,
};

PyMODINIT_FUNC MODULE_INIT(void) {
  if (PyInterpreterState_Get() != PyInterpreterState_Main()) {
    PyErr_SetString(PyExc_ImportError, "DML requires the main CPython interpreter");
    return NULL;
  }
  PyObject *self = PyModule_Create(&module);
  if (self == NULL) return NULL;
  module_state *state = PyModule_GetState(self);
  state->error = PyErr_NewException(MODULE_NAME ".Error", PyExc_RuntimeError, NULL);
  if (state->error == NULL || PyModule_AddObjectRef(self, "Error", state->error) < 0 ||
      PyModule_AddStringConstant(self, "VERSION", dml_version()) < 0 ||
      PyModule_AddIntConstant(self, "REMOTE_TARGET_MAX_SIZE", DML_REMOTE_TARGET_MAX_SIZE) < 0 ||
      PyModule_AddIntConstant(self, "REF_HEAD", DML_REF_HEAD) < 0 ||
      PyModule_AddIntConstant(self, "REF_TAG", DML_REF_TAG) < 0 ||
      PyModule_AddIntConstant(self, "REF_INDEX", DML_REF_INDEX) < 0 ||
      PyModule_AddIntConstant(self, "TRACKING_KEEP", DML_TRACKING_KEEP) < 0 ||
      PyModule_AddIntConstant(self, "TRACKING_PUT", DML_TRACKING_PUT) < 0 ||
      PyModule_AddIntConstant(self, "TRACKING_DELETE", DML_TRACKING_DELETE) < 0 ||
      PyModule_AddIntConstant(self, "TRACKING_UPDATE_MAX", DML_TRACKING_UPDATE_MAX) < 0 ||
      PyModule_AddIntConstant(self, "REMOTE_KEEP", DML_REMOTE_KEEP) < 0 ||
      PyModule_AddIntConstant(self, "REMOTE_REPLACE", DML_REMOTE_REPLACE) < 0 ||
      PyModule_AddIntConstant(self, "REMOTE_DELETE", DML_REMOTE_DELETE) < 0 ||
      PyModule_AddIntConstant(self, "TXN_READ", DML_TXN_READ) < 0 ||
      PyModule_AddIntConstant(self, "TXN_WRITE", DML_TXN_WRITE) < 0 ||
      PyModule_AddIntConstant(self, "DATUM_NULL", DML_DATUM_NULL) < 0 ||
      PyModule_AddIntConstant(self, "DATUM_BOOL", DML_DATUM_BOOL) < 0 ||
      PyModule_AddIntConstant(self, "DATUM_I64", DML_DATUM_I64) < 0 ||
      PyModule_AddIntConstant(self, "DATUM_F64", DML_DATUM_F64) < 0 ||
      PyModule_AddIntConstant(self, "DATUM_BYTES", DML_DATUM_BYTES) < 0 ||
      PyModule_AddIntConstant(self, "DATUM_STRING", DML_DATUM_STRING) < 0 ||
      PyModule_AddIntConstant(self, "DATUM_URI", DML_DATUM_URI) < 0 ||
      PyModule_AddIntConstant(self, "DATUM_LIST", DML_DATUM_LIST) < 0 ||
      PyModule_AddIntConstant(self, "DATUM_SET", DML_DATUM_SET) < 0 ||
      PyModule_AddIntConstant(self, "DATUM_MULTISET", DML_DATUM_MULTISET) < 0 ||
      PyModule_AddIntConstant(self, "DATUM_MAP", DML_DATUM_MAP) < 0 ||
      PyModule_AddIntConstant(self, "DATUM_ERROR", DML_DATUM_ERROR) < 0 ||
      PyModule_AddIntConstant(self, "REC_DATUM", DML_REC_DATUM) < 0 ||
      PyModule_AddIntConstant(self, "REC_NODE", DML_REC_NODE) < 0 ||
      PyModule_AddIntConstant(self, "REC_DAG", DML_REC_DAG) < 0 ||
      PyModule_AddIntConstant(self, "REC_TREE", DML_REC_TREE) < 0 ||
      PyModule_AddIntConstant(self, "REC_COMMIT", DML_REC_COMMIT) < 0 ||
      PyModule_AddIntConstant(self, "NODE_LITERAL", DML_NODE_LITERAL) < 0 ||
      PyModule_AddIntConstant(self, "NODE_SUBDAG", DML_NODE_SUBDAG) < 0 ||
      PyModule_AddIntConstant(self, "NODE_ERROR", DML_NODE_ERROR) < 0 ||
      dml_python_register_services(self) < 0 ||
      dml_python_register_structured(self) < 0 ||
      dml_python_register_operation(self) < 0 ||
      dml_python_register_admin(self) < 0 ||
      dml_python_register_endpoint(self) < 0 ||
      dml_python_register_sync(self) < 0 ||
      dml_python_register_cas(self) < 0 ||
      dml_python_register_calls(self) < 0 ||
      dml_python_register_transfer(self) < 0 ||
      dml_python_register_manifest(self) < 0) {
    Py_DECREF(self);
    return NULL;
  }
  return self;
}
