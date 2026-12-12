#define PY_SSIZE_T_CLEAN
#include "core_internal.h"
#include "dml/transfer.h"
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#endif

static void remove_owned_output(const char *path) {
#ifdef _WIN32
  wchar_t wide[32768];
  if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, 32768) != 0)
    (void)DeleteFileW(wide);
#else
  (void)remove(path);
#endif
}
static PyObject *txn_export_file(PyObject *self, PyObject *args) {
  PyObject *owner, *path, *parent, *roots, *selections, *reachable;
  if (!PyArg_ParseTuple(args, "OOOOOO:txn_export_file", &owner, &path, &parent,
      &roots, &selections, &reachable)) return NULL;
  dml_txn *txn;
  if (!PyTuple_CheckExact(roots) || !PyTuple_CheckExact(selections) || !PyBool_Check(reachable)) {
    PyErr_SetString(PyExc_TypeError, "export requires frozen root/selection tuples and a bool"); return NULL;
  }
  Py_ssize_t nr = PyTuple_GET_SIZE(roots), ns = PyTuple_GET_SIZE(selections);
  if (nr > DML_REF_BATCH_MAX || ns > DML_REF_BATCH_MAX) {
    dml_service_error error = {.code = DML_SERVICE_INVALID_BOUNDS, .cause = DML_INVALID_BOUNDS};
    snprintf(error.detail, sizeof(error.detail), "root/selection arrays exceed 256");
    return dml_python_raise_service(self, error.code, &error);
  }
  dml_object_id root_ids[DML_REF_BATCH_MAX], expected_ids[DML_REF_BATCH_MAX];
  dml_export_selection selected[DML_REF_BATCH_MAX] = {0};
  for (Py_ssize_t i = 0; i < nr; i++)
    if (!dml_python_read_id(PyTuple_GET_ITEM(roots,i), root_ids + i)) return NULL;
  for (Py_ssize_t i = 0; i < ns; i++) {
    PyObject *row = PyTuple_GET_ITEM(selections,i);
    if (!PyTuple_CheckExact(row) || PyTuple_GET_SIZE(row) != 3) {
      PyErr_SetString(PyExc_TypeError, "export selection must be (kind, name, expected) tuple"); return NULL;
    }
    PyObject *kind = PyTuple_GET_ITEM(row,0), *expected = PyTuple_GET_ITEM(row,2);
    if (!PyLong_CheckExact(kind)) { PyErr_SetString(PyExc_TypeError,"export ref kind must be int"); return NULL; }
    long value = PyLong_AsLong(kind);
    if (value == -1 && PyErr_Occurred()) return NULL;
    if (value != DML_REF_HEAD && value != DML_REF_TAG) {
      PyErr_SetString(PyExc_ValueError,"export ref kind must be head or tag"); return NULL;
    }
    selected[i].kind = (dml_ref_kind)value;
    if (!dml_python_read_bytes(PyTuple_GET_ITEM(row,1), &selected[i].name)) return NULL;
    if (expected != Py_None) {
      if (!dml_python_read_id(expected, expected_ids + i)) return NULL;
      selected[i].expected = expected_ids + i;
    }
  }
  PyObject *encoded_path = NULL, *encoded_parent = NULL;
  if (!PyUnicode_FSConverter(path, &encoded_path)) return NULL;
  if (parent != Py_None && !PyUnicode_FSConverter(parent, &encoded_parent)) {
    Py_DECREF(encoded_path); return NULL;
  }
  /* PathLike conversion can execute arbitrary Python, including aborting the
   * transaction. Never retain a native transaction across those callbacks. */
  if (!dml_python_get_txn(owner, &txn) ||
      memchr(PyBytes_AS_STRING(encoded_path), '\0', (size_t)PyBytes_GET_SIZE(encoded_path)) != NULL ||
      (encoded_parent != NULL && memchr(PyBytes_AS_STRING(encoded_parent), '\0',
          (size_t)PyBytes_GET_SIZE(encoded_parent)) != NULL)) {
    if (!PyErr_Occurred()) PyErr_SetString(PyExc_ValueError, "export paths contain NUL");
    Py_DECREF(encoded_path); Py_XDECREF(encoded_parent); return NULL;
  }
  if (txn == NULL) {
    Py_DECREF(encoded_path); Py_XDECREF(encoded_parent);
    PyErr_SetString(PyExc_RuntimeError, "transaction is closed"); return NULL;
  }
  dml_export_options options = {.roots = root_ids, .root_count = (size_t)nr,
      .selections = selected, .selection_count = (size_t)ns, .reachable_only = reachable == Py_True};
  dml_export_result output = {0}; dml_service_error error = {0};
  dml_service_code code = dml_txn_export_file(txn, PyBytes_AS_STRING(encoded_path),
      encoded_parent == NULL ? NULL : PyBytes_AS_STRING(encoded_parent), &options, &output, &error);
  PyObject *result = NULL, *copied = NULL;
  if (code == DML_SERVICE_OK) {
    copied = PyTuple_New((Py_ssize_t)output.root_count);
    if (copied != NULL) {
      for (size_t i = 0; i < output.root_count; i++) {
        PyObject *id = PyBytes_FromStringAndSize((char *)output.roots[i].bytes, 16);
        if (id == NULL) { Py_CLEAR(copied); break; }
        PyTuple_SET_ITEM(copied,(Py_ssize_t)i,id);
      }
    }
    if (copied != NULL) result = Py_BuildValue("{s:O,s:K,s:K,s:y#}", "roots",copied,
        "record_count",(unsigned long long)output.record_count,
        "total_bytes",(unsigned long long)output.total_bytes,
        "sha256",output.sha256,(Py_ssize_t)32);
    /* Allocation after native success must not strand a stream on binding
     * failure. This cleanup allocates nothing and never touches preexisting IO. */
    if (result == NULL) remove_owned_output(PyBytes_AS_STRING(encoded_path));
  }
  Py_XDECREF(copied); Py_DECREF(encoded_path); Py_XDECREF(encoded_parent);
  if (code != DML_SERVICE_OK) return dml_python_raise_service(self, code, &error);
  return result;
}
static PyMethodDef methods[] = {
  {"txn_export_file", txn_export_file, METH_VARARGS, NULL},
  {NULL, NULL, 0, NULL}
};
int dml_python_register_transfer(PyObject *module) { return PyModule_AddFunctions(module, methods); }
