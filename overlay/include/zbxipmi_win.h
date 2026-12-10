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

#ifndef ZABBIX_ZBXIPMI_WIN_H
#define ZABBIX_ZBXIPMI_WIN_H

#if defined(HAVE_OPENIPMI) && defined(_WINDOWS)

#include <OpenIPMI/os_handler.h>

/* The OS handler OpenIPMI runs on in the Windows proxy, in place of the one  */
/* ipmi_posix_setup_os_handler() returns on Unix. It belongs to the thread    */
/* that created it: no locks are provided, so OpenIPMI treats the handler as  */
/* single-threaded. Release it with its own free_os_handler().                */
os_handler_t	*zbx_ipmi_win_setup_os_handler(void);

#endif

#endif
