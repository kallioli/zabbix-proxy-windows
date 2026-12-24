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

/* Windows counterpart of src/libs/zbxnix/coredump.c and the backtrace helper. A crash is reported by the exception */
/* filter of src/libs/zbxwin32/fatal.c, which writes the registers and a backtrace to the log, and by diag_win.c, */
/* which has a minidump written beside the log. There is no core dump resource limit to lower. */

#include "zbxcommon.h"

#include "zbxnix.h"
#include "zbxlog.h"

#if defined(HAVE_GNUTLS) || defined(HAVE_OPENSSL)
/******************************************************************************
 *                                                                            *
 * Purpose: prevents a core dump from leaking private keys                    *
 *                                                                            *
 * Comments: on Unix this lowers RLIMIT_CORE, so that a crash after the TLS   *
 *           material is loaded cannot write it to disk. The minidump this    *
 *           build writes leaves the heap out but can still carry a key that  *
 *           a stack points at; it is kept, because a crash nobody can        *
 *           diagnose is the worse outcome, and written so that only the      *
 *           system and the administrators can read it.                       *
 *                                                                            *
 ******************************************************************************/
int	zbx_coredump_disable(void)
{
	return SUCCEED;
}
#endif

/* zbx_backtrace() is provided by src/libs/zbxwin32/fatal.c */
