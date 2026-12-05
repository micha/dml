/* Test-only executable bridge to the stdlib protocol fixture. */
#include <stdlib.h>
#ifdef _WIN32
#include <stdio.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

int main(void) {
    const char *python = getenv("DML_TEST_ADAPTER_PYTHON");
    const char *fixture = getenv("DML_TEST_ADAPTER_FIXTURE");
    if (python == NULL || fixture == NULL) return 2;
#ifdef _WIN32
    /* Killing the launcher must also kill its fixture child on a deadline.
       Start suspended so there is no race before assigning the job. */
    HANDLE job = CreateJobObjectA(NULL, NULL);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {0};
    STARTUPINFOA startup = {0};
    PROCESS_INFORMATION process = {0};
    DWORD status = 2;
    char command[32768];
    int count = snprintf(command, sizeof(command), "\"%s\" -B \"%s\"", python, fixture);
    if (job == NULL || count < 0 || (size_t)count >= sizeof(command)) return 2;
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
    const char *const args[] = {python, "-B", fixture, NULL};
    execv(python, (char *const *)args);
    return 2;
#endif
}
