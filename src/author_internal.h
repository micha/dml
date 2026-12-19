#ifndef DML_AUTHOR_INTERNAL_H
#define DML_AUTHOR_INTERNAL_H
#include "dml/author.h"

#ifndef DML_AUTHOR_VALUE_LIMIT
#define DML_AUTHOR_VALUE_LIMIT DML_AUTHOR_MAX_VALUES
#endif
#ifndef DML_AUTHOR_MEMBER_LIMIT
#define DML_AUTHOR_MEMBER_LIMIT DML_AUTHOR_MAX_MEMBERS
#endif
#ifndef DML_AUTHOR_PIN_LIMIT
#define DML_AUTHOR_PIN_LIMIT DML_AUTHOR_MEMBER_LIMIT
#endif
#ifndef DML_AUTHOR_DEPTH_LIMIT
#define DML_AUTHOR_DEPTH_LIMIT DML_AUTHOR_MAX_DEPTH
#endif
#ifndef DML_AUTHOR_BYTE_LIMIT
#define DML_AUTHOR_BYTE_LIMIT DML_AUTHOR_MAX_BYTES
#endif
#ifndef DML_AUTHOR_RECORD_LIMIT
#define DML_AUTHOR_RECORD_LIMIT DML_AUTHOR_MAX_RECORD
#endif
#ifndef DML_AUTHOR_PARENT_LIMIT
#define DML_AUTHOR_PARENT_LIMIT DML_AUTHOR_MEMBER_LIMIT
#endif
struct dml_author_capture {
  uint64_t repository;
  dml_object_id base, wip;
  bool started, terminal;
  uint8_t head[DML_NAME_MAX_SIZE], dag[DML_NAME_MAX_SIZE], index[DML_NAME_MAX_SIZE];
  size_t head_len, dag_len, index_len;
  dml_buffer tree;
  dml_dag_binding *bindings;
  size_t binding_count;
  dml_object_id *pins;
  size_t pin_count;
};
/* Trusted staged assembly; caller must validate the complete batch afterward. */
dml_service_code dml_author_private_profile_build(dml_txn *txn,dml_profile_role role,
    uint32_t node_kind,const dml_object_id *value,const dml_object_id *sources,
    size_t count,dml_author_profile_result *out,dml_service_error *error);
/* Private copied-plan integration; no layout or borrowed row escapes C. */
bool dml_author_plan_aliases(const dml_author_plan *plan,const void *p,size_t n);
size_t dml_author_plan_value_count(const dml_author_plan *plan);
const dml_object_id *dml_author_plan_external(const dml_author_plan *plan,
    size_t index,bool *require_error);
bool dml_author_private_capture_aliases(const dml_author_capture *,const void *,size_t);
bool dml_author_private_nodes_aliases(const dml_author_nodes_plan *,const void *,size_t);
dml_service_code dml_author_private_arguments(dml_txn *,const dml_author_capture *,
    dml_author_capture **,dml_service_error *);
dml_service_code dml_author_private_guards(dml_txn *,const dml_author_capture *,bool,dml_service_error *);
dml_service_code dml_author_private_clone(const dml_author_capture *,dml_author_capture **,dml_service_error *);
dml_service_code dml_author_private_retain(dml_author_capture *,const dml_author_nodes_result *,dml_service_error *);
void dml_author_private_nodes_budget(const dml_author_nodes_plan *,uint64_t *,size_t *);
dml_service_code dml_author_private_snapshot(dml_txn *,const dml_author_capture *,
    const dml_object_id *,uint64_t,size_t,dml_object_id *,dml_object_id *,dml_service_error *);
dml_service_code dml_author_private_write_wip(dml_txn *,dml_author_capture *,
    uint64_t,size_t,const dml_object_id *,dml_object_id *,dml_service_error *);
#endif
