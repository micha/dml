/* Compile the actual Windows branch against deterministic API observations. */
#ifndef _WIN32
#define _WIN32 1
#endif
#define DML_TEST_WINDOWS_STUB 1
#define main process_tree_main
#ifndef DML_PROCESS_TREE_SOURCE
#define DML_PROCESS_TREE_SOURCE "process_tree_launcher.c"
#endif
#include DML_PROCESS_TREE_SOURCE
#undef main
#include <assert.h>
#include <string.h>

#define JOB ((HANDLE)(uintptr_t)1)
#define ROOT ((HANDLE)(uintptr_t)100)
#define THREAD ((HANDLE)(uintptr_t)101)
#define MEMBER ((HANDLE)(uintptr_t)1200)
#define OUTPUT ((HANDLE)(uintptr_t)300)
static struct {
    BOOL root_open, root_exited, root_waited, member, member_alive, reuse;
    BOOL access_denied, disappeared, short_list, query_failed, accounting_failed, cancel, stuck, assign_failed;
    DWORD root_status, last_error;
    ULONGLONG ticks;
    unsigned drains, root_closes;
    char audit[512];
} state;

static void reset(DWORD status) {
    memset(&state, 0, sizeof(state));
    state.root_status = status;
    state.root_exited = TRUE;
}
static const wchar_t *GetCommandLineW(void) { return L"launcher fixture"; }
static wchar_t *stub_wcsdup(const wchar_t *text) {
    size_t bytes = (wcslen(text) + 1) * sizeof(wchar_t);
    wchar_t *copy = malloc(bytes);
    if (copy != NULL) memcpy(copy, text, bytes);
    return copy;
}
static const wchar_t *stub_wgetenv(const wchar_t *name) {
    if (wcscmp(name, L"DML_TEST_TREE_AUDIT_FILE") == 0) return L"audit";
    return state.cancel ? L"cancel" : NULL;
}
static HANDLE CreateJobObjectW(void *security, const wchar_t *name) { (void)security; (void)name; return JOB; }
static BOOL SetInformationJobObject(HANDLE job, int kind, void *data, DWORD size) {
    assert(job == JOB && kind == JobObjectExtendedLimitInformation);
    assert(size == sizeof(JOBOBJECT_EXTENDED_LIMIT_INFORMATION));
    assert(((JOBOBJECT_EXTENDED_LIMIT_INFORMATION *)data)->BasicLimitInformation.LimitFlags == JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE);
    return TRUE;
}
static HANDLE GetStdHandle(DWORD which) { (void)which; return OUTPUT; }
static BOOL CreateProcessW(const wchar_t *app, wchar_t *command, void *a, void *b, BOOL inherit, DWORD flags,
                          void *environment, const wchar_t *cwd, STARTUPINFOW *startup, PROCESS_INFORMATION *process) {
    (void)app; (void)a; (void)b; (void)environment; (void)cwd; (void)startup;
    assert(wcscmp(command, L"fixture") == 0 && inherit && flags == CREATE_SUSPENDED);
    process->hProcess = ROOT; process->hThread = THREAD; process->dwProcessId = 100;
    state.root_open = TRUE;
    return TRUE;
}
static BOOL AssignProcessToJobObject(HANDLE job, HANDLE root) { assert(job == JOB && root == ROOT); return !state.assign_failed; }
static DWORD ResumeThread(HANDLE thread) { assert(thread == THREAD); return 1; }
static BOOL TerminateProcess(HANDLE root, DWORD code) { assert(root == ROOT); state.root_exited = TRUE; state.root_status = code; return TRUE; }
static DWORD WaitForSingleObject(HANDLE process, DWORD timeout) {
    (void)timeout;
    if (process == ROOT) {
        if (state.root_exited) { state.root_waited = TRUE; return WAIT_OBJECT_0; }
        return WAIT_TIMEOUT;
    }
    assert(process == MEMBER);
    return state.member_alive ? WAIT_TIMEOUT : WAIT_OBJECT_0;
}
static BOOL GetExitCodeProcess(HANDLE root, DWORD *status) { assert(root == ROOT && state.root_waited); *status = state.root_status; return TRUE; }
static DWORD GetFileAttributesW(const wchar_t *path) { (void)path; return state.cancel ? 0 : INVALID_FILE_ATTRIBUTES; }
static BOOL QueryInformationJobObject(HANDLE job, int kind, void *data, DWORD bytes, DWORD *returned) {
    (void)bytes; (void)returned; assert(job == JOB);
    if (kind == JobObjectBasicProcessIdList) {
        if (state.query_failed) { state.last_error = ERROR_ACCESS_DENIED; return FALSE; }
        JOBOBJECT_BASIC_PROCESS_ID_LIST *ids = data;
        ids->NumberOfProcessIdsInList = state.member ? 2 : 1;
        ids->NumberOfAssignedProcesses = ids->NumberOfProcessIdsInList + state.short_list;
        ids->ProcessIdList[0] = 100;
        if (state.member) ids->ProcessIdList[1] = 200;
        return TRUE;
    }
    assert(kind == JobObjectBasicAccountingInformation);
    if (state.accounting_failed && state.root_open) { state.last_error = ERROR_ACCESS_DENIED; return FALSE; }
    /* Deliberate counterexample: the signaled root remains accounted until
       its retained HANDLE closes. This is not a live descendant. */
    ((JOBOBJECT_BASIC_ACCOUNTING_INFORMATION *)data)->ActiveProcesses =
        state.root_open + (state.member_alive && !state.reuse) + state.stuck;
    if (!state.root_open) state.drains++;
    return TRUE;
}
static HANDLE OpenProcess(DWORD access, BOOL inherit, DWORD pid) {
    assert(access == (SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION) && !inherit && pid == 200);
    if (state.access_denied || state.disappeared) {
        state.last_error = state.access_denied ? ERROR_ACCESS_DENIED : ERROR_INVALID_PARAMETER;
        return NULL;
    }
    return MEMBER;
}
static BOOL IsProcessInJob(HANDLE process, HANDLE job, BOOL *belongs) { assert(process == MEMBER && job == JOB); *belongs = !state.reuse; return TRUE; }
static BOOL TerminateJobObject(HANDLE job, DWORD code) {
    assert(job == JOB);
    if (!state.root_exited) state.root_status = code;
    state.root_exited = TRUE;
    if (!state.reuse) state.member_alive = FALSE;
    return TRUE;
}
static BOOL CloseHandle(HANDLE handle) {
    if (handle == ROOT) { assert(state.root_waited && state.root_open); state.root_open = FALSE; state.root_closes++; }
    return TRUE;
}
static DWORD GetLastError(void) { return state.last_error; }
static ULONGLONG GetTickCount64(void) { return state.ticks++; }
static void Sleep(DWORD milliseconds) { state.ticks += milliseconds; }
static HANDLE CreateFileW(const wchar_t *name, DWORD access, DWORD sharing, void *security, DWORD disposition, DWORD attributes, HANDLE template) {
    (void)sharing; (void)security; (void)attributes; (void)template;
    assert(wcscmp(name, L"audit") == 0 && access == GENERIC_WRITE && disposition == CREATE_NEW);
    return OUTPUT;
}
static BOOL WriteFile(HANDLE file, const void *data, DWORD bytes, DWORD *written, void *overlapped) {
    (void)overlapped; assert(file == OUTPUT && bytes < sizeof(state.audit));
    memcpy(state.audit, data, bytes); state.audit[bytes] = 0; *written = bytes; return TRUE;
}
static void expect(int result) {
    int actual = process_tree_main();
    assert(actual == result);
    assert(state.root_closes == 1 && !state.root_open && state.root_waited && state.drains > 0);
    assert(strstr(state.audit, "\"root_reaped\":true") != NULL);
}
int main(void) {
    for (DWORD code = 0; code <= 7; code += code == 0 ? 1 : 6) {
        reset(code); expect((int)code);
        assert(strstr(state.audit, "\"active_before\":1") && strstr(state.audit, "\"active_after\":0"));
        if (code == 7) break;
    }
    reset(7); state.member = TRUE; expect(7); /* Already-signaled member. */
    reset(7); state.member = state.reuse = state.member_alive = TRUE; expect(7); /* Reused PID, not this job. */
    assert(state.member_alive); /* Never terminate the unrelated reused PID. */
    reset(7); state.member = state.disappeared = TRUE; expect(7); /* Died since snapshot. */
    reset(0); state.member = state.member_alive = TRUE; expect(125); /* True orphan stays failure. */
    assert(strstr(state.audit, "\"live_descendants\":1"));
    reset(0); state.member = state.access_denied = TRUE; expect(125);
    reset(0); state.short_list = TRUE; expect(125);
    reset(0); state.query_failed = TRUE; expect(125);
    reset(0); state.accounting_failed = state.member = state.disappeared = TRUE; expect(125);
    assert(strstr(state.audit, "\"query_error\":5")); /* Earlier errors stay sticky. */
    reset(0); state.cancel = TRUE; state.root_exited = FALSE; expect(125);
    assert(strstr(state.audit, "\"cancelled\":true"));
    reset(0); state.assign_failed = TRUE; expect(125);
    reset(0); state.stuck = TRUE; expect(125);
    assert(state.ticks >= 5000 && state.ticks < 5100 && strstr(state.audit, "\"clean\":false"));
    puts("Windows native-branch controls: 14 accounting/reference/membership/cleanup cases passed");
    return 0;
}
