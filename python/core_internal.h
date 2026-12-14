#ifndef DML_PYTHON_CORE_INTERNAL_H
#define DML_PYTHON_CORE_INTERNAL_H

/* Private CPython glue; never installed with the native C API. */
#include <Python.h>
#include "dml/repo.h"
#include "dml/service.h"
#include "dml/author.h"
#include "dml/cas.h"

#ifdef DML_PRIVATE_REPLAY
#define DML_PYTHON_MODULE_NAME "_dml_core"
#else
#define DML_PYTHON_MODULE_NAME "daggerml.core"
#endif

int dml_python_get_txn(PyObject *owner, dml_txn **out);
int dml_python_repo_acquire(PyObject *owner, dml_repo **out);
void dml_python_repo_release(PyObject *owner);
int dml_python_repo_enter(PyObject *owner);
void dml_python_repo_leave(PyObject *owner);
PyObject *dml_python_pack_info(const dml_cas_pack_info *pack);
int dml_python_read_pack_info(PyObject *value, dml_cas_pack_info *out);
/* Borrowed repository capsule for owning service handles; never retain a txn. */
PyObject *dml_python_txn_repo(PyObject *owner);
int dml_python_read_bytes(PyObject *value, dml_bytes *out);
int dml_python_read_id(PyObject *value, dml_object_id *out);
PyObject *dml_python_raise_service(PyObject *module, dml_service_code code,
    const dml_service_error *error);
int dml_python_register_services(PyObject *module);
int dml_python_register_builtin(PyObject *module);
int dml_python_register_calls(PyObject *module);
int dml_python_register_transfer(PyObject *module);
int dml_python_register_manifest(PyObject *module);
int dml_python_register_author_wip(PyObject *module);
int dml_python_register_structured(PyObject *module);
int dml_python_register_operation(PyObject *module);
int dml_python_register_admin(PyObject *module);
int dml_python_register_endpoint(PyObject *module);
int dml_python_register_sync(PyObject *module);
int dml_python_register_cas(PyObject *module);
const dml_author_plan *dml_python_get_author_plan(PyObject *owner);

#endif
