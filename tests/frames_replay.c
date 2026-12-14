/* One public C API call per input row. Observations contain no verdicts. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dml/transfer.h"

static dml_bytes text(const char *s) { return (dml_bytes){(const uint8_t *)s, strlen(s)}; }
int main(int argc, char **argv) {
  if (argc != 3) return 2;
  dml_repo *repo = NULL; dml_txn *txn = NULL;
  /* Fixed fixture identity: CHILD from the independent empty-tree merge chain. */
  const dml_object_id child = {{0x96,0x4f,0x70,0xd2,0x9d,0x2e,0x06,0x52,0x3c,0x0f,0xde,0xd8,0xf1,0xd9,0x45,0x28}};
  char input[1024];
  while (fgets(input, sizeof(input), stdin) != NULL) {
    char *op = strtok(input, "\t\r\n"), *arg = strtok(NULL, "\t\r\n");
    if (op == NULL || arg == NULL) return 2;
    dml_status status; dml_repo_stats stats = {0}; bool observed_stats = false;
    if (strcmp(op, "open") == 0) status = dml_repo_open(argv[1], &(dml_repo_options){.create = true}, &repo, NULL);
    else if (strcmp(op, "begin") == 0) status = dml_txn_begin(repo, strcmp(arg, "write") == 0 ? DML_TXN_WRITE : DML_TXN_READ, &txn, NULL);
    else if (strcmp(op, "import") == 0 || strcmp(op, "null_import") == 0) {
      char path[4096]; int n = snprintf(path, sizeof(path), "%s/%s", argv[2], arg);
      if (n <= 0 || (size_t)n >= sizeof(path)) return 2;
      status = dml_txn_import_frames_file(strcmp(op, "null_import") == 0 ? NULL : txn,
        strcmp(arg, "null") == 0 ? NULL : strcmp(arg, "empty-path") == 0 ? "" : path, NULL);
    } else if (strcmp(op, "stats") == 0) { status = dml_txn_stats(txn, &stats, NULL); observed_stats = true; }
    else if (strcmp(op, "commit") == 0) status = dml_txn_commit(&txn, NULL);
    else if (strcmp(op, "abort") == 0) { dml_txn_abort(&txn); status = DML_OK; }
    else if (strcmp(op, "define") == 0) status = dml_txn_remote_create(txn, text("origin"), text("filesystem"), text("A"), NULL);
    else if (strcmp(op, "track") == 0) {
      const dml_remote_expected expected = {true, {(const uint8_t *)"filesystem", 10}, {(const uint8_t *)"A", 1}};
      const dml_tracking_update update = {.kind = DML_REF_HEAD, .name = {(const uint8_t *)"main", 4}, .action = DML_TRACKING_PUT, .target = child};
      status = dml_txn_remote_apply_expected(txn, text("origin"), &expected, DML_REMOTE_KEEP, NULL, &update, 1, NULL);
    } else if (strcmp(op, "close") == 0) status = dml_repo_close(&repo, NULL);
    else return 2;
    printf("{\"status\":\"%s\",\"objects\":%lld,\"tracking\":%lld,\"remotes\":%lld,\"refs\":%lld,\"receipts\":%lld}\n",
      dml_status_name(status), observed_stats ? (long long)(stats.datums + stats.nodes + stats.dags + stats.trees + stats.commits) : -1,
      observed_stats ? (long long)stats.tracking : -1, observed_stats ? (long long)stats.named_remotes : -1,
      observed_stats ? (long long)(stats.heads + stats.tags + stats.index) : -1, observed_stats ? (long long)stats.push_receipts : -1);
  }
  return repo == NULL && txn == NULL ? 0 : 2;
}
