#define PY_SSIZE_T_CLEAN
#include "core_internal.h"
#include "dml/endpoint.h"
#include <string.h>
#define ENDPOINT_CAPSULE "daggerml.endpoint"
typedef struct {
  dml_endpoint *native;
  unsigned long thread;
} endpoint_handle;
static int protocol_read(const char *name, dml_endpoint_protocol *out) {
  if (!strcmp(name, "ssh"))
    *out = DML_ENDPOINT_SSH;
  else if (!strcmp(name, "repository"))
    *out = DML_ENDPOINT_REPOSITORY;
  else if (!strcmp(name, "cas-store"))
    *out = DML_ENDPOINT_CAS_STORE;
  else {
    PyErr_SetString(PyExc_ValueError, "unknown endpoint protocol");
    return 0;
  }
  return 1;
}
static PyObject *validate_capabilities(PyObject *self, PyObject *args) {
  const char *name;
  PyObject *value;
  dml_bytes bytes;
  dml_endpoint_protocol protocol;
  if (!PyArg_ParseTuple(args, "sO:endpoint_validate_capabilities", &name,
                        &value) ||
      !protocol_read(name, &protocol) || !dml_python_read_bytes(value, &bytes))
    return NULL;
  dml_service_error error = {0};
  dml_service_code code =
      dml_endpoint_validate_capabilities(protocol, bytes, &error);
  if (code)
    return dml_python_raise_service(self, code, &error);
  Py_RETURN_NONE;
}
static PyObject *validate_result(PyObject *self, PyObject *args) {
  const char *operation;
  Py_ssize_t length;
  PyObject *value;
  dml_bytes bytes;
  if (!PyArg_ParseTuple(args, "s#O:endpoint_validate_result", &operation,
                        &length, &value) ||
      !dml_python_read_bytes(value, &bytes))
    return NULL;
  dml_service_error error = {0};
  dml_service_code code = dml_endpoint_validate_result(
      (dml_bytes){(const uint8_t *)operation, (size_t)length}, bytes, &error);
  if (code)
    return dml_python_raise_service(self, code, &error);
  Py_RETURN_NONE;
}
static PyObject *validate_request(PyObject *self, PyObject *args) {
  const char *name;
  PyObject *value;
  dml_bytes bytes;
  dml_endpoint_protocol protocol;
  if (!PyArg_ParseTuple(args, "sO:endpoint_validate_request", &name, &value) ||
      !protocol_read(name, &protocol) || !dml_python_read_bytes(value, &bytes))
    return NULL;
  dml_service_error error = {0};
  dml_service_code code =
      dml_endpoint_validate_request(protocol, bytes, &error);
  if (code)
    return dml_python_raise_service(self, code, &error);
  Py_RETURN_NONE;
}
static PyObject *validate_reply(PyObject *self, PyObject *args) {
  const char *name;
  PyObject *request, *value;
  dml_bytes req, bytes;
  dml_endpoint_protocol protocol;
  if (!PyArg_ParseTuple(args, "sOO:endpoint_validate_reply", &name, &request,
                        &value) ||
      !protocol_read(name, &protocol) ||
      !dml_python_read_bytes(request, &req) ||
      !dml_python_read_bytes(value, &bytes))
    return NULL;
  dml_service_error error = {0};
  dml_service_code code =
      dml_endpoint_validate_reply(protocol, req, bytes, &error);
  if (code)
    return dml_python_raise_service(self, code, &error);
  Py_RETURN_NONE;
}
static void destroy_endpoint(PyObject *capsule) {
  endpoint_handle *h = PyCapsule_GetPointer(capsule, ENDPOINT_CAPSULE);
  if (!h) {
    PyErr_Clear();
    return;
  }
  dml_endpoint_destroy(h->native);
  PyMem_Free(h);
}
static endpoint_handle *get_endpoint(PyObject *capsule, bool allow_closed) {
  endpoint_handle *h = PyCapsule_GetPointer(capsule, ENDPOINT_CAPSULE);
  if (!h)
    return NULL;
  if (h->thread != PyThread_get_thread_ident()) {
    PyErr_SetString(PyExc_RuntimeError, "endpoint used from another thread");
    return NULL;
  }
  if (!h->native && !allow_closed) {
    PyErr_SetString(PyExc_RuntimeError, "endpoint is closed");
    return NULL;
  }
  return h;
}
static int unsigned_read(PyObject *value, unsigned long long maximum,
                         unsigned long long *out) {
  if (!PyLong_CheckExact(value)) {
    PyErr_SetString(PyExc_TypeError,
                    "endpoint options must be integers, not bool");
    return 0;
  }
  unsigned long long number = PyLong_AsUnsignedLongLong(value);
  if (PyErr_Occurred())
    return 0;
  if (number > maximum) {
    PyErr_SetString(PyExc_OverflowError, "endpoint option range");
    return 0;
  }
  *out = number;
  return 1;
}
static PyObject *endpoint_open(PyObject *self, PyObject *args) {
  PyObject *path, *encoded = NULL, *map_value, *grant_value, *ttl_value;
  unsigned long long map_size, grants, ttl;
  const char *name = "ssh";
  dml_endpoint_protocol protocol;
  if (!PyArg_ParseTuple(args, "OOOO|s:endpoint_open", &path, &map_value,
                        &grant_value, &ttl_value, &name) ||
      !protocol_read(name, &protocol) ||
      !unsigned_read(map_value, SIZE_MAX, &map_size) ||
      !unsigned_read(grant_value, UINT32_MAX, &grants) ||
      !unsigned_read(ttl_value, UINT64_MAX, &ttl))
    return NULL;
  if (!PyUnicode_FSConverter(path, &encoded))
    return NULL;
  if (memchr(PyBytes_AS_STRING(encoded), 0,
             (size_t)PyBytes_GET_SIZE(encoded))) {
    Py_DECREF(encoded);
    PyErr_SetString(PyExc_ValueError, "endpoint path contains NUL");
    return NULL;
  }
  endpoint_handle *h = PyMem_Calloc(1, sizeof(*h));
  if (!h) {
    Py_DECREF(encoded);
    return PyErr_NoMemory();
  }
  h->thread = PyThread_get_thread_ident();
  PyObject *capsule = PyCapsule_New(h, ENDPOINT_CAPSULE, destroy_endpoint);
  if (!capsule) {
    PyMem_Free(h);
    Py_DECREF(encoded);
    return NULL;
  }
  dml_endpoint_options options = {PyBytes_AS_STRING(encoded), (size_t)map_size,
                                  (uint32_t)grants, (uint64_t)ttl, protocol};
  dml_service_error error = {0};
  dml_service_code code = dml_endpoint_create(&options, &h->native, &error);
  Py_DECREF(encoded);
  if (code) {
    Py_DECREF(capsule);
    return dml_python_raise_service(self, code, &error);
  }
  return capsule;
}
static PyObject *endpoint_close(PyObject *self, PyObject *arg) {
  (void)self;
  endpoint_handle *h = get_endpoint(arg, true);
  if (!h)
    return NULL;
  dml_endpoint_destroy(h->native);
  h->native = NULL;
  Py_RETURN_NONE;
}
static PyObject *action_copy(const dml_endpoint_action *action) {
  const char *names[] = {"done", "reply", "read", "write", "close"};
  if (action->bytes.len > PY_SSIZE_T_MAX)
    return PyErr_NoMemory();
  PyObject *bytes = PyBytes_FromStringAndSize((const char *)action->bytes.data,
                                              (Py_ssize_t)action->bytes.len);
  if (!bytes)
    return NULL;
  PyObject *result = Py_BuildValue("sOn", names[action->kind], bytes,
                                   (Py_ssize_t)action->size);
  Py_DECREF(bytes);
  return result;
}
static PyObject *endpoint_event(PyObject *self, PyObject *args, bool advance) {
  PyObject *capsule, *value;
  dml_bytes bytes;
  if (!PyArg_ParseTuple(args, "OO:endpoint_event", &capsule, &value) ||
      !dml_python_read_bytes(value, &bytes))
    return NULL;
  endpoint_handle *h = get_endpoint(capsule, false);
  if (!h)
    return NULL;
  dml_endpoint_action action = {0};
  dml_service_error error = {0};
  dml_service_code code =
      advance ? dml_endpoint_advance(h->native, bytes, &action, &error)
              : dml_endpoint_request(h->native, bytes, &action, &error);
  if (code)
    return dml_python_raise_service(self, code, &error);
  return action_copy(&action);
}
static PyObject *endpoint_request(PyObject *self, PyObject *args) {
  return endpoint_event(self, args, false);
}
static PyObject *endpoint_advance(PyObject *self, PyObject *args) {
  return endpoint_event(self, args, true);
}
int dml_python_register_endpoint(PyObject *module) {
  static PyMethodDef methods[] = {
      {"endpoint_validate_capabilities", validate_capabilities, METH_VARARGS,
       NULL},
      {"endpoint_validate_result", validate_result, METH_VARARGS, NULL},
      {"endpoint_validate_request", validate_request, METH_VARARGS, NULL},
      {"endpoint_validate_reply", validate_reply, METH_VARARGS, NULL},
      {"endpoint_open", endpoint_open, METH_VARARGS, NULL},
      {"endpoint_close", endpoint_close, METH_O, NULL},
      {"endpoint_request", endpoint_request, METH_VARARGS, NULL},
      {"endpoint_advance", endpoint_advance, METH_VARARGS, NULL},
      {NULL, NULL, 0, NULL}};
  return PyModule_AddFunctions(module, methods);
}
