#define PY_SSIZE_T_CLEAN
#include "core_internal.h"
#include "dml/sync.h"
#include <string.h>

#define OUTCOME_CAPSULE "daggerml.sync_outcome"
typedef struct {
  dml_sync_outcome *native;
  unsigned long thread;
} outcome_handle;
static const char *const event_names[] = {
    "read_request", "mutation_attempt", "close_request", "reply_ack",
    "reply_reject", "reply_uncertain", "terminal_reject", "close_ack", "eof",
    "exit_ok", "exit_failed", "transport", "framing", "timeout", "cancel",
    "noise", "close_failed", "finish"};
static outcome_handle *get_outcome(PyObject *capsule, bool allow_closed) {
  outcome_handle *h = PyCapsule_GetPointer(capsule, OUTCOME_CAPSULE);
  if (!h) return NULL;
  if (h->thread != PyThread_get_thread_ident()) {
    PyErr_SetString(PyExc_RuntimeError, "session outcome used from another thread");
    return NULL;
  }
  if (!allow_closed && !h->native) {
    PyErr_SetString(PyExc_RuntimeError, "session outcome is closed");
    return NULL;
  }
  return h;
}
static void destroy_outcome(PyObject *capsule) {
  outcome_handle *h = PyCapsule_GetPointer(capsule, OUTCOME_CAPSULE);
  if (!h) { PyErr_Clear(); return; }
  dml_sync_outcome_destroy(h->native);
  PyMem_Free(h);
}
static PyObject *outcome_open(PyObject *self, PyObject *unused) {
  (void)unused;
  outcome_handle *h = PyMem_Calloc(1, sizeof(*h));
  if (!h) return PyErr_NoMemory();
  h->thread = PyThread_get_thread_ident();
  PyObject *capsule = PyCapsule_New(h, OUTCOME_CAPSULE, destroy_outcome);
  if (!capsule) { PyMem_Free(h); return NULL; }
  dml_service_error error = {0};
  dml_service_code code = dml_sync_outcome_create(&h->native, &error);
  if (code) {
    Py_DECREF(capsule);
    return dml_python_raise_service(self, code, &error);
  }
  return capsule;
}
static PyObject *outcome_close(PyObject *self, PyObject *capsule) {
  (void)self;
  outcome_handle *h = get_outcome(capsule, true);
  if (!h) return NULL;
  dml_sync_outcome_destroy(h->native);
  h->native = NULL;
  Py_RETURN_NONE;
}
static PyObject *outcome_event(PyObject *self, PyObject *args) {
  PyObject *capsule;
  const char *name;
  if (!PyArg_ParseTuple(args, "Os:sync_outcome_event", &capsule, &name))
    return NULL;
  outcome_handle *h = get_outcome(capsule, false);
  if (!h) return NULL;
  size_t i = 0;
  for (; i < sizeof(event_names) / sizeof(*event_names); ++i)
    if (!strcmp(name, event_names[i])) break;
  if (i == sizeof(event_names) / sizeof(*event_names)) {
    PyErr_SetString(PyExc_ValueError, "unknown session outcome event");
    return NULL;
  }
  dml_service_error error = {0};
  dml_service_code code = dml_sync_outcome_event(
      h->native, (dml_sync_outcome_event_kind)i, &error);
  if (code) return dml_python_raise_service(self, code, &error);
  Py_RETURN_NONE;
}
static PyObject *outcome_info(PyObject *self, PyObject *capsule) {
  outcome_handle *h = get_outcome(capsule, false);
  if (!h) return NULL;
  dml_sync_outcome_info info = {0};
  dml_service_error error = {0};
  dml_service_code code = dml_sync_outcome_inspect(h->native, &info, &error);
  if (code) return dml_python_raise_service(self, code, &error);
  return Py_BuildValue("{s:O,s:O,s:O,s:z,s:s}",
      "attempted", info.attempted ? Py_True : Py_False,
      "finalized", info.finalized ? Py_True : Py_False,
      "uncertain", info.uncertain ? Py_True : Py_False,
      "outcome", info.finalized ? dml_sync_outcome_name(info.outcome) : NULL,
      "failure", dml_service_code_name(info.failure));
}
static PyObject *outcome_request(PyObject *self, PyObject *args) {
  PyObject *capsule;
  const char *operation;
  Py_ssize_t size;
  if (!PyArg_ParseTuple(args, "Os#:sync_outcome_request", &capsule, &operation, &size))
    return NULL;
  outcome_handle *h = get_outcome(capsule, false);
  if (!h) return NULL;
  dml_service_error error = {0};
  dml_service_code code = dml_sync_outcome_request(h->native,
      (dml_bytes){(const uint8_t *)operation, (size_t)size}, &error);
  if (code) return dml_python_raise_service(self, code, &error);
  Py_RETURN_NONE;
}
static PyObject *outcome_reply(PyObject *self, PyObject *args) {
  PyObject *capsule, *terminal = Py_False, *published = Py_True;
  const char *status = NULL;
  Py_ssize_t size = 0;
  if (!PyArg_ParseTuple(args, "O|z#OO:sync_outcome_reply", &capsule, &status,
                        &size, &terminal, &published)) return NULL;
  if (!PyBool_Check(terminal) || !PyBool_Check(published)) {
    PyErr_SetString(PyExc_TypeError, "session reply flags must be bool");
    return NULL;
  }
  outcome_handle *h = get_outcome(capsule, false);
  if (!h) return NULL;
  dml_service_error error = {0};
  dml_service_code code = dml_sync_outcome_reply(h->native,
      (dml_bytes){(const uint8_t *)status, (size_t)size}, terminal == Py_True,
      published == Py_True, &error);
  if (code) return dml_python_raise_service(self, code, &error);
  Py_RETURN_NONE;
}
int dml_python_register_sync(PyObject *module) {
  static PyMethodDef methods[] = {
      {"sync_outcome_open", outcome_open, METH_NOARGS, NULL},
      {"sync_outcome_close", outcome_close, METH_O, NULL},
      {"sync_outcome_event", outcome_event, METH_VARARGS, NULL},
      {"sync_outcome_request", outcome_request, METH_VARARGS, NULL},
      {"sync_outcome_reply", outcome_reply, METH_VARARGS, NULL},
      {"sync_outcome_info", outcome_info, METH_O, NULL},
      {NULL, NULL, 0, NULL}};
  return PyModule_AddFunctions(module, methods);
}
