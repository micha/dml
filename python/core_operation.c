#define PY_SSIZE_T_CLEAN
#include "core_internal.h"
#include "dml/operation.h"
#include <string.h>

static PyObject *operation_canonicalize(PyObject *self, PyObject *args) {
  const char *kind; Py_ssize_t kind_length;
  PyObject *input, *strict = Py_False;
  if (!PyArg_ParseTuple(args, "s#O|O:operation_canonicalize", &kind, &kind_length, &input, &strict)) return NULL;
  if (!PyBool_Check(strict)) { PyErr_SetString(PyExc_TypeError, "require_canonical must be bool"); return NULL; }
  static const char *const names[] = {"intent", "seal", "binding", "state", "receipt"};
  size_t index;
  for (index = 0; index < sizeof(names)/sizeof(*names); index++)
    if ((size_t)kind_length == strlen(names[index]) && !memcmp(kind, names[index], (size_t)kind_length)) break;
  if (index == sizeof(names)/sizeof(*names)) { PyErr_SetString(PyExc_ValueError, "unknown operation document kind"); return NULL; }
  dml_bytes bytes;
  if (!dml_python_read_bytes(input, &bytes)) return NULL;
  dml_buffer out = {0}; dml_service_error error = {0};
  dml_service_code code = dml_operation_canonicalize((dml_operation_document)index, bytes, strict == Py_True, &out, &error);
  if (code != DML_SERVICE_OK) return dml_python_raise_service(self, code, &error);
  PyObject *result = PyBytes_FromStringAndSize((const char *)out.data, (Py_ssize_t)out.len);
  dml_buffer_free(&out); return result;
}

static PyObject *operation_digest(PyObject *self, PyObject *input) {
  dml_bytes bytes;
  if (!dml_python_read_bytes(input, &bytes)) return NULL;
  uint8_t digest[32]; dml_service_error error = {0};
  dml_service_code code = dml_operation_digest(bytes, digest, &error);
  if (code != DML_SERVICE_OK) return dml_python_raise_service(self, code, &error);
  return PyBytes_FromStringAndSize((const char *)digest, sizeof(digest));
}

int dml_python_register_operation(PyObject *module) {
  static PyMethodDef methods[] = {
    {"operation_canonicalize", operation_canonicalize, METH_VARARGS, NULL},
    {"operation_digest", operation_digest, METH_O, NULL},
    {NULL, NULL, 0, NULL}
  };
  return PyModule_AddFunctions(module, methods) < 0 ||
      PyModule_AddIntConstant(module, "OPERATION_MAX_SIZE", DML_OPERATION_MAX_SIZE) < 0 ||
      PyModule_AddIntConstant(module, "OPERATION_MARKER_MAX_SIZE", DML_OPERATION_MARKER_MAX_SIZE) < 0 ? -1 : 0;
}
