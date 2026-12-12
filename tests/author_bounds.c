#include <stdio.h>
#include <stdlib.h>
#include <dml/author.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"author_bounds:%d: %s\n",__LINE__,#x); exit(1); } } while(0)
int main(void) {
  dml_author_plan *p=NULL; dml_service_error e={0}; dml_service_code code;
#if defined(DML_AUTHOR_TEST_VALUES)
  dml_author_value v[33]={0}; size_t children[32];
  for (size_t i=0;i<32;i++) { v[i].value.scalar.kind=DML_DATUM_I64; v[i].value.scalar.value.i64=(int64_t)i; children[i]=i; }
  v[32]=(dml_author_value){.kind=DML_AUTHOR_LIST,.value.children={children,32}};
  code=dml_author_plan_create(v,33,32,&p,&e);
#elif defined(DML_AUTHOR_TEST_MEMBERS)
  size_t children[33]={0}; dml_author_value v[]={
    {.kind=DML_AUTHOR_SCALAR,.value.scalar={.kind=DML_DATUM_NULL}},
    {.kind=DML_AUTHOR_LIST,.value.children={children,33}}
  };
  code=dml_author_plan_create(v,2,1,&p,&e);
#elif defined(DML_AUTHOR_TEST_DEPTH)
  dml_author_value v[34]={0}; size_t children[33]; v[0].value.scalar.kind=DML_DATUM_NULL;
  for (size_t i=1;i<34;i++) { children[i-1]=i-1; v[i]=(dml_author_value){.kind=DML_AUTHOR_LIST,.value.children={&children[i-1],1}}; }
  code=dml_author_plan_create(v,34,33,&p,&e);
  CHECK(code==DML_SERVICE_INVALID_BOUNDS && !p);
  /* Generated payload MAP/STRING levels count, not only Error operands. */
  dml_author_value errors[16];
  for (size_t i=0;i<16;i++) errors[i]=(dml_author_value){.kind=DML_AUTHOR_ERROR,
    .value.error={{0},{0},{0},i?i-1:DML_AUTHOR_ABSENT,DML_AUTHOR_ABSENT}};
  code=dml_author_plan_create(errors,16,15,&p,&e);
#elif defined(DML_AUTHOR_TEST_BYTES)
  size_t children[]={0,1}; dml_author_value v[]={
    {.kind=DML_AUTHOR_SCALAR,.value.scalar={.kind=DML_DATUM_I64,.value.i64=1}},
    {.kind=DML_AUTHOR_SCALAR,.value.scalar={.kind=DML_DATUM_I64,.value.i64=2}},
    {.kind=DML_AUTHOR_LIST,.value.children={children,2}}
  };
  code=dml_author_plan_create(v,3,2,&p,&e);
#elif defined(DML_AUTHOR_TEST_RECORD)
  uint8_t bytes[128]={0}; dml_author_value v={.kind=DML_AUTHOR_SCALAR,.value.scalar={.kind=DML_DATUM_BYTES,.value.bytes={bytes,sizeof(bytes)}}};
  code=dml_author_plan_create(&v,1,0,&p,&e);
#else
#error missing author bound variant
#endif
  CHECK(code==DML_SERVICE_INVALID_BOUNDS && !p && e.cause==DML_INVALID_BOUNDS);
  puts("native author reduced resource ceiling passed"); return 0;
}
