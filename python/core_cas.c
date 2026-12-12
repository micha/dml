#define PY_SSIZE_T_CLEAN
#include "core_internal.h"
#include "dml/cas.h"
#include <string.h>

#define CAS_CAPSULE DML_PYTHON_MODULE_NAME ".cas_snapshot"
typedef struct { dml_cas_snapshot *value; int busy; } cas_owner;
typedef struct { PyObject *fetch, *probe; } cas_callbacks;

static cas_owner *owner_get(PyObject *value) {
  return PyCapsule_GetPointer(value, CAS_CAPSULE);
}
static cas_owner *owner_open(PyObject *value) {
  cas_owner *owner = owner_get(value);
  if (owner != NULL && (owner->value == NULL || owner->busy)) {
    PyErr_SetString(PyExc_RuntimeError, owner->busy ? "CAS snapshot is busy" : "CAS snapshot is closed");
    return NULL;
  }
  return owner;
}
static void owner_destroy(PyObject *value) {
  cas_owner *owner = owner_get(value);
  if (owner != NULL) { dml_cas_snapshot_close(owner->value); PyMem_Free(owner); }
  else PyErr_Clear();
}
static PyObject *hex_copy(const uint8_t *value, size_t count) {
  static const char digits[] = "0123456789abcdef";
  char text[64];
  for (size_t i = 0; i < count; ++i) {
    text[2*i] = digits[value[i] >> 4]; text[2*i+1] = digits[value[i] & 15];
  }
  return PyUnicode_FromStringAndSize(text, (Py_ssize_t)(count*2));
}
static PyObject *snapshot_open(PyObject *self, PyObject *args) {
  PyObject *metadata, *etag, *target;
  if (!PyArg_ParseTuple(args, "OOO:cas_snapshot_open", &metadata, &etag, &target)) return NULL;
  dml_bytes a = {0}, b = {0}, c = {0};
  if ((metadata != Py_None && !dml_python_read_bytes(metadata, &a)) ||
      (etag != Py_None && !dml_python_read_bytes(etag, &b)) || !dml_python_read_bytes(target, &c)) return NULL;
  cas_owner *owner = PyMem_Calloc(1, sizeof(*owner));
  if (owner == NULL) return PyErr_NoMemory();
  dml_service_error error = {0};
  dml_service_code code = dml_cas_snapshot_open(a, b, c, &owner->value, &error);
  if (code != DML_SERVICE_OK) { PyMem_Free(owner); return dml_python_raise_service(self, code, &error); }
  PyObject *out = PyCapsule_New(owner, CAS_CAPSULE, owner_destroy);
  if (out == NULL) { dml_cas_snapshot_close(owner->value); PyMem_Free(owner); }
  return out;
}
static PyObject *snapshot_info(PyObject *self, PyObject *value) {
  cas_owner *owner = owner_open(value); if (owner == NULL) return NULL;
  dml_buffer metadata = {0}, etag = {0}, target = {0}; dml_service_error error = {0};
  dml_service_code code = dml_cas_snapshot_metadata(owner->value, &metadata, &error);
  if (code == DML_SERVICE_OK) code = dml_cas_snapshot_etag(owner->value, &etag, &error);
  if (code == DML_SERVICE_OK) code = dml_cas_snapshot_target(owner->value, &target, &error);
  PyObject *out = NULL, *pointers = NULL, *a = NULL, *b = NULL, *c = NULL;
  if (code != DML_SERVICE_OK) goto done;
  a = PyBytes_FromStringAndSize((const char *)metadata.data, (Py_ssize_t)metadata.len);
  b = etag.len ? PyBytes_FromStringAndSize((const char *)etag.data, (Py_ssize_t)etag.len) : Py_NewRef(Py_None);
  c = PyBytes_FromStringAndSize((const char *)target.data, (Py_ssize_t)target.len);
  if (a == NULL || b == NULL || c == NULL) goto done;
  size_t count = dml_cas_snapshot_pointer_count(owner->value);
  pointers = PyTuple_New((Py_ssize_t)count); if (pointers == NULL) goto done;
  for (size_t i = 0; i < count; ++i) {
    dml_cas_pointer pointer = {0};
    code = dml_cas_snapshot_pointer(owner->value, i, &pointer, &error);
    if (code != DML_SERVICE_OK) goto done;
    PyObject *root = hex_copy(pointer.root.bytes, 16);
    PyObject *manifest = hex_copy(pointer.manifest_sha256, 32);
    PyObject *stream = hex_copy(pointer.stream_sha256, 32);
    PyObject *row = NULL;
    if (root != NULL && manifest != NULL && stream != NULL)
      row = Py_BuildValue("{s:s,s:O,s:O,s:O}", "ref_kind", pointer.ref_kind == DML_REF_HEAD ? "head" : "tag",
          "root", root, "manifest_sha256", manifest, "stream_sha256", stream);
    Py_XDECREF(root); Py_XDECREF(manifest); Py_XDECREF(stream);
    if (row == NULL) goto done;
    PyTuple_SET_ITEM(pointers, (Py_ssize_t)i, row);
  }
  out = Py_BuildValue("{s:O,s:O,s:O,s:O}", "metadata", a, "etag", b, "target", c, "pointers", pointers);
done:
  dml_buffer_free(&metadata); dml_buffer_free(&etag); dml_buffer_free(&target);
  Py_XDECREF(a); Py_XDECREF(b); Py_XDECREF(c); Py_XDECREF(pointers);
  if (code != DML_SERVICE_OK) return dml_python_raise_service(self, code, &error);
  return out;
}
static dml_service_code callback_error(dml_service_error *error) {
  if (!PyErr_Occurred()) PyErr_SetString(PyExc_RuntimeError, "CAS callback failed");
  if (error != NULL) { memset(error, 0, sizeof(*error)); error->code = DML_SERVICE_TRANSPORT_ERROR; }
  return DML_SERVICE_TRANSPORT_ERROR;
}
static dml_service_code fetch_callback(void *context, dml_cas_object object,
    const uint8_t digest[32], uint64_t size, const char *destination, dml_service_error *error) {
  cas_callbacks *callbacks = context;
  PyObject *hex = hex_copy(digest, 32);
  if (hex == NULL) return callback_error(error);
  PyObject *out = PyObject_CallFunction(callbacks->fetch, "sOKs",
      object == DML_CAS_MANIFEST ? "manifests" : "pieces", hex, (unsigned long long)size, destination);
  Py_DECREF(hex);
  if (out == NULL) return callback_error(error);
  int valid = out == Py_None; Py_DECREF(out);
  if (!valid) { PyErr_SetString(PyExc_TypeError, "CAS fetch callback must return None"); return callback_error(error); }
  return DML_SERVICE_OK;
}
static dml_service_code probe_callback(void *context, dml_cas_object object,
    const dml_manifest_row *rows, size_t count, dml_service_error *error) {
  cas_callbacks *callbacks = context;
  PyObject *items = PyTuple_New((Py_ssize_t)count);
  if (items == NULL) return callback_error(error);
  for (size_t i = 0; i < count; ++i) {
    PyObject *hex = hex_copy(rows[i].sha256, 32);
    if (hex == NULL) { Py_DECREF(items); return callback_error(error); }
    PyObject *row = Py_BuildValue("(OK)", hex, (unsigned long long)rows[i].size);
    Py_DECREF(hex);
    if (row == NULL) { Py_DECREF(items); return callback_error(error); }
    PyTuple_SET_ITEM(items, (Py_ssize_t)i, row);
  }
  PyObject *out = PyObject_CallFunction(callbacks->probe, "sO", object == DML_CAS_MANIFEST ? "manifests" : "pieces", items);
  Py_DECREF(items);
  if (out == NULL) return callback_error(error);
  int valid = out == Py_None; Py_DECREF(out);
  if (!valid) { PyErr_SetString(PyExc_TypeError, "CAS probe callback must return None"); return callback_error(error); }
  return DML_SERVICE_OK;
}
static PyObject *snapshot_validate(PyObject *self, PyObject *args) {
  PyObject *value, *fetch, *probe, *parent, *map, *path = NULL;
  if (!PyArg_ParseTuple(args, "OOOOO:cas_snapshot_validate", &value, &fetch, &probe, &parent, &map)) return NULL;
  if (!PyCallable_Check(fetch) || (probe != Py_None && !PyCallable_Check(probe)) || !PyLong_CheckExact(map)) {
    PyErr_SetString(PyExc_TypeError, "CAS validation requires fetch, optional probe and integer map size"); return NULL;
  }
  size_t map_size = PyLong_AsSize_t(map); if (PyErr_Occurred()) return NULL;
  if (parent != Py_None) {
    if (!PyUnicode_FSConverter(parent, &path)) return NULL;
    if (memchr(PyBytes_AS_STRING(path), '\0', (size_t)PyBytes_GET_SIZE(path))) {
      Py_DECREF(path); PyErr_SetString(PyExc_ValueError, "CAS scratch path contains NUL"); return NULL;
    }
  }
  cas_owner *owner = owner_open(value); if (owner == NULL) { Py_XDECREF(path); return NULL; }
  cas_callbacks callbacks = {fetch, probe}; dml_service_error error = {0};
  owner->busy = 1;
  dml_service_code code = dml_cas_snapshot_validate(owner->value, fetch_callback,
      probe == Py_None ? NULL : probe_callback, &callbacks,
      path == NULL ? NULL : PyBytes_AS_STRING(path), map_size, &error);
  owner->busy = 0; Py_XDECREF(path);
  if (PyErr_Occurred()) return NULL;
  if (code != DML_SERVICE_OK) return dml_python_raise_service(self, code, &error);
  Py_RETURN_NONE;
}
static PyObject *snapshot_close(PyObject *self, PyObject *value) {
  (void)self; cas_owner *owner = owner_get(value); if (owner == NULL) return NULL;
  if (owner->busy) { PyErr_SetString(PyExc_RuntimeError, "CAS snapshot is busy"); return NULL; }
  dml_cas_snapshot_close(owner->value); owner->value = NULL; Py_RETURN_NONE;
}
int dml_python_register_cas(PyObject *module) {
  static PyMethodDef methods[] = {
    {"cas_snapshot_open", snapshot_open, METH_VARARGS, NULL},
    {"cas_snapshot_info", snapshot_info, METH_O, NULL},
    {"cas_snapshot_validate", snapshot_validate, METH_VARARGS, NULL},
    {"cas_snapshot_close", snapshot_close, METH_O, NULL},
    {NULL, NULL, 0, NULL}
  };
  return PyModule_AddFunctions(module, methods) < 0 ||
      PyModule_AddIntConstant(module, "CAS_METADATA_MAX_SIZE", DML_CAS_METADATA_MAX_SIZE) < 0 ? -1 : 0;
}
