/* Public installed headers and library must agree without Python or vendors. */
#include <dml/error.h>
#include <dml/object.h>
#include <dml/record.h>
#include <dml/repo.h>
#include <dml/transfer.h>
#include <dml/dml.h>

#include <stdio.h>
#include <string.h>

int main(void) {
  if (strcmp(dml_version(), DML_VERSION) != 0) {
    fputs("installed header/library version mismatch\n", stderr);
    return 1;
  }
  puts(dml_version());
  return 0;
}
