#define PY_SSIZE_T_CLEAN
#include "core_internal.h"
#include "dml/calls.h"
#include "../src/repo_internal.h"

#define RECORDER_CAPSULE DML_PYTHON_MODULE_NAME ".calls_recorder"
#define NODE_CAPSULE DML_PYTHON_MODULE_NAME ".calls_node"
typedef struct { dml_calls_recorder *recorder; uint64_t thread; } recorder_handle;
typedef struct { dml_calls_node node; uint64_t thread; } node_handle;

static int owner_thread(uint64_t thread) {
  if (thread == PyThreadState_GetID(PyThreadState_Get())) return 1;
  PyErr_SetString(PyExc_RuntimeError,"DML handle must be used on its creating thread"); return 0;
}
static recorder_handle *recorder_from(PyObject *obj) {
  if (!PyCapsule_IsValid(obj,RECORDER_CAPSULE)) {
    PyErr_SetString(PyExc_TypeError,"expected a native calls recorder"); return NULL;
  }
  recorder_handle *h=PyCapsule_GetPointer(obj,RECORDER_CAPSULE);
  if (!owner_thread(h->thread)) return NULL;
  if (!h->recorder) { PyErr_SetString(PyExc_RuntimeError,"calls recorder is closed"); return NULL; }
  return h;
}
static node_handle *node_from(PyObject *obj) {
  if (!PyCapsule_IsValid(obj,NODE_CAPSULE)) {
    PyErr_SetString(PyExc_TypeError,"expected a native calls node"); return NULL;
  }
  node_handle *h=PyCapsule_GetPointer(obj,NODE_CAPSULE);
  return owner_thread(h->thread)?h:NULL;
}
static void destroy_recorder(PyObject *obj) {
  recorder_handle *h=PyCapsule_GetPointer(obj,RECORDER_CAPSULE);
  dml_calls_recorder_free(h->recorder); PyMem_Free(h);
}
static void destroy_node(PyObject *obj) {
  node_handle *h=PyCapsule_GetPointer(obj,NODE_CAPSULE);
  dml_calls_node_free(&h->node); PyMem_Free(h);
}
static PyObject *node_capsule(node_handle **out) {
  node_handle *h=PyMem_Calloc(1,sizeof(*h)); if (!h) return PyErr_NoMemory();
  h->thread=PyThreadState_GetID(PyThreadState_Get());
  PyObject *obj=PyCapsule_New(h,NODE_CAPSULE,destroy_node);
  if (!obj) { PyMem_Free(h); return NULL; }
  *out=h; return obj;
}
static int limits_from(PyObject *obj,dml_calls_limits *out) {
  *out=(dml_calls_limits)DML_CALLS_LIMITS_DEFAULT;
  if (obj==Py_None) return 1;
  if (!PyTuple_CheckExact(obj) || PyTuple_GET_SIZE(obj)!=6) {
    PyErr_SetString(PyExc_TypeError,"calls limits must be a six-integer tuple"); return 0;
  }
  size_t v[6];
  for (size_t i=0;i<6;i++) {
    PyObject *item=PyTuple_GET_ITEM(obj,(Py_ssize_t)i);
    if (!PyLong_CheckExact(item)) { PyErr_SetString(PyExc_TypeError,"calls limits must be integers"); return 0; }
    v[i]=PyLong_AsSize_t(item); if (PyErr_Occurred()) return 0;
  }
  *out=(dml_calls_limits){{v[0],v[1],v[2],v[3],v[4]},v[5]}; return 1;
}
static void poison(recorder_handle *h,dml_txn *txn) {
  dml_calls_recorder_poison(h->recorder); if (txn) dml_txn_poison(txn);
}
static PyObject *calls_new(PyObject *self,PyObject *args) {
  PyObject *obj=Py_None; dml_calls_limits limits;
  if (!PyArg_ParseTuple(args,"|O:calls_new",&obj) || !limits_from(obj,&limits)) return NULL;
  recorder_handle *h=PyMem_Calloc(1,sizeof(*h)); if (!h) return PyErr_NoMemory();
  h->thread=PyThreadState_GetID(PyThreadState_Get());
  PyObject *result=PyCapsule_New(h,RECORDER_CAPSULE,destroy_recorder);
  if (!result) { PyMem_Free(h); return NULL; }
  dml_service_error e={0};
  dml_service_code code=dml_calls_recorder_new(&limits,&h->recorder,&e);
  if (code!=DML_SERVICE_OK) { Py_DECREF(result); return dml_python_raise_service(self,code,&e); }
  return result;
}
static PyObject *calls_poison(PyObject *self,PyObject *args) {
  (void)self; PyObject *obj;
  if (!PyArg_ParseTuple(args,"O:calls_poison",&obj)) return NULL;
  recorder_handle *h=recorder_from(obj); if (!h) return NULL;
  dml_calls_recorder_poison(h->recorder); Py_RETURN_NONE;
}
static PyObject *calls_finish(PyObject *self,PyObject *args) {
  PyObject *obj;
  if (!PyArg_ParseTuple(args,"O:calls_finish",&obj)) return NULL;
  recorder_handle *h=recorder_from(obj); if (!h) return NULL;
  dml_service_error e={0}; dml_service_code code=dml_calls_recorder_finish(h->recorder,&e);
  if (code!=DML_SERVICE_OK) return dml_python_raise_service(self,code,&e);
  Py_RETURN_NONE;
}
static PyObject *calls_close(PyObject *self,PyObject *args) {
  (void)self; PyObject *obj;
  if (!PyArg_ParseTuple(args,"O:calls_close",&obj)) return NULL;
  if (!PyCapsule_IsValid(obj,RECORDER_CAPSULE)) { PyErr_SetString(PyExc_TypeError,"expected a native calls recorder"); return NULL; }
  recorder_handle *h=PyCapsule_GetPointer(obj,RECORDER_CAPSULE); if (!owner_thread(h->thread)) return NULL;
  dml_calls_recorder_free(h->recorder); h->recorder=NULL; Py_RETURN_NONE;
}
/* A node result owns native bytes independently of its recorder and snapshot.
 * Any failed Python publication poisons both state and a caller writer. */
static PyObject *publish_node(PyObject *self,recorder_handle *h,dml_txn *txn,
    PyObject *capsule,node_handle *node,dml_service_code code,dml_service_error *e) {
  if (code!=DML_SERVICE_OK) { Py_DECREF(capsule); return dml_python_raise_service(self,code,e); }
  PyObject *result=Py_BuildValue("(Oy#)",capsule,node->node.packed.data,(Py_ssize_t)node->node.packed.len);
  Py_DECREF(capsule); if (!result) poison(h,txn); return result;
}
static PyObject *calls_load(PyObject *self,PyObject *args) {
  PyObject *rec,*owner,*obj; dml_txn *txn; dml_object_id id;
  if (!PyArg_ParseTuple(args,"OOO:calls_load",&rec,&owner,&obj)) return NULL;
  recorder_handle *h=recorder_from(rec);
  if (!h || !dml_python_get_txn(owner,&txn)) return NULL;
  if (!dml_python_read_id(obj,&id)) { poison(h,txn); return NULL; }
  node_handle *node; PyObject *capsule=node_capsule(&node);
  if (!capsule) { poison(h,txn); return NULL; }
  dml_service_error e={0}; dml_service_code code=dml_calls_load(h->recorder,txn,&id,&node->node,&e);
  return publish_node(self,h,txn,capsule,node,code,&e);
}
static PyObject *calls_literal(PyObject *self,PyObject *args) {
  PyObject *rec,*owner,*obj; dml_txn *txn; dml_bytes packed;
  if (!PyArg_ParseTuple(args,"OOO:calls_literal",&rec,&owner,&obj)) return NULL;
  recorder_handle *h=recorder_from(rec);
  if (!h || !dml_python_get_txn(owner,&txn)) return NULL;
  if (!dml_python_read_bytes(obj,&packed)) { poison(h,txn); return NULL; }
  node_handle *node; PyObject *capsule=node_capsule(&node);
  if (!capsule) { poison(h,txn); return NULL; }
  dml_service_error e={0}; dml_service_code code=dml_calls_literal(h->recorder,txn,packed,&node->node,&e);
  return publish_node(self,h,txn,capsule,node,code,&e);
}
static PyObject *calls_source(PyObject *self,PyObject *args) {
  PyObject *rec,*owner,*obj,*name_obj; dml_txn *txn; dml_object_id id; dml_bytes name;
  if (!PyArg_ParseTuple(args,"OOOO:calls_source",&rec,&owner,&obj,&name_obj)) return NULL;
  recorder_handle *h=recorder_from(rec);
  if (!h || !dml_python_get_txn(owner,&txn)) return NULL;
  if (!dml_python_read_id(obj,&id) || !dml_python_read_bytes(name_obj,&name)) { poison(h,txn); return NULL; }
  node_handle *node; PyObject *capsule=node_capsule(&node);
  if (!capsule) { poison(h,txn); return NULL; }
  dml_service_error e={0}; dml_service_code code=dml_calls_source(h->recorder,txn,&id,name,&node->node,&e);
  return publish_node(self,h,txn,capsule,node,code,&e);
}
static PyObject *calls_arguments(PyObject *self,PyObject *args) {
  PyObject *rec,*owner,*entries; dml_txn *txn;
  if (!PyArg_ParseTuple(args,"OOO:calls_arguments",&rec,&owner,&entries)) return NULL;
  recorder_handle *h=recorder_from(rec); if (!h || !dml_python_get_txn(owner,&txn)) return NULL;
  if (!PyTuple_CheckExact(entries)) {
    poison(h,txn); PyErr_SetString(PyExc_TypeError,"calls arguments require frozen pairs"); return NULL;
  }
  size_t count=(size_t)PyTuple_GET_SIZE(entries);
  if (count>DML_BUILTIN_MAX_ARGUMENTS) {
    dml_calls_node out={0}; dml_service_error e={0};
    dml_service_code code=dml_calls_arguments(h->recorder,txn,NULL,count,&out,&e);
    return dml_python_raise_service(self,code,&e);
  }
  dml_calls_argument native[DML_BUILTIN_MAX_ARGUMENTS];
  for (size_t i=0;i<count;i++) {
    PyObject *pair=PyTuple_GET_ITEM(entries,(Py_ssize_t)i);
    if (!PyTuple_CheckExact(pair) || PyTuple_GET_SIZE(pair)!=2) {
      poison(h,txn); PyErr_SetString(PyExc_TypeError,"calls arguments require frozen key/node pairs"); return NULL;
    }
    node_handle *source=node_from(PyTuple_GET_ITEM(pair,1));
    if (!source || !dml_python_read_bytes(PyTuple_GET_ITEM(pair,0),&native[i].key)) { poison(h,txn); return NULL; }
    native[i].source=&source->node;
  }
  node_handle *node; PyObject *capsule=node_capsule(&node);
  if (!capsule) { poison(h,txn); return NULL; }
  dml_service_error e={0}; dml_service_code code=dml_calls_arguments(h->recorder,txn,native,count,&node->node,&e);
  return publish_node(self,h,txn,capsule,node,code,&e);
}
static PyObject *calls_call(PyObject *self,PyObject *args) {
  PyObject *rec,*owner,*func_obj,*binding_obj,*argument_obj; dml_txn *txn; dml_bytes func; dml_object_id binding;
  if (!PyArg_ParseTuple(args,"OOOOO:calls_call",&rec,&owner,&func_obj,&binding_obj,&argument_obj)) return NULL;
  recorder_handle *h=recorder_from(rec);
  if (!h || !dml_python_get_txn(owner,&txn)) return NULL;
  node_handle *arguments=node_from(argument_obj);
  if (!arguments || !dml_python_read_bytes(func_obj,&func) || !dml_python_read_id(binding_obj,&binding)) {
    poison(h,txn); return NULL;
  }
  node_handle *node; PyObject *capsule=node_capsule(&node);
  if (!capsule) { poison(h,txn); return NULL; }
  dml_service_error e={0}; dml_service_code code=dml_calls_call(h->recorder,txn,func,&binding,&arguments->node,&node->node,&e);
  return publish_node(self,h,txn,capsule,node,code,&e);
}
static PyObject *calls_returned(PyObject *self,PyObject *args) {
  PyObject *rec,*owner,*returned_obj,*inputs_obj; dml_txn *txn;
  if (!PyArg_ParseTuple(args,"OOOO:calls_returned",&rec,&owner,&returned_obj,&inputs_obj)) return NULL;
  recorder_handle *h=recorder_from(rec);
  if (!h || !dml_python_get_txn(owner,&txn)) return NULL;
  node_handle *returned=node_from(returned_obj),*inputs=node_from(inputs_obj);
  if (!returned || !inputs) { poison(h,txn); return NULL; }
  node_handle *node; PyObject *capsule=node_capsule(&node);
  if (!capsule) { poison(h,txn); return NULL; }
  dml_service_error e={0}; dml_service_code code=dml_calls_returned(h->recorder,txn,&returned->node,&inputs->node,&node->node,&e);
  return publish_node(self,h,txn,capsule,node,code,&e);
}
static PyObject *calls_supports(PyObject *self,PyObject *args) {
  PyObject *rec,*owner,*func_obj,*binding_obj; dml_txn *txn; dml_bytes func; dml_object_id binding;
  if (!PyArg_ParseTuple(args,"OOOO:calls_supports",&rec,&owner,&func_obj,&binding_obj)) return NULL;
  recorder_handle *h=recorder_from(rec);
  if (!h || !dml_python_get_txn(owner,&txn)) return NULL;
  if (!dml_python_read_bytes(func_obj,&func) || !dml_python_read_id(binding_obj,&binding)) { poison(h,txn); return NULL; }
  dml_service_error e={0}; dml_service_code code=dml_calls_supports(h->recorder,txn,func,&binding,&e);
  if (code!=DML_SERVICE_OK) return dml_python_raise_service(self,code,&e);
  Py_RETURN_NONE;
}
static PyObject *calls_trace(PyObject *self,PyObject *args) {
  PyObject *rec,*owner; dml_txn *txn;
  if (!PyArg_ParseTuple(args,"OO:calls_trace",&rec,&owner)) return NULL;
  recorder_handle *h=recorder_from(rec); if (!h || !dml_python_get_txn(owner,&txn)) return NULL;
  dml_object_id id={0}; dml_service_error e={0}; dml_service_code code=dml_calls_trace(h->recorder,txn,&id,&e);
  if (code!=DML_SERVICE_OK) return dml_python_raise_service(self,code,&e);
  PyObject *result=PyBytes_FromStringAndSize((const char *)id.bytes,16); if (!result) poison(h,txn); return result;
}
static PyObject *calls_dag(PyObject *self,PyObject *args) {
  PyObject *rec,*owner,*obj; dml_txn *txn;
  if (!PyArg_ParseTuple(args,"OOO:calls_dag",&rec,&owner,&obj)) return NULL;
  recorder_handle *h=recorder_from(rec);
  if (!h || !dml_python_get_txn(owner,&txn)) return NULL;
  node_handle *node=node_from(obj);
  if (!node) { poison(h,txn); return NULL; }
  dml_object_id id={0}; dml_service_error e={0}; dml_service_code code=dml_calls_dag(h->recorder,txn,&node->node,&id,&e);
  if (code!=DML_SERVICE_OK) return dml_python_raise_service(self,code,&e);
  PyObject *result=PyBytes_FromStringAndSize((const char *)id.bytes,16); if (!result) poison(h,txn); return result;
}
static PyObject *calls_binding_put(PyObject *self,PyObject *args) {
  PyObject *owner,*source_obj,*limits_obj=Py_None; dml_txn *txn; dml_bytes source; dml_calls_limits limits;
  if (!PyArg_ParseTuple(args,"OO|O:calls_binding_put",&owner,&source_obj,&limits_obj) ||
      !dml_python_get_txn(owner,&txn)) return NULL;
  if (!dml_python_read_bytes(source_obj,&source) || !limits_from(limits_obj,&limits)) { dml_txn_poison(txn); return NULL; }
  dml_object_id id={0}; dml_service_error e={0}; dml_service_code code=dml_calls_binding_put(txn,source,&limits,&id,&e);
  if (code!=DML_SERVICE_OK) return dml_python_raise_service(self,code,&e);
  PyObject *result=PyBytes_FromStringAndSize((const char *)id.bytes,16); if (!result) dml_txn_poison(txn); return result;
}
static PyObject *calls_closure_put(PyObject *self,PyObject *args) {
  PyObject *owner,*intent_obj,*implementation_obj,*entries,*limits_obj=Py_None;
  dml_txn *txn; dml_bytes intent,implementation; dml_calls_limits limits;
  if (!PyArg_ParseTuple(args,"OOOO|O:calls_closure_put",&owner,&intent_obj,&implementation_obj,&entries,&limits_obj) ||
      !dml_python_get_txn(owner,&txn)) return NULL;
  if (!dml_python_read_bytes(intent_obj,&intent) || !dml_python_read_bytes(implementation_obj,&implementation) ||
      !limits_from(limits_obj,&limits)) { dml_txn_poison(txn); return NULL; }
  if (!PyTuple_CheckExact(entries)) {
    dml_txn_poison(txn); PyErr_SetString(PyExc_TypeError,"closure captures require frozen pairs"); return NULL;
  }
  size_t count=(size_t)PyTuple_GET_SIZE(entries);
  if (count>DML_CALLS_MAX_CAPTURES) {
    dml_object_id out={0}; dml_service_error e={0};
    dml_service_code code=dml_calls_closure_put(txn,intent,implementation,NULL,count,&limits,&out,&e);
    return dml_python_raise_service(self,code,&e);
  }
  dml_calls_capture captures[DML_CALLS_MAX_CAPTURES];
  for (size_t i=0;i<count;i++) {
    PyObject *pair=PyTuple_GET_ITEM(entries,(Py_ssize_t)i);
    if (!PyTuple_CheckExact(pair) || PyTuple_GET_SIZE(pair)!=2) {
      dml_txn_poison(txn); PyErr_SetString(PyExc_TypeError,"closure captures require frozen name/ID pairs"); return NULL;
    }
    if (!dml_python_read_bytes(PyTuple_GET_ITEM(pair,0),&captures[i].name) ||
        !dml_python_read_id(PyTuple_GET_ITEM(pair,1),&captures[i].dag)) { dml_txn_poison(txn); return NULL; }
  }
  dml_object_id id={0}; dml_service_error e={0};
  dml_service_code code=dml_calls_closure_put(txn,intent,implementation,captures,count,&limits,&id,&e);
  if (code!=DML_SERVICE_OK) return dml_python_raise_service(self,code,&e);
  PyObject *result=PyBytes_FromStringAndSize((const char *)id.bytes,16); if (!result) dml_txn_poison(txn); return result;
}
static PyObject *calls_closure_inspect(PyObject *self,PyObject *args) {
  PyObject *owner,*dag_obj,*names_obj,*limits_obj=Py_None; dml_txn *txn; dml_object_id dag; dml_calls_limits limits;
  if (!PyArg_ParseTuple(args,"OOO|O:calls_closure_inspect",&owner,&dag_obj,&names_obj,&limits_obj) ||
      !dml_python_get_txn(owner,&txn) || !dml_python_read_id(dag_obj,&dag) || !limits_from(limits_obj,&limits)) return NULL;
  if (!PyTuple_CheckExact(names_obj)) {
    PyErr_SetString(PyExc_TypeError,"closure names require frozen names"); return NULL;
  }
  size_t count=(size_t)PyTuple_GET_SIZE(names_obj);
  if (count>DML_CALLS_MAX_CAPTURES) {
    dml_calls_closure out={0}; dml_service_error e={0};
    dml_service_code code=dml_calls_closure_inspect(txn,&dag,NULL,count,&limits,&out,&e);
    return dml_python_raise_service(self,code,&e);
  }
  dml_bytes names[DML_CALLS_MAX_CAPTURES];
  for (size_t i=0;i<count;i++) if (!dml_python_read_bytes(PyTuple_GET_ITEM(names_obj,(Py_ssize_t)i),&names[i])) return NULL;
  dml_calls_closure closure={0}; dml_service_error e={0};
  dml_service_code code=dml_calls_closure_inspect(txn,&dag,names,count,&limits,&closure,&e);
  if (code!=DML_SERVICE_OK) return dml_python_raise_service(self,code,&e);
  PyObject *captures=PyTuple_New((Py_ssize_t)closure.capture_count),*result=NULL;
  if (!captures) goto done;
  for (size_t i=0;i<closure.capture_count;i++) {
    dml_calls_owned_capture *capture=&closure.captures[i];
    PyObject *pair=Py_BuildValue("(y#y#)",capture->name.data,(Py_ssize_t)capture->name.len,capture->dag.bytes,(Py_ssize_t)16);
    if (!pair) goto done;
    PyTuple_SET_ITEM(captures,(Py_ssize_t)i,pair);
  }
  result=Py_BuildValue("(y#y#y#O)",closure.dag.bytes,(Py_ssize_t)16,
      closure.intent.data,(Py_ssize_t)closure.intent.len,closure.implementation.data,(Py_ssize_t)closure.implementation.len,captures);
done:
  Py_XDECREF(captures); dml_calls_closure_free(&closure); return result;
}
static PyMethodDef methods[]={
  {"calls_new",calls_new,METH_VARARGS,"Create a detached native recorder."},
  {"calls_poison",calls_poison,METH_VARARGS,"Poison a native recorder."},
  {"calls_finish",calls_finish,METH_VARARGS,"Finish a native recorder without committing."},
  {"calls_close",calls_close,METH_VARARGS,"Destroy a native recorder, idempotently."},
  {"calls_load",calls_load,METH_VARARGS,"Load an exact profile into a recorder."},
  {"calls_literal",calls_literal,METH_VARARGS,"Author a canonical packed literal."},
  {"calls_source",calls_source,METH_VARARGS,"Author an exact named literal source."},
  {"calls_arguments",calls_arguments,METH_VARARGS,"Author exact argument sources."},
  {"calls_call",calls_call,METH_VARARGS,"Append a fixed builtin call."},
  {"calls_supports",calls_supports,METH_VARARGS,"Validate and charge an exact scoped binding."},
  {"calls_trace",calls_trace,METH_VARARGS,"Author ordered successful positions."},
  {"calls_returned",calls_returned,METH_VARARGS,"Author exact return evidence."},
  {"calls_dag",calls_dag,METH_VARARGS,"Read an owned node's exact DAG."},
  {"calls_binding_put",calls_binding_put,METH_VARARGS,"Author a structural builtin binding."},
  {"calls_closure_put",calls_closure_put,METH_VARARGS,"Author exact implementation captures."},
  {"calls_closure_inspect",calls_closure_inspect,METH_VARARGS,"Inspect copied exact closure slots."},
  {NULL,NULL,0,NULL}
};
int dml_python_register_calls(PyObject *module) { return PyModule_AddFunctions(module,methods); }
