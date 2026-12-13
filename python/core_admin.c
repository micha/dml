#define PY_SSIZE_T_CLEAN
#include "core_internal.h"
#include "dml/admin.h"
#include <string.h>

/* Fixed, private little-endian result storage is allocated before mutation.
 * Python presentation may allocate later, but native partial counts survive on
 * the exception even if diagnostic construction itself runs out of memory. */
#define ADMIN_RESULT_SIZE 33
static void result_store(PyObject *storage, const dml_admin_cleanup_result *result) {
  unsigned char *bytes = (unsigned char *)PyBytes_AS_STRING(storage);
  uint64_t values[] = {result->removed_states, result->removed_files,
                      result->removed_directories, result->removed_bytes};
  for (size_t i = 0; i < 4; ++i)
    for (size_t j = 0; j < 8; ++j) bytes[i * 8 + j] = (unsigned char)(values[i] >> (8 * j));
  bytes[32] = result->reinspection_required ? 1 : 0;
}
static int path_read(PyObject *value, PyObject **out) {
  if (!PyUnicode_FSConverter(value, out)) return 0;
  if (memchr(PyBytes_AS_STRING(*out), '\0', (size_t)PyBytes_GET_SIZE(*out))) {
    Py_CLEAR(*out); PyErr_SetString(PyExc_ValueError, "admin path contains NUL"); return 0;
  }
  return 1;
}
static int kind_read(int kind) {
  if (kind == DML_ADMIN_STAGING || kind == DML_ADMIN_CALLER_STATE) return 1;
  PyErr_SetString(PyExc_ValueError, "unknown admin kind"); return 0;
}
static PyObject *report_copy(PyObject *self, dml_admin_handle *handle, int plan) {
  dml_buffer report = {0}; dml_service_error error = {0};
  dml_service_code code = plan ? dml_admin_plan_copy(handle, &report, &error) :
      dml_admin_report_copy(handle, &report, &error);
  if (code != DML_SERVICE_OK) return dml_python_raise_service(self, code, &error);
  if (report.len > PY_SSIZE_T_MAX) {
    dml_buffer_free(&report); return PyErr_NoMemory();
  }
  PyObject *result = PyBytes_FromStringAndSize((const char *)report.data, (Py_ssize_t)report.len);
  dml_buffer_free(&report); return result;
}
static PyObject *admin_inspect(PyObject *self, PyObject *args) {
  PyObject *path, *encoded = NULL; int kind;
  if (!PyArg_ParseTuple(args, "Oi:admin_inspect", &path, &kind) || !kind_read(kind) ||
      !path_read(path, &encoded)) return NULL;
  dml_admin_handle *handle = NULL; dml_service_error error = {0};
  dml_service_code code = dml_admin_inspect(PyBytes_AS_STRING(encoded), (dml_admin_kind)kind, &handle, &error);
  Py_DECREF(encoded);
  if (code != DML_SERVICE_OK) return dml_python_raise_service(self, code, &error);
  PyObject *result = report_copy(self, handle, 0);
  dml_admin_destroy(handle); return result;
}
static PyObject *admin_cleanup(PyObject *self, PyObject *args) {
  PyObject *path, *encoded = NULL, *expected_object, *quiescent, *unresolved;
  const char *expected; Py_ssize_t expected_length; int kind;
  if (!PyArg_ParseTuple(args, "OiOOO:admin_cleanup", &path, &kind, &expected_object,
      &quiescent, &unresolved) || !kind_read(kind)) return NULL;
  if (!PyUnicode_CheckExact(expected_object)) {
    PyErr_SetString(PyExc_TypeError, "admin token must be str"); return NULL;
  }
  expected = PyUnicode_AsUTF8AndSize(expected_object, &expected_length);
  if (expected == NULL) return NULL;
  if (!PyBool_Check(quiescent) || !PyBool_Check(unresolved)) {
    PyErr_SetString(PyExc_TypeError, "admin acknowledgements must be bool"); return NULL;
  }
  if (expected_length != 64 || memchr(expected, '\0', (size_t)expected_length)) {
    PyErr_SetString(PyExc_ValueError, "admin token must be 64 lowercase hex digits"); return NULL;
  }
  if (!path_read(path, &encoded)) return NULL;
  dml_admin_handle *handle = NULL; dml_service_error error = {0};
  dml_service_code code = dml_admin_inspect(PyBytes_AS_STRING(encoded), (dml_admin_kind)kind, &handle, &error);
  Py_DECREF(encoded);
  if (code != DML_SERVICE_OK) return dml_python_raise_service(self, code, &error);
  PyObject *report = report_copy(self, handle, 0), *plan = NULL, *storage = NULL, *result = NULL;
  PyObject *fallback = NULL, *error_type = NULL, *native_error = NULL;
  if (report == NULL) goto done;
  plan = report_copy(self, handle, 1);
  if (plan == NULL) goto done;
  storage = PyBytes_FromStringAndSize(NULL, ADMIN_RESULT_SIZE);
  if (storage == NULL) goto done;
  memset(PyBytes_AS_STRING(storage), 0, ADMIN_RESULT_SIZE);
  result = PyTuple_Pack(2, report, storage);
  if (result == NULL) goto done;
  /* A fallback owns the exact native diagnostic and subset before any unlink.
   * Ordinary failures still use the shared typed service-error conversion. */
  error_type = PyObject_GetAttrString(self, "Error");
  native_error = PyBytes_FromStringAndSize(NULL, sizeof(error));
  if (error_type == NULL || native_error == NULL) { Py_CLEAR(result); goto done; }
  fallback = PyObject_CallFunction(error_type, "sis", "core_error", 0,
      "admin cleanup failed; native diagnostic and deleted subset attached; reinspect");
  if (fallback == NULL || PyObject_SetAttrString(fallback, "cleanup_result", storage) < 0 ||
      PyObject_SetAttrString(fallback, "cleanup_plan", plan) < 0 ||
      PyObject_SetAttrString(fallback, "admin_native_error", native_error) < 0) {
    Py_CLEAR(result); goto done;
  }
  dml_admin_cleanup_result removed = {0};
  code = dml_admin_cleanup(handle, expected, quiescent == Py_True, unresolved == Py_True, &removed, &error);
  result_store(storage, &removed);
  memcpy(PyBytes_AS_STRING(native_error), &error, sizeof(error));
  if (code != DML_SERVICE_OK) {
    Py_CLEAR(result);
    dml_python_raise_service(self, code, &error);
    PyObject *type = NULL, *value = NULL, *traceback = NULL;
    PyErr_Fetch(&type, &value, &traceback);
    PyErr_NormalizeException(&type, &value, &traceback);
    if (value != NULL && PyObject_IsInstance(value, error_type) == 1 &&
        PyObject_SetAttrString(value, "cleanup_result", storage) == 0 &&
        PyObject_SetAttrString(value, "cleanup_plan", plan) == 0 &&
        PyObject_SetAttrString(value, "admin_native_error", native_error) == 0) {
      PyErr_Restore(type, value, traceback);
    } else {
      Py_XDECREF(type); Py_XDECREF(value); Py_XDECREF(traceback);
      PyErr_Clear(); PyErr_SetObject(error_type, fallback);
    }
  }
done:
  dml_admin_destroy(handle);
  Py_XDECREF(report); Py_XDECREF(plan); Py_XDECREF(storage); Py_XDECREF(fallback);
  Py_XDECREF(error_type); Py_XDECREF(native_error);
  return result;
}
int dml_python_register_admin(PyObject *module) {
  static PyMethodDef methods[] = {
    {"admin_inspect", admin_inspect, METH_VARARGS, NULL},
    {"admin_cleanup", admin_cleanup, METH_VARARGS, NULL},
    {NULL, NULL, 0, NULL}
  };
  return PyModule_AddFunctions(module, methods) < 0 ||
      PyModule_AddIntConstant(module, "ADMIN_STAGING", DML_ADMIN_STAGING) < 0 ||
      PyModule_AddIntConstant(module, "ADMIN_CALLER_STATE", DML_ADMIN_CALLER_STATE) < 0 ? -1 : 0;
}
