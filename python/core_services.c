#define PY_SSIZE_T_CLEAN
#include "core_internal.h"
#include "dml/merge.h"
#include "dml/profile.h"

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

static PyMethodDef methods[] = {
  {"profile_recognize", profile_recognize, METH_VARARGS, NULL},
  {"profile_resolve", profile_resolve, METH_VARARGS, NULL},
  {"profile_operation", profile_operation, METH_VARARGS, NULL},
  {"profile_select", profile_select, METH_VARARGS, NULL},
  {"profile_provenance", profile_provenance, METH_VARARGS, NULL},
  {"profile_datums", profile_datums, METH_VARARGS, NULL},
  {"merge_plan", merge_plan, METH_VARARGS, NULL},
  {"merge_plan_info", merge_plan_info, METH_O, NULL},
  {"merge_apply", merge_apply, METH_VARARGS, NULL},
  {"merge_plan_close", merge_plan_close, METH_O, NULL},
  {NULL, NULL, 0, NULL},
};

int dml_python_register_services(PyObject *module) {
  if (PyModule_AddFunctions(module, methods) < 0 ||
      PyModule_AddIntConstant(module, "PROFILE_MAX_DEPTH", DML_PROFILE_MAX_DEPTH) < 0 ||
      PyModule_AddIntConstant(module, "PROFILE_MAX_VISITS", DML_PROFILE_MAX_VISITS) < 0 ||
      PyModule_AddIntConstant(module, "PROFILE_MAX_BYTES", DML_PROFILE_MAX_BYTES) < 0) return -1;
  return 0;
}
