/* Test-only generic subtree boundary for Python watchdogs, never installed. */
#ifdef _WIN32
#include <windows.h>
#include <wchar.h>
#include <stdio.h>
#include <stdlib.h>

int main(void) {
    /* Python already quoted [launcher, executable, args...] with list2cmdline.
       Skip only argv[0], retaining the child's exact Unicode command line. A
       Windows executable filename cannot itself contain a double quote. */
    const wchar_t *tail = GetCommandLineW();
    if (*tail == L'"') {
        tail++;
        while (*tail && *tail != L'"') tail++;
        if (*tail) tail++;
    } else {
        while (*tail && *tail != L' ' && *tail != L'\t') tail++;
    }
    while (*tail == L' ' || *tail == L'\t') tail++;
    if (!*tail) return 125;
    wchar_t *command = _wcsdup(tail);
    HANDLE job = CreateJobObjectW(NULL, NULL);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {0};
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION accounting = {0};
    const wchar_t *cancel = _wgetenv(L"DML_TEST_CANCEL_FILE");
    const wchar_t *audit = _wgetenv(L"DML_TEST_TREE_AUDIT_FILE");
    STARTUPINFOW startup = {0};
    PROCESS_INFORMATION process = {0};
    DWORD status = 125;
    BOOL cancelled = FALSE;
    if (command == NULL || job == NULL) {
        free(command);
        if (job != NULL) CloseHandle(job);
        return 125;
    }
    /* The job HANDLE is not inheritable: killing the launcher MUST close the
       last job HANDLE even if descendants retain stdout/stderr handles. */
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
        free(command);
        CloseHandle(job);
        return 125;
    }
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    BOOL created = CreateProcessW(NULL, command, NULL, NULL, TRUE, CREATE_SUSPENDED,
                                  NULL, NULL, &startup, &process);
    free(command);
    if (!created) {
        CloseHandle(job);
        return 125;
    }
    if (!AssignProcessToJobObject(job, process.hProcess) || ResumeThread(process.hThread) == (DWORD)-1) {
        TerminateProcess(process.hProcess, 125);
    }
    for (;;) {
        DWORD waited = WaitForSingleObject(process.hProcess, 10);
        if (waited == WAIT_OBJECT_0) {
            GetExitCodeProcess(process.hProcess, &status);
            break;
        }
        if (waited == WAIT_FAILED || (cancel != NULL && GetFileAttributesW(cancel) != INVALID_FILE_ATTRIBUTES)) {
            TerminateJobObject(job, 125);
            status = 125;
            cancelled = TRUE;
            break;
        }
    }
    /* A checker exiting while a worker survives is failure, even when that
       checker returned zero. Cleanup is not permission to report success. */
    if (!QueryInformationJobObject(job, JobObjectBasicAccountingInformation,
                                   &accounting, sizeof(accounting), NULL)
            || accounting.ActiveProcesses != 0) {
        if (!cancelled) fputs("supervised checker leaked a descendant\n", stderr);
        status = 125;
    }
    TerminateJobObject(job, 125);
    ULONGLONG until = GetTickCount64() + 5000;
    BOOL cleaned = FALSE;
    do {
        if (!QueryInformationJobObject(job, JobObjectBasicAccountingInformation,
                                       &accounting, sizeof(accounting), NULL)) break;
        if (accounting.ActiveProcesses == 0 && WaitForSingleObject(process.hProcess, 0) == WAIT_OBJECT_0) {
            cleaned = TRUE;
            break;
        }
        Sleep(1);
    } while (GetTickCount64() < until);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    CloseHandle(job);
    if (cleaned && audit != NULL) {
        HANDLE output = CreateFileW(audit, GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
            CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
        DWORD written = 0;
        if (output == INVALID_HANDLE_VALUE) return 125;
        BOOL saved = WriteFile(output, "clean\n", 6, &written, NULL);
        CloseHandle(output);
        if (!saved || written != 6) return 125;
    }
    return cleaned ? (int)status : 125;
}
#else
#include <unistd.h>
int main(int argc, char **argv) {
    if (argc < 2) return 125;
    execvp(argv[1], argv + 1);
    return 125;
}
#endif
