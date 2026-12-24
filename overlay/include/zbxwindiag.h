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

#ifndef ZABBIX_WINDIAG_H
#define ZABBIX_WINDIAG_H

#ifndef _WINDOWS
#	error "This module is only available for Windows OS"
#endif

/* Diagnostics of the Windows proxy, implemented in src/libs/zbxwin/diag_win.c. The proxy is one process whose */
/* workers are threads, so what a Unix operator reads from ps, a core file and gdb has to come from the proxy */
/* itself here: every thread carries a name, a crash or a stop that hangs leaves a minidump next to the log, and */
/* a second invocation of the binary can report on a running proxy from the outside. */

#include "zbxcommon.h"

/* reasons a minidump is written for; they end up in the file name */
#define ZBX_WIN_DUMP_CRASH		"crash"
#define ZBX_WIN_DUMP_ABORT		"abort"
#define ZBX_WIN_DUMP_STOP_TIMEOUT	"stop-timeout"
#define ZBX_WIN_DUMP_REQUEST		"request"

/* how many minidumps are kept in the dump directory; older ones are removed */
#define ZBX_WIN_DUMPS_KEEP		5

/* the first thing main() does: answers SUCCEED when this process was started to write a minidump and has done so */
int	zbx_win_diag_helper(int argc, char **argv, int *exit_code);

/* called once from main(), before anything can fail: thread naming, the crash hooks */
void	zbx_win_diag_install(void);

/* called once the log is open: where minidumps go, and one line in the log saying so */
void	zbx_win_diag_start(const char *log_file);

/* names the calling thread; the name is what the reports and the debugger show */
void	zbx_win_diag_thread_begin(const char *name);

/* the name a thread was given, or "unnamed"; never fails */
const char	*zbx_win_diag_thread_name(unsigned long thread_id, char *name, size_t name_size);

/* writes a minidump of this process; path receives the file written or, on failure, the reason */
int	zbx_win_diag_dump(struct _EXCEPTION_POINTERS *ep, const char *reason, char *path, size_t path_size);

/* runtime control options answered by this invocation rather than by the running proxy */
int	zbx_win_diag_is_command(const char *opts);
int	zbx_win_diag_run_command(const char *opts, const char *service_name, const char *log_file);

#endif /* ZABBIX_WINDIAG_H */
