#ifndef DML_DML_H
#define DML_DML_H

#define DML_VERSION "0.1.0"

#include "dml/admin.h"
#include "dml/author.h"
#include "dml/builtin.h"
#include "dml/calls.h"
#include "dml/cas.h"
#include "dml/error.h"
#include "dml/endpoint.h"
#include "dml/history.h"
#include "dml/manifest.h"
#include "dml/merge.h"
#include "dml/profile.h"
#include "dml/service.h"
#include "dml/sync.h"
#include "dml/structured.h"
#include "dml/operation.h"
#include "dml/object.h"
#include "dml/record.h"
#include "dml/repo.h"
#include "dml/transfer.h"

const char *dml_version(void);

#endif
