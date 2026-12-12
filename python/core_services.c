#define PY_SSIZE_T_CLEAN
#include "core_internal.h"
#include "dml/merge.h"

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

static PyMethodDef methods[] = {
  {"merge_plan", merge_plan, METH_VARARGS, NULL},
  {"merge_plan_info", merge_plan_info, METH_O, NULL},
  {"merge_apply", merge_apply, METH_VARARGS, NULL},
  {"merge_plan_close", merge_plan_close, METH_O, NULL},
  {NULL, NULL, 0, NULL},
};

int dml_python_register_services(PyObject *module) {
  return PyModule_AddFunctions(module, methods);
}
