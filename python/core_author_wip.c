#define PY_SSIZE_T_CLEAN
#include "core_internal.h"
#include <string.h>

#define NODES_CAPSULE DML_PYTHON_MODULE_NAME ".author_nodes"
#define CAPTURE_CAPSULE DML_PYTHON_MODULE_NAME ".author_capture"
typedef struct { dml_author_nodes_plan *plan; uint64_t thread; } nodes_handle;
typedef struct { dml_author_capture *capture; PyObject *repo; uint64_t thread; } capture_handle;
static void *handle(PyObject *owner, const char *name, bool capture) {
  if (!PyCapsule_IsValid(owner, name)) {
    PyErr_SetString(PyExc_TypeError, "expected a native author handle"); return NULL;
  }
  void *p = PyCapsule_GetPointer(owner, name);
  uint64_t thread = capture ? ((capture_handle *)p)->thread : ((nodes_handle *)p)->thread;
  if (thread != PyThreadState_GetID(PyThreadState_Get())) {
    PyErr_SetString(PyExc_RuntimeError, "DML handle must be used on its creating thread"); return NULL;
  }
  return p;
}
static void destroy_nodes(PyObject *owner) {
  nodes_handle *h = PyCapsule_GetPointer(owner, NODES_CAPSULE);
  dml_author_nodes_plan_free(h->plan); PyMem_Free(h);
}
static void destroy_capture(PyObject *owner) {
  capture_handle *h = PyCapsule_GetPointer(owner, CAPTURE_CAPSULE);
  dml_author_capture_free(h->capture); Py_XDECREF(h->repo); PyMem_Free(h);
}
static PyObject *empty_capture(PyObject *repo) {
  capture_handle *h = PyMem_Calloc(1, sizeof(*h));
  if (h == NULL) return PyErr_NoMemory();
  h->thread = PyThreadState_GetID(PyThreadState_Get()); h->repo = Py_NewRef(repo);
  PyObject *owner = PyCapsule_New(h, CAPTURE_CAPSULE, destroy_capture);
  if (owner == NULL) { Py_DECREF(h->repo); PyMem_Free(h); }
  return owner;
}
static int index_value(PyObject *value, size_t *out) {
  if (!PyLong_CheckExact(value)) {
    PyErr_SetString(PyExc_TypeError, "node source indices require exact ints"); return 0;
  }
  *out = PyLong_AsSize_t(value); return !PyErr_Occurred();
}
static int integer(PyObject *value, unsigned long *out) {
  if (!PyLong_CheckExact(value)) {
    PyErr_SetString(PyExc_TypeError, "node kinds and roles require exact ints"); return 0;
  }
  *out = PyLong_AsUnsignedLong(value); return !PyErr_Occurred();
}
/* Conversion accepts exact frozen tuples/bytes only; it never invokes callbacks. */
static PyObject *nodes_plan(PyObject *self, PyObject *args) {
  PyObject *rows, *root_obj, *datums;
  if (!PyArg_ParseTuple(args, "OOO:author_nodes_plan", &rows, &root_obj, &datums)) return NULL;
  if (!PyTuple_CheckExact(rows) || !PyTuple_CheckExact(datums)) {
    PyErr_SetString(PyExc_TypeError, "node rows and datum plans require frozen tuples"); return NULL;
  }
  size_t root, n = (size_t)PyTuple_GET_SIZE(rows), nd = (size_t)PyTuple_GET_SIZE(datums);
  if (!index_value(root_obj, &root)) return NULL;
  if (n > DML_AUTHOR_MAX_VALUES || nd > DML_AUTHOR_MAX_VALUES ||
      n > SIZE_MAX / sizeof(dml_author_node) || nd > SIZE_MAX / sizeof(dml_author_plan *)) {
    PyErr_SetString(PyExc_OverflowError, "node plan exceeds native bounds"); return NULL;
  }
  dml_author_node *nodes = PyMem_Calloc(n ? n : 1, sizeof(*nodes));
  const dml_author_plan **plans = PyMem_Calloc(nd ? nd : 1, sizeof(*plans));
  size_t **sources = PyMem_Calloc(n ? n : 1, sizeof(*sources));
  PyObject *result = NULL;
  if (nodes == NULL || plans == NULL || sources == NULL) { PyErr_NoMemory(); goto done; }
  size_t total = 0;
  for (size_t i = 0; i < n; ++i) {
    PyObject *row = PyTuple_GET_ITEM(rows, (Py_ssize_t)i); unsigned long kind, node_kind, role;
    if (!PyTuple_CheckExact(row) || PyTuple_GET_SIZE(row) != 5) {
      PyErr_SetString(PyExc_TypeError, "node rows require (kind, target, node_kind, role, sources)"); goto done;
    }
    if (!integer(PyTuple_GET_ITEM(row, 0), &kind) ||
        !dml_python_read_id(PyTuple_GET_ITEM(row, 1), &nodes[i].target) ||
        !integer(PyTuple_GET_ITEM(row, 2), &node_kind) ||
        !integer(PyTuple_GET_ITEM(row, 3), &role)) goto done;
    if (kind > DML_AUTHOR_NODE_PROFILE || node_kind > UINT32_MAX || role > DML_PROFILE_WIP) {
      PyErr_SetString(PyExc_ValueError, "node kind or profile outside native bounds"); goto done;
    }
    nodes[i].kind = (dml_author_node_kind)kind; nodes[i].node_kind = (uint32_t)node_kind;
    nodes[i].role = (dml_profile_role)role;
    PyObject *children = PyTuple_GET_ITEM(row, 4);
    if (!PyTuple_CheckExact(children)) {
      PyErr_SetString(PyExc_TypeError, "node sources require a frozen tuple"); goto done;
    }
    size_t count = (size_t)PyTuple_GET_SIZE(children);
    if (count > DML_AUTHOR_MAX_MEMBERS - total || count > SIZE_MAX / sizeof(size_t)) {
      PyErr_SetString(PyExc_OverflowError, "node sources exceed native bounds"); goto done;
    }
    total += count; nodes[i].source_count = count;
    if (count) {
      sources[i] = PyMem_Calloc(count, sizeof(size_t));
      if (sources[i] == NULL) { PyErr_NoMemory(); goto done; }
      nodes[i].sources = sources[i];
      for (size_t j = 0; j < count; ++j)
        if (!index_value(PyTuple_GET_ITEM(children, (Py_ssize_t)j), sources[i] + j)) goto done;
    }
  }
  for (size_t i = 0; i < nd; ++i) {
    plans[i] = dml_python_get_author_plan(PyTuple_GET_ITEM(datums, (Py_ssize_t)i));
    if (plans[i] == NULL) goto done;
  }
  nodes_handle *h = PyMem_Calloc(1, sizeof(*h));
  if (h == NULL) { PyErr_NoMemory(); goto done; }
  h->thread = PyThreadState_GetID(PyThreadState_Get());
  result = PyCapsule_New(h, NODES_CAPSULE, destroy_nodes);
  if (result == NULL) { PyMem_Free(h); goto done; }
  dml_service_error e = {0};
  dml_service_code code = dml_author_nodes_plan_create(nodes, n, root, plans, nd, &h->plan, &e);
  if (code != DML_SERVICE_OK) { Py_CLEAR(result); dml_python_raise_service(self, code, &e); }
done:
  if (sources != NULL) for (size_t i = 0; i < n; ++i) PyMem_Free(sources[i]);
  PyMem_Free(sources); PyMem_Free(nodes); PyMem_Free(plans); return result;
}
static PyObject *id_slots(size_t count) {
  if (count > (size_t)PY_SSIZE_T_MAX) { PyErr_SetString(PyExc_OverflowError, "node result too large"); return NULL; }
  PyObject *ids = PyTuple_New((Py_ssize_t)count);
  if (ids == NULL) return NULL;
  for (size_t i = 0; i < count; ++i) {
    PyObject *id = PyBytes_FromStringAndSize(NULL, 16);
    if (id == NULL) { Py_DECREF(ids); return NULL; }
    PyTuple_SET_ITEM(ids, (Py_ssize_t)i, id);
  }
  return ids;
}
static void fill_ids(PyObject *ids, const dml_author_nodes_result *output) {
  for (size_t i = 0; i < output->count; ++i)
    memcpy(PyBytes_AS_STRING(PyTuple_GET_ITEM(ids, (Py_ssize_t)i)), output->ids[i].bytes, 16);
}
static PyObject *nodes_write(PyObject *self, PyObject *args) {
  PyObject *txn_owner, *owner;
  if (!PyArg_ParseTuple(args, "OO:author_nodes_write", &txn_owner, &owner)) return NULL;
  dml_txn *tx; if (!dml_python_get_txn(txn_owner, &tx)) return NULL;
  nodes_handle *h = handle(owner, NODES_CAPSULE, false); if (h == NULL) return NULL;
  PyObject *ids = id_slots(dml_author_nodes_plan_count(h->plan)); if (ids == NULL) return NULL;
  dml_author_nodes_result output = {0}; dml_service_error e = {0};
  dml_service_code code = dml_author_nodes_write(tx, h->plan, &output, &e);
  if (code != DML_SERVICE_OK) { Py_DECREF(ids); return dml_python_raise_service(self, code, &e); }
  fill_ids(ids, &output); dml_author_nodes_result_free(&output); return ids;
}
static PyObject *capture_create(PyObject *self, PyObject *args) {
  PyObject *txn_owner, *head_obj, *base_obj, *dag_obj, *index_obj;
  if (!PyArg_ParseTuple(args, "OOOOO:author_capture", &txn_owner, &head_obj, &base_obj, &dag_obj, &index_obj)) return NULL;
  dml_txn *tx; dml_bytes head, dag, index; dml_object_id base;
  if (!dml_python_get_txn(txn_owner, &tx) || !dml_python_read_bytes(head_obj, &head) ||
      !dml_python_read_id(base_obj, &base) || !dml_python_read_bytes(dag_obj, &dag) ||
      !dml_python_read_bytes(index_obj, &index)) return NULL;
  PyObject *repo = dml_python_txn_repo(txn_owner); if (repo == NULL) return NULL;
  PyObject *owner = empty_capture(repo); if (owner == NULL) return NULL;
  capture_handle *h = PyCapsule_GetPointer(owner, CAPTURE_CAPSULE);
  dml_service_error e = {0};
  dml_service_code code = dml_author_capture_create(tx, head, &base, dag, index, &h->capture, &e);
  if (code != DML_SERVICE_OK) { Py_DECREF(owner); return dml_python_raise_service(self, code, &e); }
  return owner;
}
static PyObject *capture_info(PyObject *self, PyObject *owner) {
  (void)self; capture_handle *h = handle(owner, CAPTURE_CAPSULE, true); if (h == NULL) return NULL;
  size_t np = 0, nb = 0;
  const dml_object_id *pins = dml_author_capture_pins(h->capture, &np);
  const dml_dag_binding *bindings = dml_author_capture_bindings(h->capture, &nb);
  const dml_object_id *wip = dml_author_capture_wip(h->capture);
  PyObject *pin_ids = id_slots(np), *rows = NULL, *result = NULL;
  if (pin_ids == NULL) return NULL;
  for (size_t i = 0; i < np; ++i) memcpy(PyBytes_AS_STRING(PyTuple_GET_ITEM(pin_ids, (Py_ssize_t)i)), pins[i].bytes, 16);
  rows = PyTuple_New((Py_ssize_t)nb); if (rows == NULL) goto done;
  for (size_t i = 0; i < nb; ++i) {
    PyObject *row = Py_BuildValue("(y#y#)", bindings[i].name.data, (Py_ssize_t)bindings[i].name.len,
        bindings[i].node.bytes, (Py_ssize_t)16);
    if (row == NULL) goto done;
    PyTuple_SET_ITEM(rows, (Py_ssize_t)i, row);
  }
  PyObject *wip_id = wip ? PyBytes_FromStringAndSize((const char *)wip->bytes, 16) : Py_NewRef(Py_None);
  if (wip_id != NULL) {
    result = Py_BuildValue("(y#OOO)", dml_author_capture_base(h->capture)->bytes,
        (Py_ssize_t)16, wip_id, rows, pin_ids); Py_DECREF(wip_id);
  }
done:
  Py_DECREF(pin_ids); Py_XDECREF(rows); return result;
}
static PyObject *wip_write(PyObject *self, PyObject *args, bool append) {
  PyObject *txn_owner, *owner, *nodes_owner = NULL, *binding_obj = Py_None;
  if (append) {
    if (!PyArg_ParseTuple(args, "OOOO:author_wip_append", &txn_owner, &owner, &nodes_owner, &binding_obj)) return NULL;
  } else if (!PyArg_ParseTuple(args, "OO:author_wip_start", &txn_owner, &owner)) return NULL;
  dml_txn *tx; if (!dml_python_get_txn(txn_owner, &tx)) return NULL;
  capture_handle *old = handle(owner, CAPTURE_CAPSULE, true); if (old == NULL) return NULL;
  nodes_handle *nodes = append ? handle(nodes_owner, NODES_CAPSULE, false) : NULL;
  if (append && nodes == NULL) return NULL;
  dml_bytes binding = {0};
  if (binding_obj != Py_None && !dml_python_read_bytes(binding_obj, &binding)) return NULL;
  /* Allocate every Python object before the first native mutation. */
  PyObject *next = empty_capture(old->repo), *wip = NULL, *ids = NULL, *result = NULL;
  if (next == NULL) goto done;
  wip = PyBytes_FromStringAndSize(NULL, 16); if (wip == NULL) goto done;
  if (append) { ids = id_slots(dml_author_nodes_plan_count(nodes->plan)); if (ids == NULL) goto done; }
  result = append ? PyTuple_Pack(3, next, wip, ids) : PyTuple_Pack(2, next, wip);
  if (result == NULL) goto done;
  capture_handle *h = PyCapsule_GetPointer(next, CAPTURE_CAPSULE);
  dml_service_error e = {0}; dml_author_nodes_result output = {0};
  dml_service_code code = append ? dml_author_wip_append(tx, old->capture, nodes->plan,
      binding_obj == Py_None ? NULL : &binding, &h->capture, &output, &e) :
      dml_author_wip_start(tx, old->capture, &h->capture, &e);
  if (code != DML_SERVICE_OK) { Py_CLEAR(result); dml_python_raise_service(self, code, &e); goto done; }
  memcpy(PyBytes_AS_STRING(wip), dml_author_capture_wip(h->capture)->bytes, 16);
  if (append) { fill_ids(ids, &output); dml_author_nodes_result_free(&output); }
done:
  Py_XDECREF(next); Py_XDECREF(wip); Py_XDECREF(ids); return result;
}
static PyObject *wip_start(PyObject *self, PyObject *args) { return wip_write(self, args, false); }
static PyObject *wip_append(PyObject *self, PyObject *args) { return wip_write(self, args, true); }
static PyMethodDef methods[] = {
  {"author_nodes_plan", nodes_plan, METH_VARARGS, NULL},
  {"author_nodes_write", nodes_write, METH_VARARGS, NULL},
  {"author_capture", capture_create, METH_VARARGS, NULL},
  {"author_capture_info", capture_info, METH_O, NULL},
  {"author_wip_start", wip_start, METH_VARARGS, NULL},
  {"author_wip_append", wip_append, METH_VARARGS, NULL},
  {NULL, NULL, 0, NULL}
};
int dml_python_register_author_wip(PyObject *module) {
  if (PyModule_AddFunctions(module, methods) < 0 ||
      PyModule_AddIntConstant(module, "AUTHOR_NODE_STORED", DML_AUTHOR_NODE_STORED) < 0 ||
      PyModule_AddIntConstant(module, "AUTHOR_NODE_DAG", DML_AUTHOR_NODE_DAG) < 0 ||
      PyModule_AddIntConstant(module, "AUTHOR_NODE_DATUM", DML_AUTHOR_NODE_DATUM) < 0 ||
      PyModule_AddIntConstant(module, "AUTHOR_NODE_PROFILE", DML_AUTHOR_NODE_PROFILE) < 0) return -1;
  return 0;
}
