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

/*
 * OpenIPMI OS handler for Windows.
 *
 * OpenIPMI does no I/O of its own: it asks an "OS handler" to watch its
 * sockets and run its timers. The one it ships (unix/posix_os_hnd.c, on top
 * of unix/selector.c) is built on signals and pselect(), neither of which
 * exists here, so it is not built for Windows and this file takes its place.
 *
 * Only what the non-threaded POSIX handler provides is provided: sockets,
 * timers, random bytes, logging and the clock. Locks, condition variables,
 * threads and the database are left NULL, which OpenIPMI reads as "single
 * threaded, no cache". A handler therefore belongs to the thread that created
 * it; all of its state hangs off the handler, none of it is global.
 *
 * This file depends on OpenIPMI and the Windows SDK only, not on Zabbix, so
 * that build/win32/tests/ipmi_os_hnd_test.c can exercise it on its own.
 */

#if defined(HAVE_OPENIPMI) && defined(_WINDOWS)

/* select() takes at most FD_SETSIZE sockets and the default is 64. OpenIPMI */
/* shares one socket between 32 LAN connections, so this is ample.           */
#define FD_SETSIZE	1024

#include <winsock2.h>
#include <windows.h>
#include <bcrypt.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "zbxipmi_win.h"

/* how long to stand back after select() fails, so a socket OpenIPMI closed */
/* behind the handler's back cannot turn the event loop into a busy loop    */
#define OS_HND_SELECT_BACKOFF_MS	10

/* longest single wait; a stop request is taken up between two of them */
#define OS_HND_SLICE_MS			200

struct os_hnd_fd_id_s
{
	int			fd;
	void			*cb_data;
	os_data_ready_t		read_ready;
	os_data_ready_t		write_ready;
	os_data_ready_t		except_ready;
	os_fd_data_freed_t	freed;
	int			read_enabled;
	int			write_enabled;
	int			except_enabled;
	int			removed;
	struct os_hnd_fd_id_s	*next;
};

struct os_hnd_timer_id_s
{
	int				running;
	ULONGLONG			due;	/* GetTickCount64() value */
	os_timed_out_t			timed_out;
	void				*cb_data;
	int				freed;
	struct os_hnd_timer_id_s	*next;
};

typedef struct
{
	os_hnd_fd_id_t		*fds;
	int			fds_num;
	os_hnd_timer_id_t	*timers;
	os_vlog_t		log_handler;
	/* Callbacks are running: entries they remove are only marked, and */
	/* unlinked once the pass over the lists is over.                  */
	int			dispatching;
	int			select_failed;
}
zbx_os_hnd_data_t;

#define OS_HND_DATA(handler)	((zbx_os_hnd_data_t *)(handler)->internal_data)

static void	*os_hnd_mem_alloc(int size)
{
	return malloc((size_t)size);
}

static void	os_hnd_mem_free(void *data)
{
	free(data);
}

static void	os_hnd_vlog(os_handler_t *handler, enum ipmi_log_type_e log_type, const char *format, va_list ap)
{
	zbx_os_hnd_data_t	*data = OS_HND_DATA(handler);

	if (NULL != data->log_handler)
	{
		data->log_handler(handler, format, log_type, ap);
		return;
	}

	vfprintf(stderr, format, ap);

	if (IPMI_LOG_DEBUG_START != log_type && IPMI_LOG_DEBUG_CONT != log_type)
		fputc('\n', stderr);
}

static void	os_hnd_log(os_handler_t *handler, enum ipmi_log_type_e log_type, const char *format, ...)
{
	va_list	ap;

	va_start(ap, format);
	os_hnd_vlog(handler, log_type, format, ap);
	va_end(ap);
}

static void	os_hnd_set_log_handler(os_handler_t *handler, os_vlog_t log_handler)
{
	OS_HND_DATA(handler)->log_handler = log_handler;
}

static int	os_hnd_get_random(os_handler_t *handler, void *data, unsigned int len)
{
	(void)handler;

	if (0 > BCryptGenRandom(NULL, (PUCHAR)data, (ULONG)len, BCRYPT_USE_SYSTEM_PREFERRED_RNG))
		return EINVAL;

	return 0;
}

static int	os_hnd_get_monotonic_time(os_handler_t *handler, struct timeval *tv)
{
	ULONGLONG	now = GetTickCount64();

	(void)handler;

	tv->tv_sec = (long)(now / 1000);
	tv->tv_usec = (long)(now % 1000) * 1000;

	return 0;
}

static int	os_hnd_get_real_time(os_handler_t *handler, struct timeval *tv)
{
/* 100 ns intervals between 1601-01-01 and 1970-01-01 */
#define EPOCH_OFFSET	116444736000000000ULL
	FILETIME	ft;
	ULARGE_INTEGER	t;

	(void)handler;

	GetSystemTimeAsFileTime(&ft);
	t.LowPart = ft.dwLowDateTime;
	t.HighPart = ft.dwHighDateTime;
	t.QuadPart -= EPOCH_OFFSET;

	tv->tv_sec = (long)(t.QuadPart / 10000000ULL);
	tv->tv_usec = (long)((t.QuadPart % 10000000ULL) / 10);

	return 0;
#undef EPOCH_OFFSET
}

/* sockets */

static void	os_hnd_fd_release(os_hnd_fd_id_t *id)
{
	if (NULL != id->freed)
		id->freed(id->fd, id->cb_data);

	free(id);
}

static void	os_hnd_fds_sweep(zbx_os_hnd_data_t *data)
{
	os_hnd_fd_id_t	**link = &data->fds;

	while (NULL != *link)
	{
		os_hnd_fd_id_t	*id = *link;

		if (0 == id->removed)
		{
			link = &id->next;
			continue;
		}

		*link = id->next;
		data->fds_num--;
		os_hnd_fd_release(id);
	}
}

static int	os_hnd_add_fd_to_wait_for(os_handler_t *handler, int fd, os_data_ready_t data_ready, void *cb_data,
		os_fd_data_freed_t freed, os_hnd_fd_id_t **id)
{
	zbx_os_hnd_data_t	*data = OS_HND_DATA(handler);
	os_hnd_fd_id_t		*fd_id;

	if (FD_SETSIZE <= data->fds_num)
		return ENOMEM;

	if (NULL == (fd_id = (os_hnd_fd_id_t *)calloc(1, sizeof(os_hnd_fd_id_t))))
		return ENOMEM;

	fd_id->fd = fd;
	fd_id->cb_data = cb_data;
	fd_id->read_ready = data_ready;
	fd_id->freed = freed;
	fd_id->read_enabled = 1;

	fd_id->next = data->fds;
	data->fds = fd_id;
	data->fds_num++;

	*id = fd_id;

	return 0;
}

static int	os_hnd_remove_fd_to_wait_for(os_handler_t *handler, os_hnd_fd_id_t *id)
{
	zbx_os_hnd_data_t	*data = OS_HND_DATA(handler);

	id->removed = 1;

	if (0 == data->dispatching)
		os_hnd_fds_sweep(data);

	return 0;
}

static void	os_hnd_set_fd_handlers(os_handler_t *handler, os_hnd_fd_id_t *id, os_data_ready_t write_ready,
		os_data_ready_t except_ready)
{
	(void)handler;

	id->write_ready = write_ready;
	id->except_ready = except_ready;
}

static int	os_hnd_set_fd_enables(os_handler_t *handler, os_hnd_fd_id_t *id, int read, int write, int except)
{
	(void)handler;

	id->read_enabled = read;
	id->write_enabled = write;
	id->except_enabled = except;

	return 0;
}

/* timers */

static void	os_hnd_timers_sweep(zbx_os_hnd_data_t *data)
{
	os_hnd_timer_id_t	**link = &data->timers;

	while (NULL != *link)
	{
		os_hnd_timer_id_t	*id = *link;

		if (0 == id->freed)
		{
			link = &id->next;
			continue;
		}

		*link = id->next;
		free(id);
	}
}

static int	os_hnd_alloc_timer(os_handler_t *handler, os_hnd_timer_id_t **id)
{
	zbx_os_hnd_data_t	*data = OS_HND_DATA(handler);
	os_hnd_timer_id_t	*timer;

	if (NULL == (timer = (os_hnd_timer_id_t *)calloc(1, sizeof(os_hnd_timer_id_t))))
		return ENOMEM;

	timer->next = data->timers;
	data->timers = timer;

	*id = timer;

	return 0;
}

static int	os_hnd_free_timer(os_handler_t *handler, os_hnd_timer_id_t *id)
{
	zbx_os_hnd_data_t	*data = OS_HND_DATA(handler);

	id->running = 0;
	id->freed = 1;

	if (0 == data->dispatching)
		os_hnd_timers_sweep(data);

	return 0;
}

static int	os_hnd_start_timer(os_handler_t *handler, os_hnd_timer_id_t *id, struct timeval *timeout,
		os_timed_out_t timed_out, void *cb_data)
{
	(void)handler;

	if (0 != id->running)
		return EBUSY;

	id->running = 1;
	id->timed_out = timed_out;
	id->cb_data = cb_data;
	/* rounded up: a timer must not fire before its time */
	id->due = GetTickCount64() + (ULONGLONG)timeout->tv_sec * 1000 + ((ULONGLONG)timeout->tv_usec + 999) / 1000;

	return 0;
}

/* Like the POSIX handler, answers ETIMEDOUT for a timer that is not running: */
/* its handler has been called, or it was never started.                      */
static int	os_hnd_stop_timer(os_handler_t *handler, os_hnd_timer_id_t *id)
{
	(void)handler;

	if (0 == id->running)
		return ETIMEDOUT;

	id->running = 0;

	return 0;
}

/* event loop */

/* time to wait, in milliseconds: at most 'cap', less if a timer is due sooner */
static DWORD	os_hnd_wait_ms(const zbx_os_hnd_data_t *data, ULONGLONG cap)
{
	ULONGLONG			wait = cap, now = GetTickCount64();
	const os_hnd_timer_id_t		*timer;

	for (timer = data->timers; NULL != timer; timer = timer->next)
	{
		ULONGLONG	left;

		if (0 == timer->running)
			continue;

		left = (timer->due > now ? timer->due - now : 0);

		if (left < wait)
			wait = left;
	}

	return (DWORD)wait;
}

static void	os_hnd_wait(os_handler_t *handler, DWORD wait_ms, fd_set *rfds, fd_set *wfds, fd_set *efds)
{
	zbx_os_hnd_data_t	*data = OS_HND_DATA(handler);
	os_hnd_fd_id_t		*id;
	struct timeval		tv;
	int			watched = 0;

	FD_ZERO(rfds);
	FD_ZERO(wfds);
	FD_ZERO(efds);

	for (id = data->fds; NULL != id; id = id->next)
	{
		if (0 != id->read_enabled && NULL != id->read_ready)
		{
			FD_SET((SOCKET)id->fd, rfds);
			watched = 1;
		}

		if (0 != id->write_enabled && NULL != id->write_ready)
		{
			FD_SET((SOCKET)id->fd, wfds);
			watched = 1;
		}

		if (0 != id->except_enabled && NULL != id->except_ready)
		{
			FD_SET((SOCKET)id->fd, efds);
			watched = 1;
		}
	}

	/* Winsock's select() fails when given no socket at all */
	if (0 == watched)
	{
		Sleep(wait_ms);
		return;
	}

	tv.tv_sec = (long)(wait_ms / 1000);
	tv.tv_usec = (long)(wait_ms % 1000) * 1000;

	if (SOCKET_ERROR != select(0, rfds, wfds, efds, &tv))
	{
		data->select_failed = 0;
		return;
	}

	/* Nothing is known about any socket; the timers still have to run. Say */
	/* so once, not on every pass.                                          */
	if (0 == data->select_failed)
	{
		data->select_failed = 1;
		os_hnd_log(handler, IPMI_LOG_WARNING, "IPMI event loop: select() failed with Winsock error %d",
				WSAGetLastError());
	}

	FD_ZERO(rfds);
	FD_ZERO(wfds);
	FD_ZERO(efds);

	Sleep(wait_ms < OS_HND_SELECT_BACKOFF_MS ? wait_ms : OS_HND_SELECT_BACKOFF_MS);
}

/* runs the handlers of the sockets found ready and of the timers that are */
/* due; returns how many it ran                                            */
static int	os_hnd_dispatch(zbx_os_hnd_data_t *data, fd_set *rfds, fd_set *wfds, fd_set *efds)
{
	os_hnd_fd_id_t		*id;
	os_hnd_timer_id_t	*timer;
	ULONGLONG		now;
	int			ran = 0;

	/* A callback may remove any socket or free any timer, its own included, */
	/* and may add new ones. Removed entries stay linked until the pass is   */
	/* over; new ones go to the head of the lists, behind the iteration.     */
	data->dispatching = 1;

	for (id = data->fds; NULL != id; id = id->next)
	{
		if (0 == id->removed && 0 != id->read_enabled && NULL != id->read_ready &&
				FD_ISSET((SOCKET)id->fd, rfds))
		{
			id->read_ready(id->fd, id->cb_data, id);
			ran++;
		}

		if (0 == id->removed && 0 != id->write_enabled && NULL != id->write_ready &&
				FD_ISSET((SOCKET)id->fd, wfds))
		{
			id->write_ready(id->fd, id->cb_data, id);
			ran++;
		}

		if (0 == id->removed && 0 != id->except_enabled && NULL != id->except_ready &&
				FD_ISSET((SOCKET)id->fd, efds))
		{
			id->except_ready(id->fd, id->cb_data, id);
			ran++;
		}
	}

	now = GetTickCount64();

	for (timer = data->timers; NULL != timer; timer = timer->next)
	{
		if (0 == timer->running || 0 != timer->freed || timer->due > now)
			continue;

		/* stopped before the call, so that the handler may start it again */
		timer->running = 0;
		timer->timed_out(timer->cb_data, timer);
		ran++;
	}

	data->dispatching = 0;

	os_hnd_fds_sweep(data);
	os_hnd_timers_sweep(data);

	return ran;
}

/* Returns 0 as soon as a pass has run a handler, and ETIMEDOUT when the     */
/* timeout went by with nothing to run. The POSIX handler does the same, and */
/* Zabbix depends on it: it calls this in a loop for as long as it gets 0,   */
/* and ETIMEDOUT is its only way out of waiting for an answer that never     */
/* comes.                                                                    */
static int	os_hnd_perform_one_op(os_handler_t *handler, struct timeval *timeout)
{
	zbx_os_hnd_data_t	*data = OS_HND_DATA(handler);
	ULONGLONG		deadline = 0;

	if (NULL != timeout)
	{
		deadline = GetTickCount64() + (0 > timeout->tv_sec ? 0 : (ULONGLONG)timeout->tv_sec * 1000) +
				(0 > timeout->tv_usec ? 0 : ((ULONGLONG)timeout->tv_usec + 999) / 1000);
	}

	for (;;)
	{
		fd_set		rfds, wfds, efds;
		ULONGLONG	now, cap = OS_HND_SLICE_MS;

		/* The proxy stops a worker by queueing a call to its thread, which   */
		/* only runs while the thread is in an alertable wait. select() is    */
		/* not one, so the wait is cut into slices with such a wait between   */
		/* them: a stop is then taken up within a slice, whatever the timeout. */
		SleepEx(0, TRUE);

		now = GetTickCount64();

		if (NULL != timeout)
		{
			ULONGLONG	left = (deadline > now ? deadline - now : 0);

			if (left < cap)
				cap = left;
		}

		os_hnd_wait(handler, os_hnd_wait_ms(data, cap), &rfds, &wfds, &efds);

		if (0 != os_hnd_dispatch(data, &rfds, &wfds, &efds))
			return 0;

		if (NULL != timeout && GetTickCount64() >= deadline)
			return ETIMEDOUT;
	}
}

static void	os_hnd_operation_loop(os_handler_t *handler)
{
	for (;;)
		os_hnd_perform_one_op(handler, NULL);
}

static void	os_hnd_free_os_handler(os_handler_t *handler)
{
	zbx_os_hnd_data_t	*data = OS_HND_DATA(handler);
	os_hnd_fd_id_t		*id;
	os_hnd_timer_id_t	*timer;

	for (id = data->fds; NULL != id; id = id->next)
		id->removed = 1;

	for (timer = data->timers; NULL != timer; timer = timer->next)
		timer->freed = 1;

	os_hnd_fds_sweep(data);
	os_hnd_timers_sweep(data);

	free(data);
	free(handler);
}

os_handler_t	*zbx_ipmi_win_setup_os_handler(void)
{
	os_handler_t		*handler;
	zbx_os_hnd_data_t	*data;

	if (NULL == (data = (zbx_os_hnd_data_t *)calloc(1, sizeof(zbx_os_hnd_data_t))))
		return NULL;

	/* Not ipmi_alloc_os_handler(): it allocates through the handler OpenIPMI */
	/* was initialised with, and there is none before this one. Zeroed, so    */
	/* every operation not set below stays NULL.                              */
	if (NULL == (handler = (os_handler_t *)calloc(1, sizeof(os_handler_t))))
	{
		free(data);
		return NULL;
	}

	handler->internal_data = data;

	handler->mem_alloc = os_hnd_mem_alloc;
	handler->mem_free = os_hnd_mem_free;
	handler->add_fd_to_wait_for = os_hnd_add_fd_to_wait_for;
	handler->remove_fd_to_wait_for = os_hnd_remove_fd_to_wait_for;
	handler->set_fd_handlers = os_hnd_set_fd_handlers;
	handler->set_fd_enables = os_hnd_set_fd_enables;
	handler->alloc_timer = os_hnd_alloc_timer;
	handler->free_timer = os_hnd_free_timer;
	handler->start_timer = os_hnd_start_timer;
	handler->stop_timer = os_hnd_stop_timer;
	handler->get_random = os_hnd_get_random;
	handler->log = os_hnd_log;
	handler->vlog = os_hnd_vlog;
	handler->set_log_handler = os_hnd_set_log_handler;
	handler->get_monotonic_time = os_hnd_get_monotonic_time;
	handler->get_real_time = os_hnd_get_real_time;
	handler->perform_one_op = os_hnd_perform_one_op;
	handler->operation_loop = os_hnd_operation_loop;
	handler->free_os_handler = os_hnd_free_os_handler;

	return handler;
}

#endif	/* HAVE_OPENIPMI && _WINDOWS */
