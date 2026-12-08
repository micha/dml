/* Test-only generic subtree boundary for Python watchdogs, never installed. */
#ifdef _WIN32
#include <wchar.h>
#include <stdio.h>
#include <stdlib.h>
#ifdef DML_TEST_WINDOWS_STUB
#include "process_tree_windows_stub.h"
#else
#include <windows.h>
#endif

static BOOL live_descendants(HANDLE job, DWORD root_pid, DWORD *live, DWORD *error) {
    const DWORD capacity = 1024;
    DWORD bytes = (DWORD)(sizeof(JOBOBJECT_BASIC_PROCESS_ID_LIST) +
                          (capacity - 1) * sizeof(ULONG_PTR));
    JOBOBJECT_BASIC_PROCESS_ID_LIST *ids = calloc(1, bytes);
    BOOL valid = FALSE;
    *live = 0;
    if (ids == NULL) {
        *error = ERROR_NOT_ENOUGH_MEMORY;
        return FALSE;
    }
    if (!QueryInformationJobObject(job, JobObjectBasicProcessIdList, ids, bytes, NULL)) {
        *error = GetLastError();
        goto done;
    }
    if (ids->NumberOfAssignedProcesses > ids->NumberOfProcessIdsInList ||
            ids->NumberOfProcessIdsInList > capacity) {
        *error = ERROR_MORE_DATA;
        goto done;
    }
    for (DWORD index = 0; index < ids->NumberOfProcessIdsInList; index++) {
        DWORD pid = (DWORD)ids->ProcessIdList[index];
        if ((ULONG_PTR)pid != ids->ProcessIdList[index]) {
            *error = ERROR_INVALID_PARAMETER;
            goto done;
        }
        if (pid == root_pid) continue; /* Retained root HANDLE is already signaled. */
        HANDLE member = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (member == NULL) {
            *error = GetLastError();
            if (*error == ERROR_INVALID_PARAMETER) { /* Exited since the snapshot. */
                *error = 0;
                continue;
            }
            goto done;
        }
        BOOL belongs = FALSE;
        if (!IsProcessInJob(member, job, &belongs)) {
            *error = GetLastError();
            CloseHandle(member);
            goto done;
        }
        DWORD waited = belongs ? WaitForSingleObject(member, 0) : WAIT_OBJECT_0;
        CloseHandle(member);
        if (waited == WAIT_TIMEOUT) (*live)++;
        else if (waited != WAIT_OBJECT_0) {
            *error = ERROR_GEN_FAILURE;
            goto done;
        }
    }
    valid = TRUE;
done:
    free(ids);
    return valid;
}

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
    DWORD status = 125, root_exit = 125, query_error = 0, live = 0;
    DWORD active_before = 0, active_after = 0;
    BOOL cancelled = FALSE, root_reaped = FALSE;
    if (command == NULL || job == NULL) {
        free(command);
        if (job != NULL) CloseHandle(job);
        return 125;
    }
    /* Non-inheritable: killing this launcher closes the final job HANDLE. */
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
            root_reaped = TRUE;
            if (!GetExitCodeProcess(process.hProcess, &root_exit)) query_error = GetLastError();
            status = root_exit;
            break;
        }
        if (waited == WAIT_FAILED || (cancel != NULL && GetFileAttributesW(cancel) != INVALID_FILE_ATTRIBUTES)) {
            status = 125;
            cancelled = TRUE;
            break;
        }
    }
    if (!QueryInformationJobObject(job, JobObjectBasicAccountingInformation,
                                   &accounting, sizeof(accounting), NULL)) query_error = GetLastError();
    active_before = accounting.ActiveProcesses;
    /* Accounting may retain terminated/signaled members until references are
       released. Only a genuinely LIVE member at normal root exit is an orphan;
       a grace wait must not hide one. Unknown membership/access still fails. */
    DWORD membership_error = 0;
    if (!cancelled && (!live_descendants(job, process.dwProcessId, &live, &membership_error) || live != 0)) {
        fputs("supervised checker leaked a descendant or membership could not be verified\n", stderr);
        status = 125;
    }
    if (membership_error != 0) query_error = membership_error;
    if (query_error != 0) status = 125;
    ULONGLONG until = GetTickCount64() + 5000;
    BOOL terminated = TerminateJobObject(job, 125);
    if (!terminated) query_error = GetLastError();
    /* Reap and RELEASE retained root references BEFORE requiring empty job
       accounting. Holding those references while waiting can deadlock teardown. */
    ULONGLONG now = GetTickCount64();
    DWORD remaining = now < until ? (DWORD)(until - now) : 0;
    if (WaitForSingleObject(process.hProcess, remaining) == WAIT_OBJECT_0) {
        root_reaped = TRUE;
        if (!GetExitCodeProcess(process.hProcess, &root_exit)) query_error = GetLastError();
    } else root_reaped = FALSE;
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    BOOL cleaned = FALSE;
    do {
        if (!QueryInformationJobObject(job, JobObjectBasicAccountingInformation,
                                       &accounting, sizeof(accounting), NULL)) {
            query_error = GetLastError();
            break;
        }
        active_after = accounting.ActiveProcesses;
        if (active_after == 0 && root_reaped && terminated) {
            cleaned = TRUE;
            break;
        }
        Sleep(1);
    } while (GetTickCount64() < until);
    CloseHandle(job);
    if (audit != NULL) {
        char report[512];
        int count = snprintf(report, sizeof(report),
            "{\"clean\":%s,\"root_reaped\":%s,\"active_before\":%lu,\"active_after\":%lu,"
            "\"live_descendants\":%lu,\"root_exit\":%lu,\"cancelled\":%s,\"query_error\":%lu}\n",
            cleaned ? "true" : "false", root_reaped ? "true" : "false",
            (unsigned long)active_before, (unsigned long)active_after, (unsigned long)live,
            (unsigned long)root_exit, cancelled ? "true" : "false", (unsigned long)query_error);
        if (count < 0 || (size_t)count >= sizeof(report)) return 125;
        HANDLE output = CreateFileW(audit, GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
            CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
        DWORD written = 0;
        if (output == INVALID_HANDLE_VALUE) return 125;
        BOOL saved = WriteFile(output, report, (DWORD)count, &written, NULL);
        CloseHandle(output);
        if (!saved || written != (DWORD)count) return 125;
    }
    return cleaned && query_error == 0 ? (int)status : 125;
}
#else
#include <unistd.h>
int main(int argc, char **argv) {
    if (argc < 2) return 125;
    execvp(argv[1], argv + 1);
    return 125;
}
#endif
