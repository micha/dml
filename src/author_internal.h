#ifndef DML_AUTHOR_INTERNAL_H
#define DML_AUTHOR_INTERNAL_H
#include "dml/author.h"
/* Private copied-plan integration; no layout or borrowed row escapes C. */
bool dml_author_plan_aliases(const dml_author_plan *plan,const void *p,size_t n);
size_t dml_author_plan_value_count(const dml_author_plan *plan);
const dml_object_id *dml_author_plan_external(const dml_author_plan *plan,
    size_t index,bool *require_error);
#endif
