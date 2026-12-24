/*
** Copyright (C) 2001-2026 Zabbix SIA
**
** This program is free software: you can redistribute it and/or modify it under the terms of
** the GNU Affero General Public License as published by the Free Software Foundation, version 3.
**
** This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY;
** without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
** See the GNU Affero General Public License for more details.
**
** You should have received a copy of the GNU Affero General Public License along with this program.
** If not, see <https://www.gnu.org/licenses/>.
**/

/* Diagnostics of the Windows proxy; see include/zbxwindiag.h for what they are for. Three parts: */
/*   - a registry of thread names, filled as threads start, read by the reports below and mirrored to Windows */
/*     so that a debugger and the outside report show the same names; */
/*   - what the proxy does about itself when it crashes, aborts or cannot stop: one line in the log naming the */
/*     thread, and a minidump; */
/*   - what a second invocation of the binary does to a running proxy: a report of every thread with its stack, */
/*     or a minidump on request. */
/* A minidump is always written by another process. Writing it from inside suspends every other thread first, and */
/* one of them may hold the heap lock the writer then needs: the crashed proxy would hang instead of exiting, and */
/* a service that hangs is never restarted. The same binary, started with --crash-dump, does it from the outside. */

#include "zbxwindiag.h"

#include "zbxnix.h"
#include "zbxwin32.h"
#include "zbxwinservice.h"
#include "zbxthreads.h"
#include "zbxlog.h"
#include "zbxstr.h"

#include <DbgHelp.h>
#include <tlhelp32.h>
#include <sddl.h>
#include <signal.h>

#pragma comment(lib, "DbgHelp.lib")

#define DIAG_THREADS_MAX	1024
#define DIAG_NAME_LEN		64
#define DIAG_FRAMES_MAX		64
#define DIAG_HELPER_OPTION	"--crash-dump"
#define DIAG_HELPER_TIMEOUT	60000	/* ms the proxy waits for the process writing its minidump */

/* exit codes of the --crash-dump invocation, which has nowhere else to say what went wrong */
#define DIAG_HELPER_OK		0
#define DIAG_HELPER_USAGE	2
#define DIAG_HELPER_NO_PROCESS	3
#define DIAG_HELPER_NO_FILE	4
#define DIAG_HELPER_NO_DUMP	5

/* enough to read every stack, the globals, the handles and what the stacks point at, without the whole heap: */
/* a few megabytes for a proxy whose configuration cache alone can be gigabytes */
#define DIAG_DUMP_TYPE		(MINIDUMP_TYPE)(MiniDumpWithDataSegs | MiniDumpWithHandleData |			\
				MiniDumpWithUnloadedModules | MiniDumpWithIndirectlyReferencedMemory |		\
				MiniDumpWithProcessThreadData | MiniDumpWithThreadInfo)

typedef struct
{
	volatile LONG	tid;	/* 0 marks a free slot; written last, so that a reader never sees half a name */
	volatile LONG	ended;	/* the thread has exited; the name is kept for whoever reports the exit */
	char		name[DIAG_NAME_LEN];
}
diag_thread_t;

typedef HRESULT (WINAPI *diag_set_description_f)(HANDLE thread, PCWSTR description);
typedef HRESULT (WINAPI *diag_get_description_f)(HANDLE thread, PWSTR *description);

static diag_thread_t	diag_threads[DIAG_THREADS_MAX];
static CRITICAL_SECTION	diag_lock;
static volatile LONG	diag_lock_ready;
static DWORD		diag_fls = FLS_OUT_OF_INDEXES;

static char		diag_exe[MAX_PATH];		/* this binary, to start it again as the dump writer */
static char		diag_dump_dir[MAX_PATH];
static volatile LONG	diag_dump_seq;

/******************************************************************************
 *                                                                            *
 * Purpose: finds a function Windows gained after the version the proxy is    *
 *          built for, so that it is used where it exists and done without    *
 *          where it does not                                                 *
 *                                                                            *
 ******************************************************************************/
static FARPROC	diag_kernel_proc(const char *name)
{
	HMODULE	module;
	FARPROC	proc = NULL;

	if (NULL != (module = GetModuleHandleA("kernel32.dll")))
		proc = GetProcAddress(module, name);

	if (NULL == proc && NULL != (module = GetModuleHandleA("KernelBase.dll")))
		proc = GetProcAddress(module, name);

	return proc;
}

/* runs in a thread that is exiting, whichever way it exits; it must not log or lock */
static VOID WINAPI	diag_thread_ended(PVOID data)
{
	if (NULL != data)
		InterlockedExchange(&((diag_thread_t *)data)->ended, 1);
}

static void	diag_lock_acquire(void)
{
	/* the first caller wins the initialisation, the others wait for it */
	if (0 == InterlockedCompareExchange(&diag_lock_ready, 1, 0))
	{
		InitializeCriticalSection(&diag_lock);
		diag_fls = FlsAlloc(diag_thread_ended);
		InterlockedExchange(&diag_lock_ready, 2);
	}
	else
	{
		while (2 != InterlockedCompareExchange(&diag_lock_ready, 2, 2))
			SwitchToThread();
	}

	EnterCriticalSection(&diag_lock);
}

/******************************************************************************
 *                                                                            *
 * Purpose: names the calling thread                                          *
 *                                                                            *
 * Comments: A thread may be named twice, the second name replacing the       *
 *           first: a supervisor unit starts as an anonymous worker and       *
 *           learns what it is afterwards. Windows hands the identifier of    *
 *           an ended thread to a later one, so an ended entry with the same  *
 *           identifier is dropped rather than left to answer for it.         *
 *                                                                            *
 ******************************************************************************/
void	zbx_win_diag_thread_begin(const char *name)
{
	LONG			tid = (LONG)GetCurrentThreadId();
	diag_thread_t		*slot = NULL, *spare = NULL, *ended = NULL;
	diag_set_description_f	set_description;
	int			i;

	diag_lock_acquire();

	for (i = 0; i < DIAG_THREADS_MAX; i++)
	{
		diag_thread_t	*t = &diag_threads[i];

		if (tid == t->tid)
		{
			if (0 == t->ended)
			{
				slot = t;
				break;
			}

			InterlockedExchange(&t->tid, 0);
		}

		if (0 == t->tid)
		{
			if (NULL == spare)
				spare = t;
		}
		else if (0 != t->ended && NULL == ended)
			ended = t;
	}

	if (NULL == slot)
		slot = (NULL != spare ? spare : ended);

	/* with every slot taken by a running thread the name is still given to Windows below */
	if (NULL != slot)
	{
		InterlockedExchange(&slot->tid, 0);
		zbx_strlcpy(slot->name, name, sizeof(slot->name));
		InterlockedExchange(&slot->ended, 0);
		InterlockedExchange(&slot->tid, tid);

		if (FLS_OUT_OF_INDEXES != diag_fls)
			FlsSetValue(diag_fls, slot);
	}

	LeaveCriticalSection(&diag_lock);

	/* Windows 10 1607 and later: the name shows in debuggers, in minidumps and in the outside report */
	if (NULL != (set_description = (diag_set_description_f)diag_kernel_proc("SetThreadDescription")))
	{
		wchar_t	wname[DIAG_NAME_LEN];

		if (0 != MultiByteToWideChar(CP_UTF8, 0, name, -1, wname, DIAG_NAME_LEN))
			set_description(GetCurrentThread(), wname);
	}

	zabbix_log(LOG_LEVEL_DEBUG, "thread %ld is \"%s\"", (long)tid, name);
}

/* reads without the lock: it is called from the crash path, where the lock may never be released */
const char	*zbx_win_diag_thread_name(unsigned long thread_id, char *name, size_t name_size)
{
	const diag_thread_t	*found = NULL;
	int			i;

	for (i = 0; i < DIAG_THREADS_MAX; i++)
	{
		const diag_thread_t	*t = &diag_threads[i];

		if ((LONG)thread_id != t->tid)
			continue;

		found = t;

		if (0 == t->ended)
			break;
	}

	zbx_strlcpy(name, NULL != found ? found->name : "unnamed", name_size);

	return name;
}

static const char	*diag_self_name(char *name, size_t name_size)
{
	return zbx_win_diag_thread_name(GetCurrentThreadId(), name, name_size);
}

/* a worker as the log shows it: the identifier its lines start with, then its name */
static const char	*diag_handle_name(ZBX_THREAD_HANDLE thread, char *name, size_t name_size)
{
	char	registered[DIAG_NAME_LEN];
	DWORD	tid = GetThreadId(thread);

	zbx_snprintf(name, name_size, "%lu [%s]", (unsigned long)tid,
			zbx_win_diag_thread_name(tid, registered, sizeof(registered)));

	return name;
}

/******************************************************************************
 *                                                                            *
 * Purpose: decides where minidumps go                                        *
 *                                                                            *
 * Comments: Beside the log file, which is where an operator looks first and  *
 *           a directory the service account is known to write to. Without a *
 *           log file, the proxy's data directory.                            *
 *                                                                            *
 ******************************************************************************/
static void	diag_dump_dir_set(const char *log_file)
{
	const char	*sep = NULL, *p, *programdata;

	if (NULL != log_file)
	{
		for (p = log_file; '\0' != *p; p++)
		{
			if ('\\' == *p || '/' == *p)
				sep = p;
		}
	}

	if (NULL != sep && sep != log_file && (size_t)(sep - log_file) < sizeof(diag_dump_dir))
	{
		memcpy(diag_dump_dir, log_file, (size_t)(sep - log_file));
		diag_dump_dir[sep - log_file] = '\0';
	}
	else if (NULL != (programdata = getenv("ProgramData")))
		zbx_snprintf(diag_dump_dir, sizeof(diag_dump_dir), "%s\\Zabbix Proxy", programdata);
	else
		zbx_strlcpy(diag_dump_dir, "C:\\ProgramData\\Zabbix Proxy", sizeof(diag_dump_dir));
}

static void	diag_dump_path(const char *reason, DWORD pid, char *path, size_t path_size)
{
	SYSTEMTIME	now;

	if ('\0' == *diag_dump_dir)
		diag_dump_dir_set(NULL);

	GetLocalTime(&now);

	/* the sequence number keeps two dumps of the same second apart */
	zbx_snprintf(path, path_size, "%s\\zabbix_proxy_%04d%02d%02d-%02d%02d%02d-%ld_%lu_%s.dmp", diag_dump_dir,
			(int)now.wYear, (int)now.wMonth, (int)now.wDay, (int)now.wHour, (int)now.wMinute,
			(int)now.wSecond, (long)InterlockedIncrement(&diag_dump_seq), (unsigned long)pid, reason);
}

static int	diag_name_compare(const void *a, const void *b)
{
	return strcmp((const char *)a, (const char *)b);
}

/******************************************************************************
 *                                                                            *
 * Purpose: keeps the newest minidumps of a directory and removes the rest    *
 *                                                                            *
 * Comments: A proxy that crashes at every start, restarted by the service    *
 *           manager, would otherwise fill the disk it shares with its        *
 *           buffer. The names start with the time, so their order is the     *
 *           order they were written in.                                      *
 *                                                                            *
 ******************************************************************************/
static void	diag_dumps_prune(const char *dir, int keep)
{
#define DIAG_PRUNE_MAX	256
	char			pattern[MAX_PATH], path[MAX_PATH], (*names)[MAX_PATH];
	WIN32_FIND_DATAA	found;
	HANDLE			find;
	int			num = 0, i;

	zbx_snprintf(pattern, sizeof(pattern), "%s\\zabbix_proxy_*.dmp", dir);

	if (INVALID_HANDLE_VALUE == (find = FindFirstFileA(pattern, &found)))
		return;

	names = (char (*)[MAX_PATH])zbx_malloc(NULL, DIAG_PRUNE_MAX * MAX_PATH);

	do
	{
		zbx_strlcpy(names[num++], found.cFileName, MAX_PATH);
	}
	while (num < DIAG_PRUNE_MAX && 0 != FindNextFileA(find, &found));

	FindClose(find);

	qsort(names, (size_t)num, MAX_PATH, diag_name_compare);

	for (i = 0; i < num - keep; i++)
	{
		zbx_snprintf(path, sizeof(path), "%s\\%s", dir, names[i]);
		DeleteFileA(path);
	}

	zbx_free(names);
#undef DIAG_PRUNE_MAX
}

/******************************************************************************
 *                                                                            *
 * Purpose: writes a minidump of another process                              *
 *                                                                            *
 * Parameters: process - [IN] the process, opened for reading                 *
 *             pid     - [IN] its identifier                                  *
 *             tid     - [IN] the thread that faulted, 0 if none did          *
 *             ep      - [IN] address, in that process, of its exception      *
 *                            pointers; 0 if there is no exception            *
 *             path    - [IN] the file to write                               *
 *                                                                            *
 * Return value: one of the DIAG_HELPER_* codes                               *
 *                                                                            *
 * Comments: A minidump holds memory of the proxy, which can include a        *
 *           pre-shared key or an SNMP community, so the file is readable by  *
 *           the system, the administrators and whoever wrote it, whatever    *
 *           the directory would have let through.                            *
 *                                                                            *
 ******************************************************************************/
static int	diag_remote_dump(HANDLE process, DWORD pid, DWORD tid, unsigned __int64 ep, const char *path)
{
	MINIDUMP_EXCEPTION_INFORMATION	exception;
	SECURITY_ATTRIBUTES		sa, *psa = NULL;
	PSECURITY_DESCRIPTOR		sd = NULL;
	HANDLE				file;
	BOOL				written;
	DWORD				error;

	if (0 != ConvertStringSecurityDescriptorToSecurityDescriptorA("D:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FA;;;OW)",
			SDDL_REVISION_1, &sd, NULL))
	{
		sa.nLength = sizeof(sa);
		sa.lpSecurityDescriptor = sd;
		sa.bInheritHandle = FALSE;
		psa = &sa;
	}

	file = CreateFileA(path, GENERIC_WRITE, 0, psa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	error = GetLastError();

	if (NULL != sd)
		LocalFree(sd);

	if (INVALID_HANDLE_VALUE == file)
	{
		SetLastError(error);
		return DIAG_HELPER_NO_FILE;
	}

	exception.ThreadId = tid;
	exception.ExceptionPointers = (PEXCEPTION_POINTERS)(uintptr_t)ep;
	exception.ClientPointers = TRUE;	/* the address above is the other process's, not ours */

	written = MiniDumpWriteDump(process, pid, file, DIAG_DUMP_TYPE, 0 != ep ? &exception : NULL, NULL, NULL);
	error = GetLastError();

	CloseHandle(file);

	if (FALSE == written)
	{
		DeleteFileA(path);
		SetLastError(error);
		return DIAG_HELPER_NO_DUMP;
	}

	return DIAG_HELPER_OK;
}

static void	diag_path_dir(const char *path, char *dir, size_t dir_size)
{
	char	*sep;

	zbx_strlcpy(dir, path, dir_size);

	if (NULL != (sep = strrchr(dir, '\\')))
		*sep = '\0';
}

/******************************************************************************
 *                                                                            *
 * Purpose: the --crash-dump invocation: writes the minidump of the proxy     *
 *          that started it                                                   *
 *                                                                            *
 * Comments: zabbix_proxy.exe --crash-dump <pid> <tid> <exception> <file>     *
 *           Not an operator's option; `-R minidump` is.                      *
 *                                                                            *
 ******************************************************************************/
static int	diag_helper_main(int argc, char **argv)
{
	HANDLE	process;
	DWORD	pid, tid;
	char	dir[MAX_PATH];
	int	ret;

	if (6 != argc)
		return DIAG_HELPER_USAGE;

	pid = strtoul(argv[2], NULL, 10);
	tid = strtoul(argv[3], NULL, 10);

	if (NULL == (process = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ | PROCESS_DUP_HANDLE, FALSE,
			pid)))
	{
		return DIAG_HELPER_NO_PROCESS;
	}

	ret = diag_remote_dump(process, pid, tid, _strtoui64(argv[4], NULL, 16), argv[5]);

	CloseHandle(process);

	diag_path_dir(argv[5], dir, sizeof(dir));
	diag_dumps_prune(dir, ZBX_WIN_DUMPS_KEEP);

	return ret;
}

/******************************************************************************
 *                                                                            *
 * Purpose: has a minidump of this process written                            *
 *                                                                            *
 * Parameters: ep        - [IN] the exception being handled, NULL if none     *
 *             reason    - [IN] one of ZBX_WIN_DUMP_*                         *
 *             path      - [OUT] the file written or, on failure, the reason  *
 *             path_size - [IN]                                               *
 *                                                                            *
 * Return value: SUCCEED or FAIL                                              *
 *                                                                            *
 * Comments: Called from a process that may have corrupted its heap or be     *
 *           holding any lock, so it formats into the caller's buffer and     *
 *           starts a process, and does nothing else.                         *
 *                                                                            *
 ******************************************************************************/
int	zbx_win_diag_dump(struct _EXCEPTION_POINTERS *ep, const char *reason, char *path, size_t path_size)
{
	char			command[3 * MAX_PATH], file[MAX_PATH];
	STARTUPINFOA		si;
	PROCESS_INFORMATION	pi;
	DWORD			code = 0, waited;

	if ('\0' == *diag_exe)
	{
		zbx_strlcpy(path, "the diagnostics were not installed", path_size);
		return FAIL;
	}

	diag_dump_path(reason, GetCurrentProcessId(), file, sizeof(file));

	zbx_snprintf(command, sizeof(command), "\"%s\" " DIAG_HELPER_OPTION " %lu %lu %I64x \"%s\"", diag_exe,
			(unsigned long)GetCurrentProcessId(), (unsigned long)GetCurrentThreadId(),
			(unsigned __int64)(uintptr_t)ep, file);

	memset(&si, 0, sizeof(si));
	si.cb = sizeof(si);

	if (0 == CreateProcessA(diag_exe, command, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi))
	{
		zbx_snprintf(path, path_size, "cannot start \"%s\": system error %lu", diag_exe,
				(unsigned long)GetLastError());
		return FAIL;
	}

	waited = WaitForSingleObject(pi.hProcess, DIAG_HELPER_TIMEOUT);

	if (WAIT_OBJECT_0 != waited)
	{
		TerminateProcess(pi.hProcess, 1);
		zbx_snprintf(path, path_size, "the process writing \"%s\" did not finish in %d seconds", file,
				DIAG_HELPER_TIMEOUT / 1000);
	}
	else if (0 == GetExitCodeProcess(pi.hProcess, &code) || DIAG_HELPER_OK != code)
	{
		zbx_snprintf(path, path_size, "the process writing \"%s\" failed with code %lu (%s)", file,
				(unsigned long)code,
				DIAG_HELPER_NO_PROCESS == code ? "it could not open this process" :
				DIAG_HELPER_NO_FILE == code ? "it could not create the file" :
				DIAG_HELPER_NO_DUMP == code ? "the dump could not be written" : "unexpected");
	}
	else
		zbx_strlcpy(path, file, path_size);

	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);

	return WAIT_OBJECT_0 == waited && DIAG_HELPER_OK == code ? SUCCEED : FAIL;
}

static void	diag_dump_and_log(struct _EXCEPTION_POINTERS *ep, const char *reason)
{
	char	path[3 * MAX_PATH];

	if (SUCCEED == zbx_win_diag_dump(ep, reason, path, sizeof(path)))
		zabbix_log(LOG_LEVEL_CRIT, "minidump written to \"%s\"", path);
	else
		zabbix_log(LOG_LEVEL_CRIT, "no minidump: %s", path);
}

/* called by the exception filter of src/libs/zbxwin32/fatal.c, after its first line and before its backtrace: */
/* the backtrace allocates and may not survive what the process did to itself, the minidump does not depend on it */
static void	diag_crash_hook(struct _EXCEPTION_POINTERS *ep)
{
	char	name[DIAG_NAME_LEN];

	zabbix_log(LOG_LEVEL_CRIT, "the exception is in thread %lu [%s]", (unsigned long)GetCurrentThreadId(),
			zbx_win_diag_thread_name(GetCurrentThreadId(), name, sizeof(name)));

	diag_dump_and_log(ep, ZBX_WIN_DUMP_CRASH);
}

/* A thread started by pthread_create(), by a library or by Windows itself has no __try block around it, and an */
/* exception there used to end the proxy without a word in its log. The search continues afterwards, so Windows */
/* Error Reporting still gets its turn. */
static LPTOP_LEVEL_EXCEPTION_FILTER	diag_previous_filter = NULL;

static LONG WINAPI	diag_unhandled_filter(struct _EXCEPTION_POINTERS *ep)
{
	zbx_win_seh_handler(ep);

	/* a sanitizer build installs a filter of its own before main() runs, and its report is the better one */
	if (NULL != diag_previous_filter)
		return diag_previous_filter(ep);

	return EXCEPTION_CONTINUE_SEARCH;
}

static void	diag_report_abort(const char *what)
{
	char	name[DIAG_NAME_LEN];

	zabbix_log(LOG_LEVEL_CRIT, "%s in thread %lu [%s]. Crashing ...", what, (unsigned long)GetCurrentThreadId(),
			zbx_win_diag_thread_name(GetCurrentThreadId(), name, sizeof(name)));

	diag_dump_and_log(NULL, ZBX_WIN_DUMP_ABORT);
}

/* abort() ends the process without raising an exception a filter could see; returning lets it carry on doing so */
static void	diag_abort_handler(int sig)
{
	ZBX_UNUSED(sig);

	diag_report_abort("abort() called");
}

/* the C runtime ends the process the same way on an argument it cannot accept */
static void	diag_invalid_parameter(const wchar_t *expression, const wchar_t *function, const wchar_t *file,
		unsigned int line, uintptr_t reserved)
{
	ZBX_UNUSED(expression);
	ZBX_UNUSED(function);
	ZBX_UNUSED(file);
	ZBX_UNUSED(line);
	ZBX_UNUSED(reserved);

	diag_report_abort("invalid argument passed to a C runtime function");

	TerminateProcess(GetCurrentProcess(), (UINT)0xC0000417);	/* STATUS_INVALID_CRUNTIME_PARAMETER */
}

/* the stop is taking long but is alive: keep the service manager from concluding otherwise */
static void	diag_stop_tick(void)
{
	zbx_service_report_stop_pending();
}

/******************************************************************************
 *                                                                            *
 * Purpose: ends a proxy whose workers do not stop                            *
 *                                                                            *
 * Comments: The Unix proxy kills the worker processes that outlive the stop  *
 *           timeout and carries on without syncing its cache. A thread       *
 *           cannot be killed without leaving the locks it holds taken, so    *
 *           the process goes instead, after saying which threads kept it    *
 *           and leaving a minidump that shows what they were doing. A stop  *
 *           the operator asked for is reported to the service manager as a  *
 *           stop that failed, so that the recovery actions do not start the *
 *           proxy again behind the operator's back; any other stop is left  *
 *           to look like the crash it is.                                    *
 *                                                                            *
 ******************************************************************************/
static void	diag_stop_stuck(const ZBX_THREAD_HANDLE *threads, int threads_num, int timeout)
{
	char	name[DIAG_NAME_LEN + 16];
	int	i;

	zabbix_log(LOG_LEVEL_CRIT, "worker threads made no progress in %d seconds after the stop request:", timeout);

	for (i = 0; i < threads_num; i++)
	{
		if (ZBX_THREAD_HANDLE_NULL == threads[i])
			continue;

		zabbix_log(LOG_LEVEL_CRIT, "  thread %s is still running",
				diag_handle_name(threads[i], name, sizeof(name)));
	}

	diag_dump_and_log(NULL, ZBX_WIN_DUMP_STOP_TIMEOUT);

	zabbix_log(LOG_LEVEL_CRIT, "exiting; history cache and proxy buffer will not be synced to database");

	if (SUCCEED == ZBX_IS_NORMAL_EXIT())
		zbx_service_report_stop_failed(ERROR_SERVICE_REQUEST_TIMEOUT);

	TerminateProcess(GetCurrentProcess(), EXIT_FAILURE);
}

/******************************************************************************
 *                                                                            *
 * Purpose: the first thing main() does on Windows                            *
 *                                                                            *
 * Return value: FAIL if this is an ordinary invocation; otherwise the        *
 *               process was started to write a minidump, has done so, and    *
 *               *exit_code is what it must exit with                         *
 *                                                                            *
 ******************************************************************************/
int	zbx_win_diag_helper(int argc, char **argv, int *exit_code)
{
	if (2 > argc || 0 != strcmp(argv[1], DIAG_HELPER_OPTION))
		return FAIL;

	*exit_code = diag_helper_main(argc, argv);

	return SUCCEED;
}

void	zbx_win_diag_install(void)
{
	static const zbx_thread_hooks_t	hooks = {zbx_win_diag_thread_begin, diag_handle_name, diag_self_name,
			diag_stop_tick, diag_stop_stuck};

	if (0 == GetModuleFileNameA(NULL, diag_exe, sizeof(diag_exe)) || sizeof(diag_exe) == strlen(diag_exe) + 1)
		*diag_exe = '\0';

	zbx_thread_set_hooks(&hooks);
	zbx_win32_set_crash_hook(diag_crash_hook);

	diag_previous_filter = SetUnhandledExceptionFilter(diag_unhandled_filter);
	signal(SIGABRT, diag_abort_handler);
	_set_invalid_parameter_handler(diag_invalid_parameter);

	zbx_win_diag_thread_begin("main");
}

void	zbx_win_diag_start(const char *log_file)
{
	const OSVERSIONINFOEX	*version = zbx_win_getversion();
	char			pdb[MAX_PATH], *ext;
	int			symbols = 0;

	diag_dump_dir_set(log_file);
	diag_dumps_prune(diag_dump_dir, ZBX_WIN_DUMPS_KEEP);

	zbx_strlcpy(pdb, diag_exe, sizeof(pdb));

	if (NULL != (ext = strrchr(pdb, '.')) && 0 == _stricmp(ext, ".exe"))
	{
		memcpy(ext, ".pdb", 4);
		symbols = (INVALID_FILE_ATTRIBUTES != GetFileAttributesA(pdb));
	}

	zabbix_log(LOG_LEVEL_INFORMATION, "process %lu on Windows %lu.%lu build %lu; minidumps go to \"%s\", the last"
			" %d are kept; symbols %s", (unsigned long)GetCurrentProcessId(),
			NULL != version ? (unsigned long)version->dwMajorVersion : 0,
			NULL != version ? (unsigned long)version->dwMinorVersion : 0,
			NULL != version ? (unsigned long)version->dwBuildNumber : 0,
			diag_dump_dir, ZBX_WIN_DUMPS_KEEP,
			0 != symbols ? "found beside the binary" : "not installed, backtraces will show addresses");
}

/*
 * What follows runs in a second invocation of the binary, looking at a running proxy from the outside. Nothing
 * there depends on the proxy answering, which is the point: it is what an operator reaches for when the proxy
 * no longer does.
 */

static int	diag_option_matches(const char *opts, const char *option)
{
	size_t	len = strlen(option);

	return 0 == strncmp(opts, option, len) && ('\0' == opts[len] || '=' == opts[len]) ? SUCCEED : FAIL;
}

int	zbx_win_diag_is_command(const char *opts)
{
	if (NULL == opts)
		return FAIL;

	if (SUCCEED == diag_option_matches(opts, "thread_report") || SUCCEED == diag_option_matches(opts, "minidump"))
		return SUCCEED;

	return FAIL;
}

/* the process the service manager runs the proxy service in */
static int	diag_service_pid(const char *service_name, DWORD *pid)
{
	SC_HANDLE		manager, service;
	SERVICE_STATUS_PROCESS	status;
	DWORD			needed;
	int			ret = FAIL;

	if (NULL == (manager = OpenSCManagerA(NULL, NULL, SC_MANAGER_CONNECT)))
		return FAIL;

	if (NULL != (service = OpenServiceA(manager, service_name, SERVICE_QUERY_STATUS)))
	{
		if (0 != QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO, (LPBYTE)&status, sizeof(status),
				&needed) && 0 != status.dwProcessId)
		{
			*pid = status.dwProcessId;
			ret = SUCCEED;
		}

		CloseServiceHandle(service);
	}

	CloseServiceHandle(manager);

	return ret;
}

/* reading the memory of a service running as LocalSystem takes this privilege, which an elevated prompt holds */
/* but does not have switched on */
static void	diag_enable_debug_privilege(void)
{
	HANDLE			token;
	TOKEN_PRIVILEGES	privileges;

	if (0 == OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token))
		return;

	privileges.PrivilegeCount = 1;
	privileges.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;

	if (0 != LookupPrivilegeValueA(NULL, "SeDebugPrivilege", &privileges.Privileges[0].Luid))
		AdjustTokenPrivileges(token, FALSE, &privileges, 0, NULL, NULL);

	CloseHandle(token);
}

static double	diag_filetime_seconds(const FILETIME *ft)
{
	ULARGE_INTEGER	value;

	value.LowPart = ft->dwLowDateTime;
	value.HighPart = ft->dwHighDateTime;

	return (double)value.QuadPart / 10000000.0;
}

static void	diag_print_frame(HANDLE process, int num, DWORD64 address, int symbols)
{
	char			buffer[sizeof(SYMBOL_INFO) + MAX_SYM_NAME];
	PSYMBOL_INFO		symbol = (PSYMBOL_INFO)buffer;
	IMAGEHLP_MODULE64	module;
	IMAGEHLP_LINE64		line;
	DWORD64			offset = 0;
	DWORD			column = 0;
	const char		*module_name = "?";

	memset(&module, 0, sizeof(module));
	module.SizeOfStruct = sizeof(module);

	if (0 != symbols && FALSE != SymGetModuleInfo64(process, address, &module))
		module_name = module.ModuleName;

	memset(buffer, 0, sizeof(buffer));
	symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
	symbol->MaxNameLen = MAX_SYM_NAME;

	if (0 == symbols || FALSE == SymFromAddr(process, address, &offset, symbol))
	{
		printf("  #%-2d %s [0x%016I64x]\n", num, module_name, address);
		return;
	}

	memset(&line, 0, sizeof(line));
	line.SizeOfStruct = sizeof(line);

	if (FALSE != SymGetLineFromAddr64(process, address, &column, &line))
	{
		printf("  #%-2d %s!%s+0x%I64x (%s:%lu)\n", num, module_name, symbol->Name, offset, line.FileName,
				(unsigned long)line.LineNumber);
	}
	else
		printf("  #%-2d %s!%s+0x%I64x\n", num, module_name, symbol->Name, offset);
}

/******************************************************************************
 *                                                                            *
 * Purpose: prints one thread of another process: who it is, how much         *
 *          processor it has used, and where it is                            *
 *                                                                            *
 * Comments: The thread is suspended only for as long as reading its stack    *
 *           takes; the names are resolved after it runs again.               *
 *                                                                            *
 ******************************************************************************/
static void	diag_print_thread(HANDLE process, DWORD tid, int symbols)
{
	diag_get_description_f	get_description;
	HANDLE			thread;
	FILETIME		created, exited, kernel, user;
	CONTEXT			context;
	STACKFRAME64		frame;
	DWORD64			frames[DIAG_FRAMES_MAX];
	char			name[DIAG_NAME_LEN] = "";
	int			frames_num = 0, i;

	if (NULL == (thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE,
			tid)))
	{
		printf("\nthread %lu: cannot open: %s\n", (unsigned long)tid,
				zbx_strerror_from_system(GetLastError()));
		return;
	}

	if (NULL != (get_description = (diag_get_description_f)diag_kernel_proc("GetThreadDescription")))
	{
		PWSTR	wname = NULL;

		if (0 <= get_description(thread, &wname) && NULL != wname)
		{
			WideCharToMultiByte(CP_UTF8, 0, wname, -1, name, sizeof(name), NULL, NULL);
			name[sizeof(name) - 1] = '\0';
			LocalFree(wname);
		}
	}

	printf("\nthread %lu [%s]", (unsigned long)tid, '\0' != *name ? name : "unnamed");

	if (0 != GetThreadTimes(thread, &created, &exited, &kernel, &user))
	{
		printf(" cpu user %.3f s, kernel %.3f s", diag_filetime_seconds(&user),
				diag_filetime_seconds(&kernel));
	}

	printf("\n");

	if ((DWORD)-1 == SuspendThread(thread))
	{
		printf("  cannot suspend: %s\n", zbx_strerror_from_system(GetLastError()));
		CloseHandle(thread);
		return;
	}

	memset(&context, 0, sizeof(context));
	context.ContextFlags = CONTEXT_FULL;

	if (0 != GetThreadContext(thread, &context))
	{
		memset(&frame, 0, sizeof(frame));
		frame.AddrPC.Mode = AddrModeFlat;
		frame.AddrFrame.Mode = AddrModeFlat;
		frame.AddrStack.Mode = AddrModeFlat;
		frame.AddrPC.Offset = context.Rip;
		frame.AddrFrame.Offset = context.Rbp;
		frame.AddrStack.Offset = context.Rsp;

		while (frames_num < DIAG_FRAMES_MAX && FALSE != StackWalk64(IMAGE_FILE_MACHINE_AMD64, process,
				thread, &frame, &context, NULL, SymFunctionTableAccess64, SymGetModuleBase64, NULL))
		{
			if (0 == frame.AddrPC.Offset)
				break;

			frames[frames_num++] = frame.AddrPC.Offset;
		}
	}
	else
		printf("  cannot read the registers: %s\n", zbx_strerror_from_system(GetLastError()));

	ResumeThread(thread);
	CloseHandle(thread);

	for (i = 0; i < frames_num; i++)
		diag_print_frame(process, i, frames[i], symbols);
}

static int	diag_thread_report(HANDLE process, DWORD pid)
{
	HANDLE		snapshot;
	THREADENTRY32	entry;
	SYSTEMTIME	now;
	char		search[MAX_PATH];
	int		symbols, threads_num = 0;

	/* the symbols are looked for beside this binary, which is the binary of the proxy being looked at */
	diag_path_dir(diag_exe, search, sizeof(search));

	SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_FAIL_CRITICAL_ERRORS);
	symbols = (FALSE != SymInitialize(process, '\0' != *search ? search : NULL, TRUE));

	if (INVALID_HANDLE_VALUE == (snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0)))
	{
		zbx_error("cannot list the threads: %s", zbx_strerror_from_system(GetLastError()));
		return FAIL;
	}

	GetLocalTime(&now);
	printf("Threads of process %lu at %04d-%02d-%02d %02d:%02d:%02d\n", (unsigned long)pid, (int)now.wYear,
			(int)now.wMonth, (int)now.wDay, (int)now.wHour, (int)now.wMinute, (int)now.wSecond);

	entry.dwSize = sizeof(entry);

	if (FALSE != Thread32First(snapshot, &entry))
	{
		do
		{
			if (pid != entry.th32OwnerProcessID)
				continue;

			diag_print_thread(process, entry.th32ThreadID, symbols);
			threads_num++;
		}
		while (FALSE != Thread32Next(snapshot, &entry));
	}

	CloseHandle(snapshot);

	if (0 != symbols)
		SymCleanup(process);

	printf("\n%d threads\n", threads_num);
	fflush(stdout);

	return 0 != threads_num ? SUCCEED : FAIL;
}

/******************************************************************************
 *                                                                            *
 * Purpose: carries out `-R thread_report[=pid]` and `-R minidump[=pid]`      *
 *                                                                            *
 * Parameters: opts         - [IN] the runtime control option                 *
 *             service_name - [IN] the service whose process is looked at     *
 *                                 when no process is named                   *
 *             log_file     - [IN] LogFile of the configuration; a minidump   *
 *                                 is written beside it                       *
 *                                                                            *
 * Return value: SUCCEED or FAIL                                              *
 *                                                                            *
 ******************************************************************************/
int	zbx_win_diag_run_command(const char *opts, const char *service_name, const char *log_file)
{
	const char	*value;
	HANDLE		process;
	DWORD		pid = 0;
	int		ret = FAIL;

	if (NULL != (value = strchr(opts, '=')))
	{
		if (0 == (pid = strtoul(value + 1, NULL, 10)))
		{
			zbx_error("invalid process identifier \"%s\"", value + 1);
			return FAIL;
		}
	}
	else if (SUCCEED != diag_service_pid(service_name, &pid))
	{
		zbx_error("service [%s] is not running; to look at a proxy started from a console, name its"
				" process: -R %s=<pid>", service_name, opts);
		return FAIL;
	}

	if (GetCurrentProcessId() == pid)
	{
		zbx_error("process %lu is this one", (unsigned long)pid);
		return FAIL;
	}

	diag_enable_debug_privilege();

	if (NULL == (process = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ | PROCESS_DUP_HANDLE, FALSE,
			pid)))
	{
		zbx_error("cannot open process %lu: %s", (unsigned long)pid, zbx_strerror_from_system(GetLastError()));
		zbx_error("a proxy running as a service can only be looked at from an elevated prompt");
		return FAIL;
	}

	if (SUCCEED == diag_option_matches(opts, "thread_report"))
	{
		ret = diag_thread_report(process, pid);
	}
	else
	{
		char	path[MAX_PATH];

		diag_dump_dir_set(log_file);
		diag_dump_path(ZBX_WIN_DUMP_REQUEST, pid, path, sizeof(path));

		if (DIAG_HELPER_OK == diag_remote_dump(process, pid, 0, 0, path))
		{
			diag_dumps_prune(diag_dump_dir, ZBX_WIN_DUMPS_KEEP);
			printf("minidump written to \"%s\"\n", path);
			ret = SUCCEED;
		}
		else
			zbx_error("cannot write \"%s\": %s", path, zbx_strerror_from_system(GetLastError()));
	}

	CloseHandle(process);

	return ret;
}
