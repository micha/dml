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

#define OPERATION_CAPSULE DML_PYTHON_MODULE_NAME ".operation"
typedef struct { dml_operation_handle *value; } operation_owner;

static operation_owner *owner_get(PyObject *value) {
  if (!PyCapsule_IsValid(value, OPERATION_CAPSULE)) {
    PyErr_SetString(PyExc_TypeError, "expected operation handle"); return NULL;
  }
  return PyCapsule_GetPointer(value, OPERATION_CAPSULE);
}
static dml_operation_handle *operation_get(PyObject *value) {
  operation_owner *owner = owner_get(value);
  if (owner == NULL) return NULL;
  if (owner->value == NULL) PyErr_SetString(PyExc_RuntimeError, "operation is closed");
  return owner->value;
}
static void owner_destroy(PyObject *value) {
  operation_owner *owner = owner_get(value);
  if (owner != NULL) { dml_operation_destroy(owner->value); PyMem_Free(owner); }
  else PyErr_Clear();
}
static int path_read(PyObject *value, PyObject **out) {
  if (!PyUnicode_FSConverter(value, out)) return 0;
  if (memchr(PyBytes_AS_STRING(*out), '\0', (size_t)PyBytes_GET_SIZE(*out))) {
    Py_CLEAR(*out); PyErr_SetString(PyExc_ValueError, "operation path contains NUL"); return 0;
  }
  return 1;
}
static PyObject *info_copy(const dml_operation_info *info) {
  static const char *const names[] = {"paused", "pre_mutation_failed", "outcome_unknown", "acknowledged", "completed"};
  if ((unsigned)info->classification >= sizeof(names)/sizeof(*names)) {
    PyErr_SetString(PyExc_RuntimeError, "invalid native operation classification"); return NULL;
  }
  return Py_BuildValue("{s:s,s:O,s:O,s:O,s:O}", "classification", names[info->classification],
      "bound", info->bound ? Py_True : Py_False, "attempted", info->attempted ? Py_True : Py_False,
      "acknowledged", info->acknowledged ? Py_True : Py_False, "completed", info->completed ? Py_True : Py_False);
}
static PyObject *operation_path_identity(PyObject *self, PyObject *args) {
  PyObject *path, *repository = Py_False, *encoded = NULL;
  if (!PyArg_ParseTuple(args, "O|O:operation_path_identity", &path, &repository)) return NULL;
  if (!PyBool_Check(repository)) { PyErr_SetString(PyExc_TypeError, "repository must be bool"); return NULL; }
  if (!path_read(path, &encoded)) return NULL;
  dml_buffer out = {0}; dml_service_error error = {0};
  dml_service_code code = dml_operation_path_identity(PyBytes_AS_STRING(encoded), repository == Py_True, &out, &error);
  Py_DECREF(encoded);
  if (code != DML_SERVICE_OK) return dml_python_raise_service(self, code, &error);
  PyObject *result = PyBytes_FromStringAndSize((const char *)out.data, (Py_ssize_t)out.len);
  dml_buffer_free(&out); return result;
}
static PyObject *operation_open(PyObject *self, PyObject *path, PyObject *input, int create) {
  PyObject *encoded = NULL; dml_bytes bytes = {0};
  if (!path_read(path, &encoded)) return NULL;
  if (create && !dml_python_read_bytes(input, &bytes)) { Py_DECREF(encoded); return NULL; }
  operation_owner *owner = PyMem_Calloc(1, sizeof(*owner));
  if (owner == NULL) { Py_DECREF(encoded); return PyErr_NoMemory(); }
  /* Allocate the owning Python result before any durable native create. */
  PyObject *result = PyCapsule_New(owner, OPERATION_CAPSULE, owner_destroy);
  if (result == NULL) { Py_DECREF(encoded); PyMem_Free(owner); return NULL; }
  dml_service_error error = {0};
  dml_service_code code = create ? dml_operation_create(PyBytes_AS_STRING(encoded), bytes, &owner->value, &error) :
      dml_operation_load(PyBytes_AS_STRING(encoded), &owner->value, &error);
  Py_DECREF(encoded);
  if (code != DML_SERVICE_OK) { Py_DECREF(result); return dml_python_raise_service(self, code, &error); }
  return result;
}
static PyObject *operation_create(PyObject *self, PyObject *args) {
  PyObject *path, *input;
  if (!PyArg_ParseTuple(args, "OO:operation_create", &path, &input)) return NULL;
  return operation_open(self, path, input, 1);
}
static PyObject *operation_load(PyObject *self, PyObject *path) { return operation_open(self, path, NULL, 0); }
static PyObject *operation_close(PyObject *self, PyObject *value) {
  (void)self; operation_owner *owner = owner_get(value); if (owner == NULL) return NULL;
  dml_operation_destroy(owner->value); owner->value = NULL; Py_RETURN_NONE;
}
static PyObject *operation_intent(PyObject *self, PyObject *value) {
  dml_operation_handle *handle = operation_get(value); if (handle == NULL) return NULL;
  dml_buffer out = {0}; dml_service_error error = {0};
  dml_service_code code = dml_operation_intent_copy(handle, &out, &error);
  if (code != DML_SERVICE_OK) return dml_python_raise_service(self, code, &error);
  PyObject *result = PyBytes_FromStringAndSize((const char *)out.data, (Py_ssize_t)out.len);
  dml_buffer_free(&out); return result;
}
static PyObject *operation_inspect(PyObject *self, PyObject *value) {
  dml_operation_handle *handle = operation_get(value); if (handle == NULL) return NULL;
  dml_operation_info info = {0}; dml_service_error error = {0};
  dml_service_code code = dml_operation_inspect(handle, &info, &error);
  return code == DML_SERVICE_OK ? info_copy(&info) : dml_python_raise_service(self, code, &error);
}
static PyObject *operation_classify(PyObject *self, PyObject *args) {
  PyObject *input, *binding = Py_None, *attempt = Py_None, *ack = Py_None, *complete = Py_None, *lifecycle = Py_None;
  if (!PyArg_ParseTuple(args, "O|OOOOO:operation_classify", &input, &binding, &attempt, &ack, &complete, &lifecycle)) return NULL;
  dml_bytes bytes; dml_operation_evidence evidence = {0};
  if (!dml_python_read_bytes(input, &bytes)) return NULL;
  PyObject *values[] = {binding, attempt, ack, complete, lifecycle};
  dml_bytes *spans[] = {&evidence.binding, &evidence.attempt, &evidence.acknowledged, &evidence.completed, &evidence.lifecycle};
  for (size_t i = 0; i < sizeof(values)/sizeof(*values); i++)
    if (values[i] != Py_None && !dml_python_read_bytes(values[i], spans[i])) return NULL;
  dml_operation_info info = {0}; dml_service_error error = {0};
  dml_service_code code = dml_operation_classify(bytes, &evidence, &info, &error);
  return code == DML_SERVICE_OK ? info_copy(&info) : dml_python_raise_service(self, code, &error);
}
static PyObject *operation_binding_call(PyObject *self, PyObject *args, int check) {
  PyObject *value, *receiver, *destination = Py_None;
  if (!PyArg_ParseTuple(args, "OO|O", &value, &receiver, &destination)) return NULL;
  dml_bytes a, b = {0};
  if (!dml_python_read_bytes(receiver, &a) || (destination != Py_None && !dml_python_read_bytes(destination, &b))) return NULL;
  dml_operation_handle *handle = operation_get(value); if (handle == NULL) return NULL;
  dml_service_error error = {0};
  dml_service_code code = check ? dml_operation_check_binding(handle, a, b, &error) : dml_operation_bind(handle, a, b, &error);
  if (code != DML_SERVICE_OK) return dml_python_raise_service(self, code, &error);
  Py_RETURN_NONE;
}
static PyObject *operation_bind(PyObject *self, PyObject *args) { return operation_binding_call(self, args, 0); }
static PyObject *operation_check_binding(PyObject *self, PyObject *args) { return operation_binding_call(self, args, 1); }
#define OPERATION_ACTION(name, native) \
static PyObject *name(PyObject *self, PyObject *value) { \
  dml_operation_handle *handle = operation_get(value); if (handle == NULL) return NULL; \
  dml_service_error error = {0}; \
  dml_service_code code = native(handle, &error); \
  if (code != DML_SERVICE_OK) return dml_python_raise_service(self, code, &error); \
  Py_RETURN_NONE; \
}
OPERATION_ACTION(operation_attempt, dml_operation_attempt)
OPERATION_ACTION(operation_acknowledge, dml_operation_acknowledge)
OPERATION_ACTION(operation_complete, dml_operation_complete)
OPERATION_ACTION(operation_pause, dml_operation_pause)
OPERATION_ACTION(operation_pre_mutation_failed, dml_operation_pre_mutation_failed)
OPERATION_ACTION(operation_unknown, dml_operation_unknown)
#undef OPERATION_ACTION

int dml_python_register_operation(PyObject *module) {
  static PyMethodDef methods[] = {
    {"operation_canonicalize", operation_canonicalize, METH_VARARGS, NULL},
    {"operation_digest", operation_digest, METH_O, NULL},
    {"operation_path_identity", operation_path_identity, METH_VARARGS, NULL},
    {"operation_create", operation_create, METH_VARARGS, NULL},
    {"operation_load", operation_load, METH_O, NULL},
    {"operation_close", operation_close, METH_O, NULL},
    {"operation_intent", operation_intent, METH_O, NULL},
    {"operation_inspect", operation_inspect, METH_O, NULL},
    {"operation_classify", operation_classify, METH_VARARGS, NULL},
    {"operation_bind", operation_bind, METH_VARARGS, NULL},
    {"operation_check_binding", operation_check_binding, METH_VARARGS, NULL},
    {"operation_attempt", operation_attempt, METH_O, NULL},
    {"operation_acknowledge", operation_acknowledge, METH_O, NULL},
    {"operation_complete", operation_complete, METH_O, NULL},
    {"operation_pause", operation_pause, METH_O, NULL},
    {"operation_pre_mutation_failed", operation_pre_mutation_failed, METH_O, NULL},
    {"operation_unknown", operation_unknown, METH_O, NULL},
    {NULL, NULL, 0, NULL}
  };
  return PyModule_AddFunctions(module, methods) < 0 ||
      PyModule_AddIntConstant(module, "OPERATION_MAX_SIZE", DML_OPERATION_MAX_SIZE) < 0 ||
      PyModule_AddIntConstant(module, "OPERATION_MARKER_MAX_SIZE", DML_OPERATION_MARKER_MAX_SIZE) < 0 ? -1 : 0;
}
