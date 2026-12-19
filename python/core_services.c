#define PY_SSIZE_T_CLEAN
#include "core_internal.h"
#include "dml/merge.h"
#include "dml/profile.h"
#include "dml/author.h"
#include <string.h>

#define MERGE_CAPSULE DML_PYTHON_MODULE_NAME ".merge_plan"

typedef struct {
  dml_merge_plan *plan;
  uint64_t owner_thread;
} merge_handle;

static merge_handle *get_merge(PyObject *owner) {
  if (!PyCapsule_IsValid(owner, MERGE_CAPSULE)) {
    PyErr_SetString(PyExc_TypeError, "expected a native merge plan handle");
    return NULL;
  }
  merge_handle *handle = PyCapsule_GetPointer(owner, MERGE_CAPSULE);
  if (handle->owner_thread != PyThreadState_GetID(PyThreadState_Get())) {
    PyErr_SetString(PyExc_RuntimeError, "DML handle must be used on its creating thread");
    return NULL;
  }
  return handle;
}

static void destroy_merge(PyObject *owner) {
  merge_handle *handle = PyCapsule_GetPointer(owner, MERGE_CAPSULE);
  dml_merge_plan_free(handle->plan);
  PyMem_Free(handle);
}

static PyObject *merge_plan(PyObject *self, PyObject *args) {
  PyObject *owner, *name_obj, *expected_obj, *theirs_obj, *ff_obj, *strict_obj;
  int kind;
  if (!PyArg_ParseTuple(args, "OiOOOOO:merge_plan", &owner, &kind, &name_obj,
      &expected_obj, &theirs_obj, &ff_obj, &strict_obj)) return NULL;
  dml_txn *txn;
  dml_bytes name;
  dml_ref_expected expected = {.present = expected_obj != Py_None};
  dml_object_id theirs;
  if (!dml_python_get_txn(owner, &txn) || !dml_python_read_bytes(name_obj, &name) ||
      (expected.present && !dml_python_read_id(expected_obj, &expected.id)) ||
      !dml_python_read_id(theirs_obj, &theirs)) return NULL;
  if (!PyBool_Check(ff_obj) || !PyBool_Check(strict_obj)) {
    PyErr_SetString(PyExc_TypeError, "ff_only and strict must be bools");
    return NULL;
  }
  dml_merge_options options = {.ff_only = ff_obj == Py_True, .strict = strict_obj == Py_True};
  merge_handle *handle = PyMem_Calloc(1, sizeof(*handle));
  if (handle == NULL) return PyErr_NoMemory();
  handle->owner_thread = PyThreadState_GetID(PyThreadState_Get());
  PyObject *capsule = PyCapsule_New(handle, MERGE_CAPSULE, destroy_merge);
  if (capsule == NULL) {
    PyMem_Free(handle);
    return NULL;
  }
  dml_service_error error = {0};
  dml_service_code code = dml_merge_plan_create(txn, (dml_ref_kind)kind, name,
      &expected, &theirs, &options, &handle->plan, &error);
  if (code != DML_SERVICE_OK) {
    Py_DECREF(capsule);
    return dml_python_raise_service(self, code, &error);
  }
  return capsule;
}

static PyObject *copy_ids(const dml_object_id *ids, size_t count) {
  if (count > (size_t)PY_SSIZE_T_MAX) {
    PyErr_SetString(PyExc_OverflowError, "merge result exceeds Python tuple bounds");
    return NULL;
  }
  PyObject *result = PyTuple_New((Py_ssize_t)count);
  if (result == NULL) return NULL;
  for (size_t i = 0; i < count; ++i) {
    PyObject *id = PyBytes_FromStringAndSize((const char *)ids[i].bytes, 16);
    if (id == NULL) {
      Py_DECREF(result);
      return NULL;
    }
    PyTuple_SET_ITEM(result, (Py_ssize_t)i, id);
  }
  return result;
}

static PyObject *copy_result(dml_merge_result *value) {
  const char *outcome = value->outcome == DML_MERGE_NOOP ? "noop" :
      value->outcome == DML_MERGE_FAST_FORWARD ? "fast_forward" : "merged";
  PyObject *parents = copy_ids(value->parents, value->parent_count);
  PyObject *bases = parents == NULL ? NULL : copy_ids(value->bases, value->base_count);
  PyObject *result = bases == NULL ? NULL : Py_BuildValue("{s:s,s:y#,s:y#,s:O,s:O}",
      "outcome", outcome, "old", value->old.bytes, (Py_ssize_t)16,
      "new", value->new.bytes, (Py_ssize_t)16, "parents", parents, "bases", bases);
  Py_XDECREF(parents);
  Py_XDECREF(bases);
  dml_merge_result_free(value);
  return result;
}

static PyObject *merge_plan_info(PyObject *self, PyObject *owner) {
  merge_handle *handle = get_merge(owner);
  if (handle == NULL) return NULL;
  dml_merge_result result = {0};
  dml_service_error error = {0};
  dml_service_code code = dml_merge_plan_get(handle->plan, &result, &error);
  return code == DML_SERVICE_OK ? copy_result(&result) : dml_python_raise_service(self, code, &error);
}

static PyObject *merge_apply(PyObject *self, PyObject *args) {
  PyObject *txn_owner, *owner;
  if (!PyArg_ParseTuple(args, "OO:merge_apply", &txn_owner, &owner)) return NULL;
  dml_txn *txn;
  if (!dml_python_get_txn(txn_owner, &txn)) return NULL;
  merge_handle *handle = get_merge(owner);
  if (handle == NULL) return NULL;
  /* Prepare every Python allocation before native mutation. A caller catching
   * MemoryError must never be able to commit an unreported merge publication.
   * plan_get only copies fixed metadata: it does not inspect repository state. */
  dml_merge_result prepared = {0};
  dml_service_error error = {0};
  dml_service_code code = dml_merge_plan_get(handle->plan, &prepared, &error);
  if (code != DML_SERVICE_OK) return dml_python_raise_service(self, code, &error);
  PyObject *value = copy_result(&prepared);
  if (value == NULL) return NULL;
  dml_merge_result result = {0};
  code = dml_merge_apply(txn, handle->plan, &result, &error);
  if (code != DML_SERVICE_OK) {
    Py_DECREF(value);
    return dml_python_raise_service(self, code, &error);
  }
  dml_merge_result_free(&result);
  return value;
}

static PyObject *merge_plan_close(PyObject *self, PyObject *owner) {
  (void)self;
  merge_handle *handle = get_merge(owner);
  if (handle == NULL) return NULL;
  dml_merge_plan_free(handle->plan);
  handle->plan = NULL;
  Py_RETURN_NONE;
}

static PyObject *copy_profile_result(dml_profile_result *value) {
  static const char *classes[] = {"ordinary", "incomplete", "valid", "failed"};
  PyObject *bindings = PyDict_New();
  if (bindings == NULL) goto failed;
  for (size_t i = 0; i < value->binding_count; ++i) {
    PyObject *id = PyBytes_FromStringAndSize((const char *)value->bindings[i].node.bytes, 16);
    if (id == NULL || PyDict_SetItemString(bindings, value->bindings[i].name, id) < 0) {
      Py_XDECREF(id);
      Py_DECREF(bindings);
      goto failed;
    }
    Py_DECREF(id);
  }
  const char *role = dml_profile_role_name(value->role);
  PyObject *result = Py_BuildValue("{s:s,s:s,s:i,s:y#,s:y#,s:y#,s:y#,s:O}",
      "classification", classes[value->classification], "role", role == NULL ? "" : role,
      "node_kind", (int)value->node_kind,
      "node_id", value->node_id.bytes, (Py_ssize_t)16,
      "datum_id", value->datum_id.bytes, (Py_ssize_t)16,
      "dag_id", value->dag_id.bytes, (Py_ssize_t)16,
      "datum", value->datum.data == NULL ? (const uint8_t *)"" : value->datum.data,
      (Py_ssize_t)value->datum.len,
      "bindings", bindings);
  Py_DECREF(bindings);
  dml_profile_result_free(value);
  return result;
failed:
  dml_profile_result_free(value);
  return NULL;
}

typedef dml_service_code (*profile_query_fn)(dml_txn *, dml_record_type,
    const dml_object_id *, dml_profile_result *, dml_service_error *);

static PyObject *profile_query(PyObject *self, PyObject *args, profile_query_fn query) {
  PyObject *owner, *id_obj;
  int type;
  if (!PyArg_ParseTuple(args, "OiO", &owner, &type, &id_obj)) return NULL;
  dml_txn *txn;
  dml_object_id id;
  if (!dml_python_get_txn(owner, &txn) || !dml_python_read_id(id_obj, &id)) return NULL;
  dml_profile_result result = {0};
  dml_service_error error = {0};
  dml_service_code code = query(txn, (dml_record_type)type, &id, &result, &error);
  return code == DML_SERVICE_OK ? copy_profile_result(&result) : dml_python_raise_service(self, code, &error);
}

static PyObject *profile_resolve(PyObject *self, PyObject *args) {
  return profile_query(self, args, dml_profile_resolve);
}

static PyObject *profile_operation(PyObject *self, PyObject *args) {
  return profile_query(self, args, dml_profile_operation);
}

static PyObject *profile_recognize(PyObject *self, PyObject *args) {
  PyObject *owner, *id_obj;
  if (!PyArg_ParseTuple(args, "OO:profile_recognize", &owner, &id_obj)) return NULL;
  dml_txn *txn;
  dml_object_id id;
  if (!dml_python_get_txn(owner, &txn) || !dml_python_read_id(id_obj, &id)) return NULL;
  dml_profile_result result = {0};
  dml_service_error error = {0};
  dml_service_code code = dml_profile_recognize(txn, &id, &result, &error);
  return code == DML_SERVICE_OK ? copy_profile_result(&result) : dml_python_raise_service(self, code, &error);
}

static PyObject *profile_select(PyObject *self, PyObject *args) {
  PyObject *container_obj, *selector_obj, *map_key_obj;
  if (!PyArg_ParseTuple(args, "OOO:profile_select", &container_obj, &selector_obj, &map_key_obj)) return NULL;
  dml_bytes container, selector;
  if (!dml_python_read_bytes(container_obj, &container) || !dml_python_read_bytes(selector_obj, &selector)) return NULL;
  if (!PyBool_Check(map_key_obj)) {
    PyErr_SetString(PyExc_TypeError, "map_key must be a bool");
    return NULL;
  }
  dml_profile_selection result = {0};
  dml_service_error error = {0};
  dml_service_code code = dml_profile_select(container, selector, map_key_obj == Py_True, &result, &error);
  return code == DML_SERVICE_OK ? Py_BuildValue("(y#n)", result.id.bytes, (Py_ssize_t)16,
      (Py_ssize_t)result.index) : dml_python_raise_service(self, code, &error);
}

static PyObject *profile_provenance(PyObject *self, PyObject *args) {
  PyObject *owner, *id_obj, *selector_obj, *map_key_obj;
  int type;
  if (!PyArg_ParseTuple(args, "OiOOO:profile_provenance", &owner, &type, &id_obj,
      &selector_obj, &map_key_obj)) return NULL;
  dml_txn *txn;
  dml_object_id id;
  dml_bytes selector;
  if (!dml_python_get_txn(owner, &txn) || !dml_python_read_id(id_obj, &id) ||
      !dml_python_read_bytes(selector_obj, &selector)) return NULL;
  if (!PyBool_Check(map_key_obj)) {
    PyErr_SetString(PyExc_TypeError, "map_key must be a bool");
    return NULL;
  }
  dml_profile_result result = {0};
  dml_service_error error = {0};
  dml_service_code code = dml_profile_provenance(txn, (dml_record_type)type, &id,
      selector, map_key_obj == Py_True, &result, &error);
  return code == DML_SERVICE_OK ? copy_profile_result(&result) : dml_python_raise_service(self, code, &error);
}

static PyObject *profile_members(PyObject *self, PyObject *args) {
  PyObject *owner, *id_obj; int type;
  if (!PyArg_ParseTuple(args, "OiO:profile_members", &owner, &type, &id_obj)) return NULL;
  dml_txn *txn; dml_object_id id;
  if (!dml_python_get_txn(owner, &txn) || !dml_python_read_id(id_obj, &id)) return NULL;
  dml_profile_sources sources = {0}; dml_service_error error = {0};
  dml_service_code code = dml_profile_members(txn, (dml_record_type)type, &id, &sources, &error);
  if (code != DML_SERVICE_OK) return dml_python_raise_service(self, code, &error);
  PyObject *result = PyTuple_New((Py_ssize_t)sources.count);
  for (size_t i = 0; result != NULL && i < sources.count; i++) {
    PyObject *item = Py_BuildValue("(y#i)", sources.items[i].node_id.bytes,
        (Py_ssize_t)16, (int)sources.items[i].node_kind);
    if (item == NULL) { Py_CLEAR(result); break; }
    PyTuple_SET_ITEM(result, (Py_ssize_t)i, item);
  }
  dml_profile_sources_free(&sources); return result;
}
static PyObject *profile_datums(PyObject *self, PyObject *args) {
  PyObject *owner, *id_obj;
  if (!PyArg_ParseTuple(args, "OO:profile_datums", &owner, &id_obj)) return NULL;
  dml_txn *txn;
  dml_object_id id;
  if (!dml_python_get_txn(owner, &txn) || !dml_python_read_id(id_obj, &id)) return NULL;
  dml_profile_datum_graph graph = {0};
  dml_service_error error = {0};
  dml_service_code code = dml_profile_datums(txn, &id, &graph, &error);
  if (code != DML_SERVICE_OK) return dml_python_raise_service(self, code, &error);
  PyObject *result = PyTuple_New((Py_ssize_t)graph.count);
  if (result != NULL) {
    for (size_t i = 0; i < graph.count; ++i) {
      PyObject *row = Py_BuildValue("(y#y#)", graph.items[i].id.bytes, (Py_ssize_t)16,
          graph.items[i].packed.data, (Py_ssize_t)graph.items[i].packed.len);
      if (row == NULL) {
        Py_CLEAR(result);
        break;
      }
      PyTuple_SET_ITEM(result, (Py_ssize_t)i, row);
    }
  }
  dml_profile_datum_graph_free(&graph);
  return result;
}

#define AUTHOR_CAPSULE DML_PYTHON_MODULE_NAME ".author_plan"
typedef struct { dml_author_plan *plan; uint64_t owner_thread; size_t count; } author_handle;

static author_handle *get_author(PyObject *owner) {
  if (!PyCapsule_IsValid(owner, AUTHOR_CAPSULE)) {
    PyErr_SetString(PyExc_TypeError, "expected a native author plan handle"); return NULL;
  }
  author_handle *handle = PyCapsule_GetPointer(owner, AUTHOR_CAPSULE);
  if (handle->owner_thread != PyThreadState_GetID(PyThreadState_Get())) {
    PyErr_SetString(PyExc_RuntimeError, "DML handle must be used on its creating thread"); return NULL;
  }
  return handle;
}
const dml_author_plan *dml_python_get_author_plan(PyObject *owner) {
  author_handle *handle = get_author(owner);
  return handle == NULL ? NULL : handle->plan;
}
static void destroy_author(PyObject *owner) {
  author_handle *handle = PyCapsule_GetPointer(owner, AUTHOR_CAPSULE);
  dml_author_plan_free(handle->plan); PyMem_Free(handle);
}
static int author_index(PyObject *value, size_t *out, bool optional) {
  if (optional && value == Py_None) { *out = DML_AUTHOR_ABSENT; return 1; }
  if (!PyLong_CheckExact(value)) { PyErr_SetString(PyExc_TypeError, "author indices require exact ints"); return 0; }
  *out = PyLong_AsSize_t(value); return !PyErr_Occurred();
}
static int author_scalar(PyObject *value, dml_datum_input *out) {
  dml_bytes bytes; dml_datum_view view; dml_error error = {0};
  if (!dml_python_read_bytes(value, &bytes)) return 0;
  dml_status status = dml_datum_decode(bytes.data, bytes.len, &view, &error);
  if (status == DML_OUT_OF_MEMORY) { PyErr_NoMemory(); return 0; }
  if (status != DML_OK || view.kind > DML_DATUM_URI) {
    PyErr_SetString(PyExc_ValueError, "author scalar requires a valid packed scalar"); return 0;
  }
  out->kind = view.kind;
  uint64_t bits = 0;
  if (view.kind == DML_DATUM_I64 || view.kind == DML_DATUM_F64)
    for (unsigned i = 0; i < 8; ++i) bits |= (uint64_t)view.payload[i] << (8 * i);
  if (view.kind == DML_DATUM_BOOL) out->value.boolean = view.payload[0] != 0;
  else if (view.kind == DML_DATUM_I64) memcpy(&out->value.i64, &bits, 8);
  else if (view.kind == DML_DATUM_F64) memcpy(&out->value.f64, &bits, 8);
  else out->value.bytes = (dml_bytes){view.payload, view.payload_len};
  return 1;
}
/* Exact frozen tuples only: conversion cannot execute host callbacks in a writer. */
static PyObject *author_plan(PyObject *self, PyObject *args) {
  PyObject *rows, *root_obj;
  if (!PyArg_ParseTuple(args, "OO:author_plan", &rows, &root_obj)) return NULL;
  if (!PyTuple_CheckExact(rows)) { PyErr_SetString(PyExc_TypeError, "author values require a frozen tuple"); return NULL; }
  size_t count = (size_t)PyTuple_GET_SIZE(rows), root;
  if (!author_index(root_obj, &root, false)) return NULL;
  if (count > DML_AUTHOR_MAX_VALUES || count > SIZE_MAX / sizeof(dml_author_value)) {
    PyErr_SetString(PyExc_OverflowError, "author value count exceeds native bounds"); return NULL;
  }
  dml_author_value *values = PyMem_Calloc(count ? count : 1, sizeof(*values));
  if (values == NULL) return PyErr_NoMemory();
  size_t **children = PyMem_Calloc(count ? count : 1, sizeof(*children));
  author_handle *handle = NULL; PyObject *capsule = NULL;
  if (children == NULL) { PyErr_NoMemory(); goto done; }
  size_t total_members = 0;
  for (size_t i = 0; i < count; ++i) {
    PyObject *row = PyTuple_GET_ITEM(rows, (Py_ssize_t)i);
    if (!PyTuple_CheckExact(row) || PyTuple_GET_SIZE(row) < 2 || !PyLong_CheckExact(PyTuple_GET_ITEM(row, 0))) {
      PyErr_SetString(PyExc_TypeError, "author rows require frozen (kind, value) tuples"); goto done;
    }
    long kind = PyLong_AsLong(PyTuple_GET_ITEM(row, 0));
    if (PyErr_Occurred()) goto done;
    if (kind < DML_AUTHOR_SCALAR || kind > DML_AUTHOR_MULTISET) {
      PyErr_SetString(PyExc_ValueError, "unknown author value kind"); goto done;
    }
    values[i].kind = (dml_author_kind)kind;
    PyObject *value = PyTuple_GET_ITEM(row, 1);
    if (kind == DML_AUTHOR_ERROR) {
      if (PyTuple_GET_SIZE(row) != 6 || !dml_python_read_bytes(value, &values[i].value.error.type) ||
          !dml_python_read_bytes(PyTuple_GET_ITEM(row, 2), &values[i].value.error.message) ||
          !dml_python_read_bytes(PyTuple_GET_ITEM(row, 3), &values[i].value.error.traceback) ||
          !author_index(PyTuple_GET_ITEM(row, 4), &values[i].value.error.cause, true) ||
          !author_index(PyTuple_GET_ITEM(row, 5), &values[i].value.error.context, true)) {
        if (!PyErr_Occurred()) PyErr_SetString(PyExc_TypeError, "invalid canonical Error row");
        goto done;
      }
      total_members += (values[i].value.error.cause != DML_AUTHOR_ABSENT) +
                       (values[i].value.error.context != DML_AUTHOR_ABSENT);
      if (total_members > DML_AUTHOR_MAX_MEMBERS) {
        PyErr_SetString(PyExc_OverflowError, "author total members exceed native bounds"); goto done;
      }
    } else if (PyTuple_GET_SIZE(row) != 2) {
      PyErr_SetString(PyExc_TypeError, "author rows require exactly two fields"); goto done;
    } else if (kind == DML_AUTHOR_SCALAR) {
      if (!author_scalar(value, &values[i].value.scalar)) goto done;
    } else if (kind == DML_AUTHOR_ID) {
      if (!dml_python_read_id(value, &values[i].value.id)) goto done;
    } else if (kind == DML_AUTHOR_RAW_ERROR) {
      if (!author_index(value, &values[i].value.raw_error, false)) goto done;
      if (++total_members > DML_AUTHOR_MAX_MEMBERS) {
        PyErr_SetString(PyExc_OverflowError, "author total members exceed native bounds"); goto done;
      }
    } else if (kind == DML_AUTHOR_LIST || kind == DML_AUTHOR_SET || kind == DML_AUTHOR_MULTISET || kind == DML_AUTHOR_MAP) {
      if (!PyTuple_CheckExact(value)) { PyErr_SetString(PyExc_TypeError, "author members require a frozen tuple"); goto done; }
      size_t n = (size_t)PyTuple_GET_SIZE(value);
      if (n > DML_AUTHOR_MAX_MEMBERS - total_members || n > SIZE_MAX / sizeof(size_t)) {
        PyErr_SetString(PyExc_OverflowError, "author total members exceed native bounds"); goto done;
      }
      total_members += n;
      children[i] = PyMem_Calloc(n ? n : 1, sizeof(size_t));
      if (children[i] == NULL) { PyErr_NoMemory(); goto done; }
      values[i].value.children.items = children[i]; values[i].value.children.count = n;
      for (size_t j = 0; j < n; ++j)
        if (!author_index(PyTuple_GET_ITEM(value, (Py_ssize_t)j), children[i] + j, false)) goto done;
    }
  }
  handle = PyMem_Calloc(1, sizeof(*handle));
  if (handle == NULL) { PyErr_NoMemory(); goto done; }
  handle->owner_thread = PyThreadState_GetID(PyThreadState_Get()); handle->count = count;
  capsule = PyCapsule_New(handle, AUTHOR_CAPSULE, destroy_author);
  if (capsule == NULL) { PyMem_Free(handle); handle = NULL; goto done; }
  dml_service_error error = {0};
  dml_service_code code = dml_author_plan_create(values, count, root, &handle->plan, &error);
  if (code != DML_SERVICE_OK) { Py_CLEAR(capsule); dml_python_raise_service(self, code, &error); }
done:
  if (children != NULL) for (size_t i = 0; i < count; ++i) PyMem_Free(children[i]);
  PyMem_Free(children); PyMem_Free(values); return capsule;
}
static PyObject *author_plan_info(PyObject *self, PyObject *owner) {
  (void)self; author_handle *handle = get_author(owner); if (handle == NULL) return NULL;
  const dml_profile_datum_graph *graph = dml_author_plan_datums(handle->plan);
  PyObject *inputs = PyTuple_New((Py_ssize_t)handle->count), *rows = NULL, *result = NULL;
  if (inputs == NULL) return NULL;
  for (size_t i = 0; i < handle->count; ++i) {
    const dml_object_id *id = dml_author_plan_value_id(handle->plan, i);
    dml_bytes packed = dml_author_plan_value_packed(handle->plan, i);
    PyObject *row = Py_BuildValue("(y#y#)", id->bytes, (Py_ssize_t)16,
        packed.data == NULL ? (const uint8_t *)"" : packed.data, (Py_ssize_t)packed.len);
    if (row == NULL) goto done;
    PyTuple_SET_ITEM(inputs, (Py_ssize_t)i, row);
  }
  rows = PyTuple_New((Py_ssize_t)graph->count); if (rows == NULL) goto done;
  for (size_t i = 0; i < graph->count; ++i) {
    PyObject *row = Py_BuildValue("(y#y#)", graph->items[i].id.bytes, (Py_ssize_t)16,
        graph->items[i].packed.data, (Py_ssize_t)graph->items[i].packed.len);
    if (row == NULL) goto done;
    PyTuple_SET_ITEM(rows, (Py_ssize_t)i, row);
  }
  result = PyTuple_Pack(2, inputs, rows);
done:
  Py_DECREF(inputs); Py_XDECREF(rows); return result;
}
static PyObject *author_plan_write(PyObject *self, PyObject *args) {
  PyObject *txn_owner, *owner;
  if (!PyArg_ParseTuple(args, "OO:author_plan_write", &txn_owner, &owner)) return NULL;
  dml_txn *txn; if (!dml_python_get_txn(txn_owner, &txn)) return NULL;
  author_handle *handle = get_author(owner); if (handle == NULL) return NULL;
  const dml_object_id *root = dml_author_plan_root(handle->plan);
  PyObject *result = PyBytes_FromStringAndSize((const char *)root->bytes, 16);
  if (result == NULL) return NULL;
  dml_object_id id = {0}; dml_service_error error = {0};
  dml_service_code code = dml_author_plan_write(txn, handle->plan, &id, &error);
  if (code != DML_SERVICE_OK) { Py_DECREF(result); return dml_python_raise_service(self, code, &error); }
  return result;
}
static PyObject *author_profile(PyObject *self, PyObject *args) {
  PyObject *owner, *role_obj, *kind_obj, *value_obj, *sources_obj;
  if (!PyArg_ParseTuple(args, "OOOOO:author_profile", &owner, &role_obj, &kind_obj, &value_obj, &sources_obj)) return NULL;
  if (!PyLong_CheckExact(role_obj) || !PyLong_CheckExact(kind_obj)) {
    PyErr_SetString(PyExc_TypeError, "author profile role and node kind require exact ints"); return NULL;
  }
  long role = PyLong_AsLong(role_obj); unsigned long kind = PyLong_AsUnsignedLong(kind_obj);
  if (PyErr_Occurred()) return NULL;
  if (role < DML_PROFILE_NONE || role > DML_PROFILE_MULTISET_GET || kind > UINT32_MAX) {
    PyErr_SetString(PyExc_ValueError, "author profile role or node kind outside native bounds"); return NULL;
  }
  dml_txn *txn; dml_object_id value;
  if (!dml_python_get_txn(owner, &txn) || !dml_python_read_id(value_obj, &value)) return NULL;
  if (!PyTuple_CheckExact(sources_obj)) { PyErr_SetString(PyExc_TypeError, "profile sources require a frozen tuple"); return NULL; }
  size_t count = (size_t)PyTuple_GET_SIZE(sources_obj);
  if (count > DML_AUTHOR_MAX_MEMBERS || count > SIZE_MAX / sizeof(dml_object_id)) {
    PyErr_SetString(PyExc_OverflowError, "profile source count exceeds native bounds"); return NULL;
  }
  dml_object_id *sources = PyMem_Calloc(count ? count : 1, sizeof(*sources));
  if (sources == NULL) return PyErr_NoMemory();
  PyObject *node = NULL, *dag = NULL, *result = NULL;
  for (size_t i = 0; i < count; ++i)
    if (!dml_python_read_id(PyTuple_GET_ITEM(sources_obj, (Py_ssize_t)i), sources + i)) goto done;
  node = PyBytes_FromStringAndSize(NULL, 16); dag = PyBytes_FromStringAndSize(NULL, 16);
  if (node == NULL || dag == NULL) goto done;
  result = Py_BuildValue("{s:O,s:O}", "node_id", node, "dag_id", dag); if (result == NULL) goto done;
  dml_author_profile_result output = {0}; dml_service_error error = {0};
  dml_service_code code = dml_author_profile_build(txn, (dml_profile_role)role, (uint32_t)kind,
      &value, sources, count, &output, &error);
  if (code != DML_SERVICE_OK) { Py_CLEAR(result); dml_python_raise_service(self, code, &error); goto done; }
  memcpy(PyBytes_AS_STRING(node), output.node_id.bytes, 16);
  memcpy(PyBytes_AS_STRING(dag), output.dag_id.bytes, 16);
done:
  Py_XDECREF(node); Py_XDECREF(dag); PyMem_Free(sources); return result;
}
static PyObject *author_error(PyObject *self, PyObject *args) {
  PyObject *rows, *id_obj;
  if (!PyArg_ParseTuple(args, "OO:author_error", &rows, &id_obj)) return NULL;
  dml_object_id id; if (!dml_python_read_id(id_obj, &id)) return NULL;
  if (!PyTuple_CheckExact(rows)) { PyErr_SetString(PyExc_TypeError, "datum graph requires a frozen tuple"); return NULL; }
  size_t count = (size_t)PyTuple_GET_SIZE(rows);
  if (count > DML_AUTHOR_MAX_VALUES || count > SIZE_MAX / sizeof(dml_profile_datum)) {
    PyErr_SetString(PyExc_OverflowError, "datum graph exceeds native bounds"); return NULL;
  }
  dml_profile_datum_graph graph = {.count = count};
  graph.items = PyMem_Calloc(count ? count : 1, sizeof(*graph.items));
  if (graph.items == NULL) return PyErr_NoMemory();
  PyObject *result = NULL;
  for (size_t i = 0; i < count; ++i) {
    PyObject *row = PyTuple_GET_ITEM(rows, (Py_ssize_t)i); dml_bytes packed;
    if (!PyTuple_CheckExact(row) || PyTuple_GET_SIZE(row) != 2) {
      PyErr_SetString(PyExc_TypeError, "datum graph rows require (ID, packed) tuples"); goto done;
    }
    if (!dml_python_read_id(PyTuple_GET_ITEM(row, 0), &graph.items[i].id) ||
        !dml_python_read_bytes(PyTuple_GET_ITEM(row, 1), &packed)) goto done;
    graph.items[i].packed = (dml_buffer){(uint8_t *)packed.data, packed.len};
  }
  dml_author_error_result output = {0}; dml_service_error error = {0};
  dml_service_code code = dml_author_error_inspect(&graph, &id, &output, &error);
  if (code != DML_SERVICE_OK) { dml_python_raise_service(self, code, &error); goto done; }
  if (!output.canonical) { result = Py_NewRef(Py_None); }
  else {
    PyObject *cause = output.has_cause ? PyBytes_FromStringAndSize((const char *)output.cause.bytes, 16) : Py_NewRef(Py_None);
    PyObject *context = output.has_context ? PyBytes_FromStringAndSize((const char *)output.context.bytes, 16) : Py_NewRef(Py_None);
    if (cause != NULL && context != NULL)
      result = Py_BuildValue("(y#y#y#OO)", output.type.data, (Py_ssize_t)output.type.len,
          output.message.data, (Py_ssize_t)output.message.len, output.traceback.data,
          (Py_ssize_t)output.traceback.len, cause, context);
    Py_XDECREF(cause); Py_XDECREF(context);
  }
  dml_author_error_result_free(&output);
done:
  PyMem_Free(graph.items); return result;
}
static PyObject *author_source_names(PyObject *self, PyObject *args) {
  (void)self; int role; Py_ssize_t count;
  if (!PyArg_ParseTuple(args, "in:author_source_names", &role, &count)) return NULL;
  if (count < 0 || (size_t)count > DML_AUTHOR_MAX_MEMBERS) {
    PyErr_SetString(PyExc_ValueError, "invalid profile source count"); return NULL;
  }
  PyObject *result = PyTuple_New(count); if (result == NULL) return NULL;
  for (Py_ssize_t i = 0; i < count; ++i) {
    char name[DML_NAME_MAX_SIZE + 1];
    if (!dml_author_profile_source_name((dml_profile_role)role, (size_t)i, name)) {
      PyErr_SetString(PyExc_ValueError, "invalid profile role or source index"); Py_DECREF(result); return NULL;
    }
    PyObject *item = PyUnicode_FromString(name);
    if (item == NULL) { Py_DECREF(result); return NULL; }
    PyTuple_SET_ITEM(result, i, item);
  }
  return result;
}
static PyObject *author_roles(PyObject *self, PyObject *ignored) {
  (void)self; (void)ignored;
  PyObject *result = PyTuple_New(DML_PROFILE_MULTISET_GET + 1); if (result == NULL) return NULL;
  for (int i = 0; i <= DML_PROFILE_MULTISET_GET; ++i) {
    const char *name = dml_profile_role_name((dml_profile_role)i);
    PyObject *item = PyUnicode_FromString(name == NULL ? "" : name);
    if (item == NULL) { Py_DECREF(result); return NULL; }
    PyTuple_SET_ITEM(result, i, item);
  }
  return result;
}

static PyMethodDef methods[] = {
  {"author_plan", author_plan, METH_VARARGS, NULL},
  {"author_plan_info", author_plan_info, METH_O, NULL},
  {"author_plan_write", author_plan_write, METH_VARARGS, NULL},
  {"author_profile", author_profile, METH_VARARGS, NULL},
  {"author_error", author_error, METH_VARARGS, NULL},
  {"author_source_names", author_source_names, METH_VARARGS, NULL},
  {"author_roles", author_roles, METH_NOARGS, NULL},
  {"profile_recognize", profile_recognize, METH_VARARGS, NULL},
  {"profile_resolve", profile_resolve, METH_VARARGS, NULL},
  {"profile_operation", profile_operation, METH_VARARGS, NULL},
  {"profile_select", profile_select, METH_VARARGS, NULL},
  {"profile_provenance", profile_provenance, METH_VARARGS, NULL},
  {"profile_members", profile_members, METH_VARARGS, NULL},
  {"profile_datums", profile_datums, METH_VARARGS, NULL},
  {"merge_plan", merge_plan, METH_VARARGS, NULL},
  {"merge_plan_info", merge_plan_info, METH_O, NULL},
  {"merge_apply", merge_apply, METH_VARARGS, NULL},
  {"merge_plan_close", merge_plan_close, METH_O, NULL},
  {NULL, NULL, 0, NULL},
};

int dml_python_register_services(PyObject *module) {
  if (dml_python_register_builtin(module) < 0 || dml_python_register_author_wip(module) < 0 ||
      PyModule_AddFunctions(module, methods) < 0 ||
      PyModule_AddIntConstant(module, "PROFILE_MAX_DEPTH", DML_PROFILE_MAX_DEPTH) < 0 ||
      PyModule_AddIntConstant(module, "PROFILE_MAX_VISITS", DML_PROFILE_MAX_VISITS) < 0 ||
      PyModule_AddIntConstant(module, "PROFILE_MAX_BYTES", DML_PROFILE_MAX_BYTES) < 0 ||
      PyModule_AddIntConstant(module, "AUTHOR_SCALAR", DML_AUTHOR_SCALAR) < 0 ||
      PyModule_AddIntConstant(module, "AUTHOR_ID", DML_AUTHOR_ID) < 0 ||
      PyModule_AddIntConstant(module, "AUTHOR_LIST", DML_AUTHOR_LIST) < 0 ||
      PyModule_AddIntConstant(module, "AUTHOR_SET", DML_AUTHOR_SET) < 0 ||
      PyModule_AddIntConstant(module, "AUTHOR_MAP", DML_AUTHOR_MAP) < 0 ||
      PyModule_AddIntConstant(module, "AUTHOR_ERROR", DML_AUTHOR_ERROR) < 0 ||
      PyModule_AddIntConstant(module, "AUTHOR_RAW_ERROR", DML_AUTHOR_RAW_ERROR) < 0 ||
      PyModule_AddIntConstant(module, "AUTHOR_MULTISET", DML_AUTHOR_MULTISET) < 0) return -1;
  return 0;
}
