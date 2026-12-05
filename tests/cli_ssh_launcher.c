/* Test-only ssh executable: route real client pipes to the CLI serve process. */
#include <stdio.h>
#include <stdlib.h>
#ifdef _WIN32
#include <windows.h>

static int append_quoted(char *buf, size_t cap, size_t *pos, const char *arg) {
  if (*pos + 3 >= cap) return 0;
  if (*pos > 0) buf[(*pos)++] = ' ';
  buf[(*pos)++] = '"';
  for (const char *p = arg; *p != '\0'; ++p) {
    if (*p == '\\' || *p == '"') {
      size_t slashes = 0;
      while (*p == '\\') {
        slashes++;
        p++;
      }
      if (*p == '\0') {
        if (*pos + slashes * 2 + 2 >= cap) return 0;
        for (size_t i = 0; i < slashes * 2; ++i) buf[(*pos)++] = '\\';
        break;
      }
      if (*p == '"') {
        if (*pos + slashes * 2 + 3 >= cap) return 0;
        for (size_t i = 0; i < slashes * 2 + 1; ++i) buf[(*pos)++] = '\\';
        buf[(*pos)++] = '"';
      } else {
        if (*pos + slashes + 2 >= cap) return 0;
        for (size_t i = 0; i < slashes; ++i) buf[(*pos)++] = '\\';
        buf[(*pos)++] = *p;
      }
    } else {
      if (*pos + 2 >= cap) return 0;
      buf[(*pos)++] = *p;
    }
  }
  if (*pos + 2 >= cap) return 0;
  buf[(*pos)++] = '"';
  buf[*pos] = '\0';
  return 1;
}
#else
#include <unistd.h>
#endif

int main(int argc, char **argv) {
  const char *python = getenv("DML_TEST_PYTHON");
  const char *fixture = getenv("DML_TEST_CLI_SSH_FIXTURE");
  if (python == NULL || fixture == NULL || argc < 2) return 2;
#ifdef _WIN32
  /* Killing the launcher must also kill its serve child (e.g. on piece-budget pause).
     Start suspended so there is no race before assigning the job object. */
  HANDLE job = CreateJobObjectA(NULL, NULL);
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {0};
  STARTUPINFOA startup = {0};
  PROCESS_INFORMATION process = {0};
  DWORD status = 2;
  char command[32768];
  size_t pos = 0;
  if (job == NULL) return 2;
  command[0] = '\0';
  if (!append_quoted(command, sizeof(command), &pos, python) ||
      !append_quoted(command, sizeof(command), &pos, "-B") ||
      !append_quoted(command, sizeof(command), &pos, fixture)) {
    CloseHandle(job);
    return 2;
  }
  for (int i = 1; i < argc; ++i) {
    if (!append_quoted(command, sizeof(command), &pos, argv[i])) {
      CloseHandle(job);
      return 2;
    }
  }
  limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
    CloseHandle(job);
    return 2;
  }
  startup.cb = sizeof(startup);
  startup.dwFlags = STARTF_USESTDHANDLES;
  startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
  startup.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
  startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);
  if (!CreateProcessA(python, command, NULL, NULL, TRUE, CREATE_SUSPENDED, NULL, NULL, &startup, &process)) {
    CloseHandle(job);
    return 2;
  }
  if (!AssignProcessToJobObject(job, process.hProcess) || ResumeThread(process.hThread) == (DWORD)-1) {
    TerminateProcess(process.hProcess, 2);
  }
  WaitForSingleObject(process.hProcess, INFINITE);
  GetExitCodeProcess(process.hProcess, &status);
  CloseHandle(process.hThread);
  CloseHandle(process.hProcess);
  CloseHandle(job);
  return (int)status;
#else
  char **child = calloc((size_t)argc + 4, sizeof(*child));
  if (child == NULL) return 2;
  child[0] = (char *)python;
  child[1] = "-B";
  child[2] = (char *)fixture;
  for (int i = 1; i < argc; ++i) child[i + 2] = argv[i];
  execv(python, child);
  perror("executing CLI SSH fixture");
  free(child);
  return 2;
#endif
}
