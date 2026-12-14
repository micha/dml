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
#define DRIVER_CAPSULE DML_PYTHON_MODULE_NAME ".sync_driver"
typedef struct { dml_sync *native; PyObject *repository; unsigned long thread; int busy; } driver_handle;
static driver_handle *get_driver(PyObject *capsule, bool closed) {
  if (!PyCapsule_IsValid(capsule, DRIVER_CAPSULE)) {
    PyErr_SetString(PyExc_TypeError, "expected sync driver handle"); return NULL;
  }
  driver_handle *h = PyCapsule_GetPointer(capsule, DRIVER_CAPSULE);
  if (h->thread != PyThread_get_thread_ident()) {
    PyErr_SetString(PyExc_RuntimeError, "sync driver used from another thread"); return NULL;
  }
  if (h->busy || (!closed && !h->native)) {
    PyErr_SetString(PyExc_RuntimeError, h->busy ? "sync driver is busy" : "sync driver is closed"); return NULL;
  }
  return h;
}
static void destroy_driver(PyObject *capsule) {
  driver_handle *h = PyCapsule_GetPointer(capsule, DRIVER_CAPSULE);
  if (!h) { PyErr_Clear(); return; }
  dml_sync_destroy(h->native); dml_python_repo_release(h->repository); PyMem_Free(h);
}
static int driver_path(PyObject *value, PyObject **out) {
  if (value == Py_None) return 1;
  if (!PyUnicode_FSConverter(value, out)) return 0;
  if (memchr(PyBytes_AS_STRING(*out), '\0', (size_t)PyBytes_GET_SIZE(*out))) {
    Py_CLEAR(*out); PyErr_SetString(PyExc_ValueError, "sync path contains NUL"); return 0;
  }
  return 1;
}
static PyObject *driver_open(PyObject *self, PyObject *args, PyObject *kwargs) {
  static char *keys[] = {"intent", "directory", "state_directory", "protocol", "lookup",
      "piece_budget", "destination_identity", "manifest_path", "push", "batch_max",
      "selection", "target", "verify_source", "repository", "pack_cache", "import_map_size", NULL};
  PyObject *intent, *directory, *state = Py_None, *lookup = Py_False, *budget = Py_None,
      *identity = Py_None, *manifest = Py_None, *push = Py_False, *batch_max = Py_None,
      *selection = Py_None, *target = Py_None, *verify_source = Py_False,
      *repository = Py_None, *pack_cache = Py_None, *import_map_size = NULL;
  const char *protocol = "ssh";
  if (!PyArg_ParseTupleAndKeywords(args, kwargs, "OO|OsOOOOOOOOOOOO:sync_driver_open", keys,
      &intent, &directory, &state, &protocol, &lookup, &budget, &identity, &manifest, &push, &batch_max,
      &selection, &target, &verify_source, &repository, &pack_cache, &import_map_size)) return NULL;
  if (!PyBool_Check(lookup) || !PyBool_Check(push) || !PyBool_Check(verify_source) ||
      (budget != Py_None && !PyLong_CheckExact(budget)) ||
      (batch_max != Py_None && !PyLong_CheckExact(batch_max)) ||
      (import_map_size != NULL && !PyLong_CheckExact(import_map_size))) {
    PyErr_SetString(PyExc_TypeError, "sync flags must be bool; budget/batch/import capacity must be exact integers"); return NULL;
  }
  dml_sync_options options = {0};
  if (!strcmp(protocol, "ssh")) options.protocol = DML_ENDPOINT_SSH;
  else if (!strcmp(protocol, "repository")) options.protocol = DML_ENDPOINT_REPOSITORY;
  else if (!strcmp(protocol, "cas-store")) options.protocol = DML_ENDPOINT_CAS_STORE;
  else { PyErr_SetString(PyExc_ValueError, "unknown sync protocol"); return NULL; }
  if ((intent != Py_None && !dml_python_read_bytes(intent, &options.intent)) ||
      (identity != Py_None && !dml_python_read_bytes(identity, &options.destination_identity)) ||
      (selection != Py_None && !dml_python_read_bytes(selection, &options.selection)) ||
      (target != Py_None && !dml_python_read_bytes(target, &options.target))) return NULL;
  options.select_only = selection != Py_None;
  options.transfer_only = intent == Py_None && !options.select_only;
  options.verify_source = verify_source == Py_True;
  options.lookup_only = lookup == Py_True; options.push = push == Py_True;
  if (budget != Py_None) {
    options.bounded_budget = true; options.piece_budget = PyLong_AsUnsignedLongLong(budget);
    if (PyErr_Occurred()) return NULL;
  }
  if (batch_max != Py_None) {
    options.probe_max = PyLong_AsSize_t(batch_max);
    if (PyErr_Occurred()) return NULL;
  }
  if (import_map_size != NULL) {
    options.import_map_size = PyLong_AsSize_t(import_map_size);
    if (PyErr_Occurred()) return NULL;
  }
  PyObject *a = NULL, *b = NULL, *c = NULL, *d = NULL;
  if (!driver_path(directory, &a) || !driver_path(state, &b) || !driver_path(manifest, &c) ||
      !driver_path(pack_cache, &d)) goto fail;
  options.directory = a ? PyBytes_AS_STRING(a) : NULL;
  options.state_directory = b ? PyBytes_AS_STRING(b) : NULL;
  options.manifest_path = c ? PyBytes_AS_STRING(c) : NULL;
  options.pack_cache = d ? PyBytes_AS_STRING(d) : NULL;
  driver_handle *h = PyMem_Calloc(1, sizeof(*h));
  if (!h) { PyErr_NoMemory(); goto fail; }
  h->thread = PyThread_get_thread_ident();
  if (repository != Py_None) {
    if (!dml_python_repo_acquire(repository, &options.repository)) { PyMem_Free(h); goto fail; }
    h->repository = repository;
  }
  PyObject *result = PyCapsule_New(h, DRIVER_CAPSULE, destroy_driver);
  if (!result) { dml_python_repo_release(h->repository); PyMem_Free(h); goto fail; }
  if (!dml_python_repo_enter(h->repository)) { Py_DECREF(result); goto fail; }
  dml_service_error error = {0}; h->busy = 1;
  dml_service_code code = dml_sync_create(&options, &h->native, &error);
  h->busy = 0; dml_python_repo_leave(h->repository);
  Py_XDECREF(a); Py_XDECREF(b); Py_XDECREF(c); Py_XDECREF(d);
  if (code) { Py_DECREF(result); return dml_python_raise_service(self, code, &error); }
  return result;
fail:
  Py_XDECREF(a); Py_XDECREF(b); Py_XDECREF(c); Py_XDECREF(d); return NULL;
}
static PyObject *driver_close(PyObject *self, PyObject *capsule) {
  (void)self; driver_handle *h = get_driver(capsule, true); if (!h) return NULL;
  if (!dml_python_repo_enter(h->repository)) return NULL;
  dml_sync_destroy(h->native); h->native = NULL;
  dml_python_repo_leave(h->repository);
  dml_python_repo_release(h->repository); h->repository = NULL;
  Py_RETURN_NONE;
}
static PyObject *driver_next(PyObject *self, PyObject *capsule) {
  driver_handle *h = get_driver(capsule, false); if (!h) return NULL;
  if (!dml_python_repo_enter(h->repository)) return NULL;
  dml_sync_action action = {0}; dml_service_error error = {0}; h->busy = 1;
  dml_service_code code = dml_sync_next_action(h->native, &action, &error);
  h->busy = 0; dml_python_repo_leave(h->repository);
  if (code) return dml_python_raise_service(self, code, &error);
  PyObject *rows = PyTuple_New(action.rows ? (Py_ssize_t)action.count : 0);
  if (!rows) return NULL;
  for (size_t i = 0; action.rows && i < action.count; ++i) {
    const dml_manifest_row *r = action.rows + i;
    PyObject *row = Py_BuildValue("(iy#y#K)", (int)r->kind, r->id.bytes, (Py_ssize_t)16,
        r->sha256, (Py_ssize_t)32, (unsigned long long)r->size);
    if (!row) { Py_DECREF(rows); return NULL; }
    PyTuple_SET_ITEM(rows, (Py_ssize_t)i, row);
  }
  PyObject *packs = PyTuple_New(action.packs ? (Py_ssize_t)action.count : 0);
  if (!packs) { Py_DECREF(rows); return NULL; }
  for (size_t i = 0; action.packs && i < action.count; ++i) {
    PyObject *pack = dml_python_pack_info(action.packs+i);
    if (!pack) { Py_DECREF(rows); Py_DECREF(packs); return NULL; }
    PyTuple_SET_ITEM(packs, (Py_ssize_t)i, pack);
  }
  dml_buffer metadata = {0}, etag = {0};
  if (action.snapshot && !action.metadata.len) {
    code = dml_cas_snapshot_metadata(action.snapshot, &metadata, &error);
    if (!code) code = dml_cas_snapshot_etag(action.snapshot, &etag, &error);
  }
  PyObject *data = NULL, *guard = NULL, *out = NULL;
  if (!code) {
    dml_bytes payload = action.metadata.len ? action.metadata : (dml_bytes){metadata.data, metadata.len};
    data = (action.snapshot || action.metadata.len) ?
        PyBytes_FromStringAndSize((const char *)payload.data, (Py_ssize_t)payload.len) : Py_NewRef(Py_None);
    dml_bytes original = action.etag.len ? action.etag : (dml_bytes){etag.data, etag.len};
    guard = original.len ? PyBytes_FromStringAndSize((const char *)original.data, (Py_ssize_t)original.len) : Py_NewRef(Py_None);
    if (data && guard) out = Py_BuildValue("{s:s,s:K,s:O,s:O,s:z,s:y#,s:y#,s:O,s:O,s:O,s:O,s:O,s:s,s:s,s:O,s:O,s:K,s:K,s:O}",
        "kind", dml_sync_action_name(action.kind), "sequence", (unsigned long long)action.sequence,
        "rows", rows, "packs", packs,
        "path", action.path, "intent", action.intent.data, (Py_ssize_t)action.intent.len,
        "selection", action.selection.data, (Py_ssize_t)action.selection.len,
        "metadata", data, "etag", guard, "push", action.push ? Py_True : Py_False,
        "attempted", action.attempted ? Py_True : Py_False,
        "acknowledged", action.acknowledged ? Py_True : Py_False,
        "outcome", dml_sync_outcome_name(action.outcome), "failure", dml_service_code_name(action.failure),
        "manifest", action.manifest ? Py_True : Py_False, "ranged", action.ranged ? Py_True : Py_False,
        "range_start", (unsigned long long)action.range_start, "range_end", (unsigned long long)action.range_end,
        "recheck", action.recheck ? Py_True : Py_False);
  }
  dml_buffer_free(&metadata); dml_buffer_free(&etag);
  Py_DECREF(rows); Py_DECREF(packs); Py_XDECREF(data); Py_XDECREF(guard);
  if (code) return dml_python_raise_service(self, code, &error);
  return out;
}
static PyObject *driver_event(PyObject *self, PyObject *args, PyObject *kwargs) {
  static char *keys[] = {"handle", "sequence", "event", "bytes", "etag", "available", "failure",
      "close_ack", "eof", "exit_ok", "reaped", "created", NULL};
  PyObject *capsule, *sequence, *bytes = Py_None, *etag = Py_None, *available = Py_None,
      *ack = Py_False, *eof = Py_False, *exit_ok = Py_False, *reaped = Py_False, *created = Py_False;
  const char *name, *failure = "ok";
  if (!PyArg_ParseTupleAndKeywords(args, kwargs, "OOs|OOOsOOOOO:sync_driver_event", keys,
      &capsule, &sequence, &name, &bytes, &etag, &available, &failure, &ack, &eof, &exit_ok, &reaped, &created)) return NULL;
  if (!PyLong_CheckExact(sequence) || !PyBool_Check(ack) || !PyBool_Check(eof) ||
      !PyBool_Check(exit_ok) || !PyBool_Check(reaped) || !PyBool_Check(created)) {
    PyErr_SetString(PyExc_TypeError, "sync event requires integer sequence and bool close flags"); return NULL;
  }
  static const char *const names[] = {"complete", "capabilities", "found", "not_found", "metadata",
      "available", "attempt", "closed", "finish", "failure", "cancel", "integrated", "selected"};
  size_t i = 0;
  for (; i < sizeof(names)/sizeof(*names); ++i) if (!strcmp(name, names[i])) break;
  if (i == sizeof(names)/sizeof(*names)) { PyErr_SetString(PyExc_ValueError, "unknown sync event"); return NULL; }
  dml_sync_event event = {.kind = (dml_sync_event_kind)i};
  event.sequence = PyLong_AsUnsignedLongLong(sequence); if (PyErr_Occurred()) return NULL;
  if ((bytes != Py_None && !dml_python_read_bytes(bytes, &event.bytes)) ||
      (etag != Py_None && !dml_python_read_bytes(etag, &event.etag))) return NULL;
  bool flags[DML_ENDPOINT_BATCH_MAX];
  if (available != Py_None) {
    if (!PyTuple_CheckExact(available) || PyTuple_GET_SIZE(available) > DML_ENDPOINT_BATCH_MAX) {
      PyErr_SetString(PyExc_TypeError, "sync availability must be a tuple of at most 256 bools"); return NULL;
    }
    event.count = (size_t)PyTuple_GET_SIZE(available); event.available = flags;
    for (size_t j = 0; j < event.count; ++j) {
      PyObject *flag = PyTuple_GET_ITEM(available, (Py_ssize_t)j);
      if (!PyBool_Check(flag)) { PyErr_SetString(PyExc_TypeError, "sync availability entries must be bool"); return NULL; }
      flags[j] = flag == Py_True;
    }
  }
  for (i = 0; i <= DML_SERVICE_CORE_ERROR; ++i) if (!strcmp(failure, dml_service_code_name((dml_service_code)i))) break;
  if (i > DML_SERVICE_CORE_ERROR) { PyErr_SetString(PyExc_ValueError, "unknown sync service failure"); return NULL; }
  event.failure = (dml_service_code)i;
  event.close_ack = ack == Py_True; event.eof = eof == Py_True;
  event.exit_ok = exit_ok == Py_True; event.reaped = reaped == Py_True;
  event.created = created == Py_True;
  driver_handle *h = get_driver(capsule, false); if (!h) return NULL;
  if (!dml_python_repo_enter(h->repository)) return NULL;
  dml_service_error error = {0}; h->busy = 1;
  dml_service_code code = dml_sync_accept_event(h->native, &event, &error);
  h->busy = 0; dml_python_repo_leave(h->repository);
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
      {"sync_driver_open", _PyCFunction_CAST(driver_open), METH_VARARGS | METH_KEYWORDS, NULL},
      {"sync_driver_next", driver_next, METH_O, NULL},
      {"sync_driver_event", _PyCFunction_CAST(driver_event), METH_VARARGS | METH_KEYWORDS, NULL},
      {"sync_driver_close", driver_close, METH_O, NULL},
      {NULL, NULL, 0, NULL}};
  return PyModule_AddFunctions(module, methods);
}
