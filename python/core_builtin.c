#define PY_SSIZE_T_CLEAN
#include "core_internal.h"
#include "dml/builtin.h"
#include "../src/repo_internal.h"

static int limits_from(PyObject *obj,dml_builtin_limits *out) {
  *out=(dml_builtin_limits)DML_BUILTIN_LIMITS_DEFAULT;
  if (obj==Py_None) return 1;
  if (!PyTuple_Check(obj) || PyTuple_GET_SIZE(obj)!=5) {
    PyErr_SetString(PyExc_TypeError,"builtin limits must be a five-integer tuple"); return 0;
  }
  size_t values[5];
  for (size_t i=0;i<5;i++) {
    PyObject *value=PyTuple_GET_ITEM(obj,(Py_ssize_t)i);
    if (!PyLong_Check(value) || PyBool_Check(value)) { PyErr_SetString(PyExc_TypeError,"builtin limits must be integers"); return 0; }
    values[i]=PyLong_AsSize_t(value); if (PyErr_Occurred()) return 0;
  }
  *out=(dml_builtin_limits){values[0],values[1],values[2],values[3],values[4]}; return 1;
}
static PyObject *id_bytes(dml_object_id id) { return PyBytes_FromStringAndSize((const char *)id.bytes,16); }
static PyObject *buffer_bytes(dml_buffer b) { return PyBytes_FromStringAndSize(b.data?(const char *)b.data:"",(Py_ssize_t)b.len); }
static int set_id(PyObject *dict,const char *key,dml_object_id id) {
  PyObject *value=id_bytes(id); if (!value) return 0;
  int ok=PyDict_SetItemString(dict,key,value)==0; Py_DECREF(value); return ok;
}
static int set_buffer(PyObject *dict,const char *key,dml_buffer b) {
  PyObject *value=buffer_bytes(b); if (!value) return 0;
  int ok=PyDict_SetItemString(dict,key,value)==0; Py_DECREF(value); return ok;
}
static PyObject *ids(const dml_object_id *items,size_t n) {
  PyObject *result=PyTuple_New((Py_ssize_t)n); if (!result) return NULL;
  for (size_t i=0;i<n;i++) {
    PyObject *id=id_bytes(items[i]); if (!id) { Py_DECREF(result); return NULL; }
    PyTuple_SET_ITEM(result,(Py_ssize_t)i,id);
  }
  return result;
}
static PyObject *profile_dict(const dml_builtin_profile *p) {
  static const char *const names[]={"","binding","literal","literal-source","arguments","operation","trace","return"};
  PyObject *result=Py_BuildValue("{s:s,s:i}","role",names[p->role],"node_kind",(int)p->node_kind);
  if (!result) return NULL;
  if (!set_id(result,"dag",p->dag) || !set_id(result,"datum",p->datum) || !set_id(result,"node",p->node) ||
      !set_buffer(result,"packed",p->packed) || !set_buffer(result,"source_uri",p->source_uri) ||
      !set_buffer(result,"func_uri",p->func_uri) || !set_buffer(result,"name",p->name) ||
      !set_id(result,"source_dag",p->source_dag) || !set_id(result,"source_node",p->source_node) ||
      !set_id(result,"binding",p->binding) || !set_id(result,"arguments",p->arguments) ||
      !set_id(result,"returned",p->returned) || !set_id(result,"trace",p->trace) || !set_id(result,"inputs",p->inputs)) goto fail;
  PyObject *entries=PyTuple_New((Py_ssize_t)p->entry_count); if (!entries) goto fail;
  for (size_t i=0;i<p->entry_count;i++) {
    PyObject *pair=Py_BuildValue("(y#y#)",p->entries[i].key.data?(const char *)p->entries[i].key.data:"",
        (Py_ssize_t)p->entries[i].key.len,p->entries[i].source.bytes,(Py_ssize_t)16);
    if (!pair) { Py_DECREF(entries); goto fail; }
    PyTuple_SET_ITEM(entries,(Py_ssize_t)i,pair);
  }
  int ok=PyDict_SetItemString(result,"entries",entries)==0; Py_DECREF(entries); if (!ok) goto fail;
  PyObject *calls=ids(p->positions,p->position_count); if (!calls) goto fail;
  ok=PyDict_SetItemString(result,"calls",calls)==0; Py_DECREF(calls); if (!ok) goto fail;
  return result;
fail:
  Py_DECREF(result); return NULL;
}
static PyObject *builtin_inspect(PyObject *self,PyObject *args) {
  PyObject *owner,*id_obj,*seen=Py_None,*limits_obj=Py_None;
  if (!PyArg_ParseTuple(args,"OO|OO:builtin_inspect",&owner,&id_obj,&seen,&limits_obj)) return NULL;
  dml_txn *t; dml_object_id id,prior[DML_BUILTIN_MAX_PROFILES]; size_t n=0; dml_builtin_limits limits;
  if (!dml_python_get_txn(owner,&t) || !dml_python_read_id(id_obj,&id) || !limits_from(limits_obj,&limits)) return NULL;
  if (seen!=Py_None) {
    if (!PyTuple_Check(seen) || PyTuple_GET_SIZE(seen)>DML_BUILTIN_MAX_PROFILES) {
      PyErr_SetString(PyExc_ValueError,"builtin seen must be a tuple of at most 64 IDs"); return NULL;
    }
    n=(size_t)PyTuple_GET_SIZE(seen);
    for (size_t i=0;i<n;i++) if (!dml_python_read_id(PyTuple_GET_ITEM(seen,(Py_ssize_t)i),&prior[i])) return NULL;
  }
  dml_builtin_graph graph={0}; dml_service_error e={0};
  dml_service_code code=dml_builtin_inspect(t,&id,&limits,n?prior:NULL,n,&graph,&e);
  if (code!=DML_SERVICE_OK) return dml_python_raise_service(self,code,&e);
  PyObject *rows=PyTuple_New((Py_ssize_t)graph.profile_count),*reached=NULL,*result=NULL;
  if (!rows) goto done;
  for (size_t i=0;i<graph.profile_count;i++) {
    PyObject *row=profile_dict(&graph.profiles[i]); if (!row) goto done;
    PyTuple_SET_ITEM(rows,(Py_ssize_t)i,row);
  }
  reached=ids(graph.reached,graph.reached_count); if (!reached) goto done;
  result=Py_BuildValue("{s:O,s:O,s:y#}","profiles",rows,"reached",reached,"root",graph.root.bytes,(Py_ssize_t)16);
done:
  Py_XDECREF(rows); Py_XDECREF(reached); dml_builtin_graph_free(&graph); return result;
}
static PyObject *value_dict(dml_builtin_value *v) {
  return Py_BuildValue("{s:y#,s:y#,s:i,s:y#}","datum",v->datum.bytes,(Py_ssize_t)16,
      "node",v->node.bytes,(Py_ssize_t)16,"node_kind",(int)v->node_kind,
      "packed",v->packed.data,(Py_ssize_t)v->packed.len);
}
static PyObject *builtin_evaluate(PyObject *self,PyObject *args) {
  PyObject *owner,*func_obj,*binding_obj,*args_obj,*limits_obj=Py_None;
  if (!PyArg_ParseTuple(args,"OOOO|O:builtin_evaluate",&owner,&func_obj,&binding_obj,&args_obj,&limits_obj)) return NULL;
  dml_txn *t; dml_bytes func; dml_object_id binding,arguments; dml_builtin_limits limits;
  if (!dml_python_get_txn(owner,&t) || !dml_python_read_bytes(func_obj,&func) ||
      !dml_python_read_id(binding_obj,&binding) || !dml_python_read_id(args_obj,&arguments) || !limits_from(limits_obj,&limits)) return NULL;
  dml_builtin_value value={0}; dml_service_error e={0};
  dml_service_code code=dml_builtin_evaluate(t,func,&binding,&arguments,&limits,&value,&e);
  if (code!=DML_SERVICE_OK) return dml_python_raise_service(self,code,&e);
  PyObject *result=value_dict(&value); dml_builtin_value_free(&value);
  /* A caught Python allocation failure cannot commit an unreported mutation. */
  if (!result) dml_txn_poison(t);
  return result;
}
static PyObject *builtin_recompute(PyObject *self,PyObject *args) {
  PyObject *owner,*id_obj,*limits_obj=Py_None;
  if (!PyArg_ParseTuple(args,"OO|O:builtin_recompute",&owner,&id_obj,&limits_obj)) return NULL;
  dml_txn *t; dml_object_id id; dml_builtin_limits limits;
  if (!dml_python_get_txn(owner,&t) || !dml_python_read_id(id_obj,&id) || !limits_from(limits_obj,&limits)) return NULL;
  dml_builtin_value value={0}; dml_service_error e={0};
  dml_service_code code=dml_builtin_recompute(t,&id,&limits,&value,&e);
  if (code!=DML_SERVICE_OK) return dml_python_raise_service(self,code,&e);
  PyObject *result=value_dict(&value); dml_builtin_value_free(&value); if (!result) dml_txn_poison(t);
  return result;
}
static PyObject *builtin_supports(PyObject *self,PyObject *args) {
  PyObject *func_obj,*source_obj; dml_bytes func,source;
  if (!PyArg_ParseTuple(args,"OO:builtin_supports",&func_obj,&source_obj) ||
      !dml_python_read_bytes(func_obj,&func) || !dml_python_read_bytes(source_obj,&source)) return NULL;
  dml_service_error e={0}; dml_service_code code=dml_builtin_supports(func,source,&e);
  if (code!=DML_SERVICE_OK) return dml_python_raise_service(self,code,&e);
  Py_RETURN_NONE;
}
static PyMethodDef methods[]={
  {"builtin_inspect",builtin_inspect,METH_VARARGS,"Strict copied builtin graph inspection."},
  {"builtin_evaluate",builtin_evaluate,METH_VARARGS,"Evaluate a fixed builtin in a caller writer."},
  {"builtin_recompute",builtin_recompute,METH_VARARGS,"Recompute a strict builtin profile in a caller writer."},
  {"builtin_supports",builtin_supports,METH_VARARGS,"Check exact fixed builtin func/source support."},
  {NULL,NULL,0,NULL}
};
int dml_python_register_builtin(PyObject *module) { return PyModule_AddFunctions(module,methods); }
