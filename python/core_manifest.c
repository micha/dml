#define PY_SSIZE_T_CLEAN
#include "core_internal.h"
#include "dml/manifest.h"
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#endif

#define MANIFEST_CAPSULE DML_PYTHON_MODULE_NAME ".manifest"
typedef struct { dml_manifest *value; dml_manifest_row pending_row; bool pending; } manifest_owner;

static manifest_owner *owner_get(PyObject *value) {
  return PyCapsule_GetPointer(value, MANIFEST_CAPSULE);
}
static dml_manifest *manifest_get(PyObject *value) {
  manifest_owner *owner = owner_get(value);
  if (owner == NULL) return NULL;
  if (owner->value == NULL) PyErr_SetString(PyExc_RuntimeError, "manifest is closed");
  return owner->value;
}
static void owner_destroy(PyObject *value) {
  manifest_owner *owner = owner_get(value);
  if (owner != NULL) { dml_manifest_close(owner->value); PyMem_Free(owner); }
  else PyErr_Clear();
}
static int path_read(PyObject *value, PyObject **out, int optional) {
  if (optional && value == Py_None) { *out = NULL; return 1; }
  if (!PyUnicode_FSConverter(value, out)) return 0;
  if (memchr(PyBytes_AS_STRING(*out), '\0', (size_t)PyBytes_GET_SIZE(*out))) {
    Py_CLEAR(*out); PyErr_SetString(PyExc_ValueError, "manifest path contains NUL"); return 0;
  }
  return 1;
}
static const char *path_value(PyObject *value) { return value == NULL ? NULL : PyBytes_AS_STRING(value); }
static void remove_output(PyObject *path) {
#ifdef _WIN32
  wchar_t wide[32768];
  if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path_value(path), -1, wide, 32768))
    (void)DeleteFileW(wide);
#else
  (void)remove(path_value(path));
#endif
}
static PyObject *info_copy(const dml_manifest_info *info) {
  PyObject *roots = PyTuple_New((Py_ssize_t)info->root_count);
  if (roots == NULL) return NULL;
  for (size_t i = 0; i < info->root_count; ++i) {
    PyObject *id = PyBytes_FromStringAndSize((const char *)info->roots[i].bytes, 16);
    if (id == NULL) { Py_DECREF(roots); return NULL; }
    PyTuple_SET_ITEM(roots, (Py_ssize_t)i, id);
  }
  PyObject *out = Py_BuildValue("{s:O,s:K,s:K,s:K,s:y#,s:y#}", "roots", roots,
      "record_count", (unsigned long long)info->record_count,
      "total_bytes", (unsigned long long)info->total_bytes,
      "manifest_bytes", (unsigned long long)info->manifest_bytes,
      "stream_sha256", info->stream_sha256, (Py_ssize_t)32,
      "manifest_sha256", info->manifest_sha256, (Py_ssize_t)32);
  Py_DECREF(roots); return out;
}
static PyObject *manifest_open(PyObject *self, PyObject *args) {
  PyObject *path, *expected = Py_None, *encoded = NULL;
  if (!PyArg_ParseTuple(args, "O|O:manifest_open", &path, &expected)) return NULL;
  const uint8_t *digest = NULL;
  if (expected != Py_None) {
    if (!PyBytes_CheckExact(expected) || PyBytes_GET_SIZE(expected) != 32) {
      PyErr_SetString(PyExc_TypeError, "manifest digest must be 32 bytes or None"); return NULL;
    }
    digest = (const uint8_t *)PyBytes_AS_STRING(expected);
  }
  if (!path_read(path, &encoded, 0)) return NULL;
  manifest_owner *owner = PyMem_Calloc(1, sizeof(*owner));
  if (owner == NULL) { Py_DECREF(encoded); return PyErr_NoMemory(); }
  dml_service_error error = {0};
  dml_service_code code = dml_manifest_open(path_value(encoded), digest, &owner->value, &error);
  Py_DECREF(encoded);
  if (code != DML_SERVICE_OK) { PyMem_Free(owner); return dml_python_raise_service(self, code, &error); }
  PyObject *out = PyCapsule_New(owner, MANIFEST_CAPSULE, owner_destroy);
  if (out == NULL) { dml_manifest_close(owner->value); PyMem_Free(owner); }
  return out;
}
static PyObject *manifest_info(PyObject *self, PyObject *value) {
  dml_manifest *manifest = manifest_get(value); if (manifest == NULL) return NULL;
  dml_manifest_info info = {0}; dml_service_error error = {0};
  dml_service_code code = dml_manifest_get_info(manifest, &info, &error);
  return code == DML_SERVICE_OK ? info_copy(&info) : dml_python_raise_service(self, code, &error);
}
static PyObject *manifest_next(PyObject *self, PyObject *value) {
  dml_manifest *manifest = manifest_get(value); if (manifest == NULL) return NULL;
  manifest_owner *owner = owner_get(value);
  if (!owner->pending) {
    bool has = false; dml_service_error error = {0};
    memset(&owner->pending_row, 0, sizeof(owner->pending_row));
    dml_service_code code = dml_manifest_next(manifest, &has, &owner->pending_row, &error);
    if (code != DML_SERVICE_OK) return dml_python_raise_service(self, code, &error);
    if (!has) Py_RETURN_NONE;
    owner->pending = true;
  }
  dml_manifest_row *row = &owner->pending_row;
  PyObject *out = Py_BuildValue("(iy#y#K)", (int)row->kind, row->id.bytes, (Py_ssize_t)16,
      row->sha256, (Py_ssize_t)32, (unsigned long long)row->size);
  if (out != NULL) owner->pending = false;
  return out;
}
static PyObject *manifest_close(PyObject *self, PyObject *value) {
  (void)self; manifest_owner *owner = owner_get(value); if (owner == NULL) return NULL;
  dml_manifest_close(owner->value); owner->value = NULL; Py_RETURN_NONE;
}
static PyObject *manifest_split(PyObject *self, PyObject *args) {
  PyObject *path, *directory, *output, *parent, *a = NULL, *b = NULL, *c = NULL, *d = NULL;
  if (!PyArg_ParseTuple(args, "OOOO:manifest_split", &path, &directory, &output, &parent)) return NULL;
  if (!path_read(path,&a,0) || !path_read(directory,&b,0) || !path_read(output,&c,0) || !path_read(parent,&d,1)) goto fail;
  dml_manifest_info info = {0}; dml_service_error error = {0};
  dml_service_code code = dml_manifest_split(path_value(a),path_value(b),path_value(c),path_value(d),&info,&error);
  PyObject *result = code == DML_SERVICE_OK ? info_copy(&info) : dml_python_raise_service(self,code,&error);
  if (code == DML_SERVICE_OK && result == NULL) remove_output(c);
  Py_DECREF(a); Py_DECREF(b); Py_DECREF(c); Py_XDECREF(d); return result;
fail:
  Py_XDECREF(a); Py_XDECREF(b); Py_XDECREF(c); Py_XDECREF(d); return NULL;
}
static PyObject *manifest_assemble(PyObject *self, PyObject *args) {
  PyObject *value, *directory, *output, *parent, *b = NULL, *c = NULL, *d = NULL;
  if (!PyArg_ParseTuple(args,"OOOO:manifest_assemble",&value,&directory,&output,&parent)) return NULL;
  if (!path_read(directory,&b,0) || !path_read(output,&c,0) || !path_read(parent,&d,1)) goto fail;
  /* All user-controlled PathLike conversions precede native-handle lookup. */
  dml_manifest *manifest = manifest_get(value); if (manifest == NULL) goto fail;
  dml_service_error error = {0};
  dml_service_code code = dml_manifest_assemble(manifest,path_value(b),path_value(c),path_value(d),&error);
  Py_DECREF(b); Py_DECREF(c); Py_XDECREF(d);
  if (code != DML_SERVICE_OK) return dml_python_raise_service(self,code,&error);
  Py_RETURN_NONE;
fail:
  Py_XDECREF(b); Py_XDECREF(c); Py_XDECREF(d); return NULL;
}
static PyObject *manifest_inventory(PyObject *self, PyObject *args) {
  PyObject *txn_owner, *value, *directory, *parent, *b = NULL, *d = NULL;
  if (!PyArg_ParseTuple(args,"OOOO:manifest_inventory",&txn_owner,&value,&directory,&parent)) return NULL;
  if (!path_read(directory,&b,0) || !path_read(parent,&d,1)) goto fail;
  dml_txn *txn; if (!dml_python_get_txn(txn_owner,&txn)) goto fail;
  if (txn==NULL) { PyErr_SetString(PyExc_RuntimeError,"transaction is closed"); goto fail; }
  dml_manifest *manifest = manifest_get(value); if (manifest == NULL) goto fail;
  dml_service_error error = {0};
  dml_service_code code = dml_manifest_inventory(txn,manifest,path_value(b),path_value(d),&error);
  Py_DECREF(b); Py_XDECREF(d);
  if (code != DML_SERVICE_OK) return dml_python_raise_service(self,code,&error);
  Py_RETURN_NONE;
fail:
  Py_XDECREF(b); Py_XDECREF(d); return NULL;
}
static PyObject *manifest_capture(PyObject *self, PyObject *args) {
  PyObject *txn_owner, *directory, *parent, *roots, *selections, *reachable, *per_root, *b = NULL, *d = NULL;
  if (!PyArg_ParseTuple(args,"OOOOOOO:manifest_capture",&txn_owner,&directory,&parent,&roots,&selections,&reachable,&per_root)) return NULL;
  if (!PyTuple_CheckExact(roots) || !PyTuple_CheckExact(selections) || !PyBool_Check(reachable) || !PyBool_Check(per_root)) {
    PyErr_SetString(PyExc_TypeError,"capture requires frozen root/selection tuples and bool flags"); return NULL;
  }
  Py_ssize_t nr = PyTuple_GET_SIZE(roots), ns = PyTuple_GET_SIZE(selections);
  if (nr > DML_REF_BATCH_MAX || ns > DML_REF_BATCH_MAX) {
    dml_service_error error = {.code=DML_SERVICE_INVALID_BOUNDS,.cause=DML_INVALID_BOUNDS};
    return dml_python_raise_service(self,error.code,&error);
  }
  dml_object_id ids[DML_REF_BATCH_MAX], expected[DML_REF_BATCH_MAX];
  dml_export_selection selected[DML_REF_BATCH_MAX] = {0};
  for (Py_ssize_t i=0;i<nr;++i) if (!dml_python_read_id(PyTuple_GET_ITEM(roots,i),ids+i)) return NULL;
  for (Py_ssize_t i=0;i<ns;++i) {
    PyObject *row=PyTuple_GET_ITEM(selections,i);
    if (!PyTuple_CheckExact(row) || PyTuple_GET_SIZE(row)!=3 || !PyLong_CheckExact(PyTuple_GET_ITEM(row,0))) {
      PyErr_SetString(PyExc_TypeError,"capture selection must be (kind, name, expected) tuple"); return NULL;
    }
    long kind=PyLong_AsLong(PyTuple_GET_ITEM(row,0)); if (kind==-1 && PyErr_Occurred()) return NULL;
    if (kind!=DML_REF_HEAD && kind!=DML_REF_TAG) { PyErr_SetString(PyExc_ValueError,"capture ref kind must be head or tag"); return NULL; }
    selected[i].kind=(dml_ref_kind)kind;
    if (!dml_python_read_bytes(PyTuple_GET_ITEM(row,1),&selected[i].name)) return NULL;
    if (PyTuple_GET_ITEM(row,2)!=Py_None) {
      if (!dml_python_read_id(PyTuple_GET_ITEM(row,2),expected+i)) return NULL;
      selected[i].expected=expected+i;
    }
  }
  if (!path_read(directory,&b,0) || !path_read(parent,&d,1)) goto fail;
  dml_txn *txn; if (!dml_python_get_txn(txn_owner,&txn)) goto fail;
  if (txn==NULL) { PyErr_SetString(PyExc_RuntimeError,"transaction is closed"); goto fail; }
  dml_capture_result *info=PyMem_Calloc(1,sizeof(*info)); if (info==NULL) { PyErr_NoMemory(); goto fail; }
  dml_export_options options={.roots=ids,.root_count=(size_t)nr,.selections=selected,
      .selection_count=(size_t)ns,.reachable_only=reachable==Py_True};
  dml_service_error error={0};
  dml_service_code code=dml_manifest_capture(txn,path_value(b),path_value(d),&options,per_root==Py_True,info,&error);
  PyObject *result=NULL,*one=NULL,*many=NULL;
  if (code==DML_SERVICE_OK) {
    one=info_copy(&info->union_manifest);
    if (one!=NULL) many=PyTuple_New((Py_ssize_t)info->per_root_count);
    if (one!=NULL && many!=NULL) {
      for (size_t i=0;i<info->per_root_count;++i) {
        PyObject *entry=info_copy(info->per_root+i);
        if (entry==NULL) { Py_CLEAR(many); break; }
        PyTuple_SET_ITEM(many,(Py_ssize_t)i,entry);
      }
      if (many!=NULL) result=Py_BuildValue("{s:O,s:O}","union",one,"per_root",many);
    }
  }
  Py_XDECREF(one); Py_XDECREF(many); PyMem_Free(info); Py_DECREF(b); Py_XDECREF(d);
  if (code!=DML_SERVICE_OK) return dml_python_raise_service(self,code,&error);
  return result;
fail:
  Py_XDECREF(b); Py_XDECREF(d); return NULL;
}
static PyObject *manifest_union(PyObject *self, PyObject *args) {
  PyObject *paths,*directory,*output,*parent,*b=NULL,*c=NULL,*d=NULL,*encoded=NULL;
  if (!PyArg_ParseTuple(args,"OOOO:manifest_union",&paths,&directory,&output,&parent)) return NULL;
  if (!PyTuple_CheckExact(paths)) { PyErr_SetString(PyExc_TypeError,"union paths must be a tuple"); return NULL; }
  Py_ssize_t count=PyTuple_GET_SIZE(paths);
  if (count>DML_REF_BATCH_MAX) {
    dml_service_error error={.code=DML_SERVICE_INVALID_BOUNDS,.cause=DML_INVALID_BOUNDS};
    return dml_python_raise_service(self,error.code,&error);
  }
  const char *values[DML_REF_BATCH_MAX]; encoded=PyTuple_New(count); if (encoded==NULL) return NULL;
  for (Py_ssize_t i=0;i<count;++i) {
    PyObject *path=NULL; if (!path_read(PyTuple_GET_ITEM(paths,i),&path,0)) goto fail;
    PyTuple_SET_ITEM(encoded,i,path); values[i]=path_value(path);
  }
  if (!path_read(directory,&b,0) || !path_read(output,&c,0) || !path_read(parent,&d,1)) goto fail;
  dml_manifest_info info={0}; dml_service_error error={0};
  dml_service_code code=dml_manifest_union(values,(size_t)count,path_value(b),path_value(c),path_value(d),&info,&error);
  PyObject *result=code==DML_SERVICE_OK?info_copy(&info):dml_python_raise_service(self,code,&error);
  if (code==DML_SERVICE_OK && result==NULL) remove_output(c);
  Py_DECREF(encoded); Py_DECREF(b); Py_DECREF(c); Py_XDECREF(d); return result;
fail:
  Py_XDECREF(encoded); Py_XDECREF(b); Py_XDECREF(c); Py_XDECREF(d); return NULL;
}
static dml_service_code reader_callback(void *context, uint8_t *buffer, size_t capacity,
    size_t *count, dml_service_error *error) {
  PyObject *data=PyObject_CallMethod((PyObject *)context,"read","n",(Py_ssize_t)capacity);
  if (data!=NULL && (!PyBytes_CheckExact(data) || (size_t)PyBytes_GET_SIZE(data)>capacity)) {
    PyErr_SetString(PyExc_TypeError,"manifest reader must return bytes no longer than requested"); Py_CLEAR(data);
  }
  if (data==NULL) {
    error->code=DML_SERVICE_RESOURCE_ERROR; error->cause=DML_STORAGE_ERROR;
    return error->code;
  }
  *count=(size_t)PyBytes_GET_SIZE(data); memcpy(buffer,PyBytes_AS_STRING(data),*count);
  Py_DECREF(data); return DML_SERVICE_OK;
}
static PyObject *manifest_validate_reader(PyObject *self, PyObject *reader) {
  dml_manifest_info info={0}; dml_service_error error={0};
  dml_service_code code=dml_manifest_validate_reader(reader_callback,reader,NULL,&info,&error);
  if (PyErr_Occurred()) return NULL;
  return code==DML_SERVICE_OK?info_copy(&info):dml_python_raise_service(self,code,&error);
}
static PyObject *manifest_check_piece(PyObject *self, PyObject *args) {
  PyObject *path,*identifier,*digest,*encoded=NULL; int kind; unsigned long long size;
  if (!PyArg_ParseTuple(args,"OiOOK:manifest_check_piece",&path,&kind,&identifier,&digest,&size)) return NULL;
  dml_manifest_row row={.kind=(dml_record_type)kind,.size=(uint64_t)size};
  if (!dml_python_read_id(identifier,&row.id)) return NULL;
  if (!PyBytes_CheckExact(digest) || PyBytes_GET_SIZE(digest)!=32) {
    PyErr_SetString(PyExc_TypeError,"piece digest must be 32 bytes"); return NULL;
  }
  memcpy(row.sha256,PyBytes_AS_STRING(digest),32);
  if (!path_read(path,&encoded,0)) return NULL;
  dml_service_error error={0}; dml_service_code code=dml_manifest_check_piece(path_value(encoded),&row,&error);
  Py_DECREF(encoded);
  if (code!=DML_SERVICE_OK) return dml_python_raise_service(self,code,&error);
  Py_RETURN_NONE;
}
static PyObject *manifest_validate_piece_reader(PyObject *self, PyObject *reader) {
  dml_manifest_row row={0}; dml_service_error error={0};
  dml_service_code code=dml_manifest_validate_piece_reader(reader_callback,reader,&row,&error);
  if (PyErr_Occurred()) return NULL;
  if (code!=DML_SERVICE_OK) return dml_python_raise_service(self,code,&error);
  return Py_BuildValue("(iy#y#K)",(int)row.kind,row.id.bytes,(Py_ssize_t)16,
      row.sha256,(Py_ssize_t)32,(unsigned long long)row.size);
}
static PyMethodDef methods[]={
  {"manifest_open",manifest_open,METH_VARARGS,NULL},
  {"manifest_info",manifest_info,METH_O,NULL},
  {"manifest_next",manifest_next,METH_O,NULL},
  {"manifest_close",manifest_close,METH_O,NULL},
  {"manifest_split",manifest_split,METH_VARARGS,NULL},
  {"manifest_assemble",manifest_assemble,METH_VARARGS,NULL},
  {"manifest_inventory",manifest_inventory,METH_VARARGS,NULL},
  {"manifest_capture",manifest_capture,METH_VARARGS,NULL},
  {"manifest_union",manifest_union,METH_VARARGS,NULL},
  {"manifest_validate_reader",manifest_validate_reader,METH_O,NULL},
  {"manifest_validate_piece_reader",manifest_validate_piece_reader,METH_O,NULL},
  {"manifest_check_piece",manifest_check_piece,METH_VARARGS,NULL},
  {NULL,NULL,0,NULL}
};
int dml_python_register_manifest(PyObject *module) { return PyModule_AddFunctions(module,methods); }
