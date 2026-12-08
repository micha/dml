/* Deterministic Win32 API stub for the actual test-only launcher branch.
   Not an OS emulator or installed header; real Windows coverage is separate. */
#ifndef DML_PROCESS_TREE_WINDOWS_STUB_H
#define DML_PROCESS_TREE_WINDOWS_STUB_H
#include <stdint.h>
#include <wchar.h>
typedef uint32_t DWORD;
typedef uint64_t ULONGLONG;
typedef uintptr_t ULONG_PTR;
typedef void *HANDLE;
typedef int BOOL;
#define TRUE 1
#define FALSE 0
#define WAIT_OBJECT_0 0
#define WAIT_TIMEOUT 258
#define WAIT_FAILED ((DWORD)-1)
#define INVALID_FILE_ATTRIBUTES ((DWORD)-1)
#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)
#define ERROR_ACCESS_DENIED 5
#define ERROR_NOT_ENOUGH_MEMORY 8
#define ERROR_GEN_FAILURE 31
#define ERROR_INVALID_PARAMETER 87
#define ERROR_MORE_DATA 234
#define SYNCHRONIZE 0x100000
#define PROCESS_QUERY_LIMITED_INFORMATION 0x1000
#define JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE 0x2000
#define STARTF_USESTDHANDLES 0x100
#define CREATE_SUSPENDED 4
#define STD_INPUT_HANDLE ((DWORD)-10)
#define STD_OUTPUT_HANDLE ((DWORD)-11)
#define STD_ERROR_HANDLE ((DWORD)-12)
#define GENERIC_WRITE 0x40000000
#define FILE_SHARE_READ 1
#define FILE_SHARE_WRITE 2
#define FILE_SHARE_DELETE 4
#define CREATE_NEW 1
#define FILE_ATTRIBUTE_NORMAL 0x80
#define JobObjectExtendedLimitInformation 9
#define JobObjectBasicAccountingInformation 1
#define JobObjectBasicProcessIdList 3
typedef struct { struct { DWORD LimitFlags; } BasicLimitInformation; } JOBOBJECT_EXTENDED_LIMIT_INFORMATION;
typedef struct { DWORD ActiveProcesses; } JOBOBJECT_BASIC_ACCOUNTING_INFORMATION;
typedef struct { DWORD NumberOfAssignedProcesses, NumberOfProcessIdsInList; ULONG_PTR ProcessIdList[1]; } JOBOBJECT_BASIC_PROCESS_ID_LIST;
typedef struct { DWORD cb, dwFlags; HANDLE hStdInput, hStdOutput, hStdError; } STARTUPINFOW;
typedef struct { HANDLE hProcess, hThread; DWORD dwProcessId, dwThreadId; } PROCESS_INFORMATION;
static const wchar_t *GetCommandLineW(void);
static wchar_t *stub_wcsdup(const wchar_t *);
static const wchar_t *stub_wgetenv(const wchar_t *);
#define _wcsdup stub_wcsdup
#define _wgetenv stub_wgetenv
static HANDLE CreateJobObjectW(void *, const wchar_t *);
static BOOL SetInformationJobObject(HANDLE, int, void *, DWORD);
static HANDLE GetStdHandle(DWORD);
static BOOL CreateProcessW(const wchar_t *, wchar_t *, void *, void *, BOOL, DWORD, void *, const wchar_t *, STARTUPINFOW *, PROCESS_INFORMATION *);
static BOOL AssignProcessToJobObject(HANDLE, HANDLE);
static DWORD ResumeThread(HANDLE);
static BOOL TerminateProcess(HANDLE, DWORD);
static DWORD WaitForSingleObject(HANDLE, DWORD);
static BOOL GetExitCodeProcess(HANDLE, DWORD *);
static DWORD GetFileAttributesW(const wchar_t *);
static BOOL QueryInformationJobObject(HANDLE, int, void *, DWORD, DWORD *);
static HANDLE OpenProcess(DWORD, BOOL, DWORD);
static BOOL IsProcessInJob(HANDLE, HANDLE, BOOL *);
static BOOL TerminateJobObject(HANDLE, DWORD);
static BOOL CloseHandle(HANDLE);
static DWORD GetLastError(void);
static ULONGLONG GetTickCount64(void);
static void Sleep(DWORD);
static HANDLE CreateFileW(const wchar_t *, DWORD, DWORD, void *, DWORD, DWORD, HANDLE);
static BOOL WriteFile(HANDLE, const void *, DWORD, DWORD *, void *);
#endif
