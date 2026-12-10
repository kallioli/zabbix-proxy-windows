/*
 * Unit test of the OpenIPMI OS handler the Windows proxy runs IPMI on
 * (src/libs/zbxwin/ipmi_os_hnd_win.c): timers, sockets, the wait itself and
 * the random source. It needs OpenIPMI and nothing of Zabbix:
 *
 *   cl /MT /DHAVE_OPENIPMI /D_WINDOWS /DOPENIPMI_STATIC
 *      /I<openipmi>\include /I..\..\..\include
 *      ipmi_os_hnd_test.c ..\..\..\src\libs\zbxwin\ipmi_os_hnd_win.c
 *      <openipmi>\lib\OpenIPMI.lib <vcpkg>\lib\libcrypto.lib
 *      ws2_32.lib bcrypt.lib crypt32.lib advapi32.lib user32.lib
 *
 * Prints one line per case and exits non-zero if any failed.
 */
#include <winsock2.h>
#include <windows.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "zbxipmi_win.h"

static int	failures = 0;

#define CHECK(cond)										\
	do											\
	{											\
		if (!(cond))									\
		{										\
			printf("  %s:%d: check failed: %s\n", __FILE__, __LINE__, #cond);	\
			case_ok = 0;								\
		}										\
	}											\
	while (0)

#define CASE_BEGIN(name)	int case_ok = 1; const char *case_name = name
#define CASE_END()										\
	do											\
	{											\
		printf("%s %s\n", 0 != case_ok ? "ok    " : "FAILED", case_name);		\
		if (0 == case_ok)								\
			failures++;								\
	}											\
	while (0)

static void	run_for(os_handler_t *hnd, DWORD ms, long step_ms)
{
	ULONGLONG	end = GetTickCount64() + ms;

	while (GetTickCount64() < end)
	{
		struct timeval	tv;

		tv.tv_sec = step_ms / 1000;
		tv.tv_usec = (step_ms % 1000) * 1000;
		hnd->perform_one_op(hnd, &tv);
	}
}

typedef struct
{
	int		calls;
	ULONGLONG	at;
	void		*seen_cb_data;
	int		seen_fd;
	os_handler_t	*hnd;
	int		remove_self;
	int		restart;
}
probe_t;

static void	timer_cb(void *cb_data, os_hnd_timer_id_t *id)
{
	probe_t	*probe = (probe_t *)cb_data;

	probe->calls++;
	probe->at = GetTickCount64();

	if (0 != probe->restart && 3 > probe->calls)
	{
		struct timeval	tv = {0, 20000};

		/* the timer is already stopped when its handler runs */
		if (0 != probe->hnd->start_timer(probe->hnd, id, &tv, timer_cb, probe))
			probe->calls = -100;
	}
}

static void	test_timer_fires_once(void)
{
	CASE_BEGIN("timer_fires_once");
	os_handler_t		*hnd = zbx_ipmi_win_setup_os_handler();
	os_hnd_timer_id_t	*timer;
	probe_t			probe = {0};
	struct timeval		tv = {0, 50000};
	ULONGLONG		start;

	CHECK(NULL != hnd);
	CHECK(0 == hnd->alloc_timer(hnd, &timer));
	start = GetTickCount64();
	CHECK(0 == hnd->start_timer(hnd, timer, &tv, timer_cb, &probe));
	CHECK(EBUSY == hnd->start_timer(hnd, timer, &tv, timer_cb, &probe));

	run_for(hnd, 600, 200);

	CHECK(1 == probe.calls);
	CHECK(40 <= probe.at - start && 280 >= probe.at - start);

	CHECK(0 == hnd->free_timer(hnd, timer));
	hnd->free_os_handler(hnd);
	CASE_END();
}

static void	test_stopped_timer_never_fires(void)
{
	CASE_BEGIN("stopped_timer_never_fires");
	os_handler_t		*hnd = zbx_ipmi_win_setup_os_handler();
	os_hnd_timer_id_t	*timer;
	probe_t			probe = {0};
	struct timeval		tv = {0, 50000};

	CHECK(0 == hnd->alloc_timer(hnd, &timer));
	CHECK(ETIMEDOUT == hnd->stop_timer(hnd, timer));
	CHECK(0 == hnd->start_timer(hnd, timer, &tv, timer_cb, &probe));
	CHECK(0 == hnd->stop_timer(hnd, timer));
	CHECK(ETIMEDOUT == hnd->stop_timer(hnd, timer));

	run_for(hnd, 200, 50);

	CHECK(0 == probe.calls);

	hnd->free_timer(hnd, timer);
	hnd->free_os_handler(hnd);
	CASE_END();
}

static void	test_timer_restarts_in_callback(void)
{
	CASE_BEGIN("timer_restarts_in_callback");
	os_handler_t		*hnd = zbx_ipmi_win_setup_os_handler();
	os_hnd_timer_id_t	*timer;
	probe_t			probe = {0};
	struct timeval		tv = {0, 20000};

	probe.hnd = hnd;
	probe.restart = 1;

	CHECK(0 == hnd->alloc_timer(hnd, &timer));
	CHECK(0 == hnd->start_timer(hnd, timer, &tv, timer_cb, &probe));

	run_for(hnd, 1000, 100);

	CHECK(3 == probe.calls);

	hnd->free_timer(hnd, timer);
	hnd->free_os_handler(hnd);
	CASE_END();
}

static int	udp_pair(SOCKET *rx, SOCKET *tx)
{
	struct sockaddr_in	addr;
	int			len = sizeof(addr);

	*rx = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	*tx = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);

	if (INVALID_SOCKET == *rx || INVALID_SOCKET == *tx)
		return -1;

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

	if (0 != bind(*rx, (struct sockaddr *)&addr, sizeof(addr)) ||
			0 != getsockname(*rx, (struct sockaddr *)&addr, &len) ||
			0 != connect(*tx, (struct sockaddr *)&addr, sizeof(addr)))
	{
		return -1;
	}

	return 0;
}

static void	fd_cb(int fd, void *cb_data, os_hnd_fd_id_t *id)
{
	probe_t	*probe = (probe_t *)cb_data;
	char	buf[16];

	probe->calls++;
	probe->seen_fd = fd;
	probe->seen_cb_data = cb_data;

	recv((SOCKET)fd, buf, sizeof(buf), 0);

	if (0 != probe->remove_self)
		probe->hnd->remove_fd_to_wait_for(probe->hnd, id);
}

static int	freed_calls = 0;

static void	fd_freed_cb(int fd, void *data)
{
	(void)fd;
	(void)data;

	freed_calls++;
}

static void	test_fd_readable(void)
{
	CASE_BEGIN("fd_readable");
	os_handler_t	*hnd = zbx_ipmi_win_setup_os_handler();
	os_hnd_fd_id_t	*id;
	probe_t		probe = {0};
	SOCKET		rx, tx;

	CHECK(0 == udp_pair(&rx, &tx));
	CHECK(0 == hnd->add_fd_to_wait_for(hnd, (int)rx, fd_cb, &probe, NULL, &id));

	run_for(hnd, 50, 25);
	CHECK(0 == probe.calls);

	CHECK(1 == send(tx, "x", 1, 0));
	run_for(hnd, 100, 50);

	CHECK(1 == probe.calls);
	CHECK((int)rx == probe.seen_fd);
	CHECK(&probe == probe.seen_cb_data);

	CHECK(0 == hnd->remove_fd_to_wait_for(hnd, id));
	hnd->free_os_handler(hnd);
	closesocket(rx);
	closesocket(tx);
	CASE_END();
}

static void	test_remove_fd_in_callback(void)
{
	CASE_BEGIN("remove_fd_in_callback");
	os_handler_t	*hnd = zbx_ipmi_win_setup_os_handler();
	os_hnd_fd_id_t	*id;
	probe_t		probe = {0};
	SOCKET		rx, tx;

	probe.hnd = hnd;
	probe.remove_self = 1;
	freed_calls = 0;

	CHECK(0 == udp_pair(&rx, &tx));
	CHECK(0 == hnd->add_fd_to_wait_for(hnd, (int)rx, fd_cb, &probe, fd_freed_cb, &id));

	CHECK(1 == send(tx, "x", 1, 0));
	run_for(hnd, 100, 50);
	CHECK(1 == probe.calls);
	CHECK(1 == freed_calls);

	CHECK(1 == send(tx, "y", 1, 0));
	run_for(hnd, 100, 50);
	CHECK(1 == probe.calls);

	hnd->free_os_handler(hnd);
	closesocket(rx);
	closesocket(tx);
	CASE_END();
}

static void	test_perform_one_op_honours_timeout(void)
{
	CASE_BEGIN("perform_one_op_honours_timeout");
	os_handler_t	*hnd = zbx_ipmi_win_setup_os_handler();
	os_hnd_fd_id_t	*id;
	probe_t		probe = {0};
	SOCKET		rx, tx;
	struct timeval	tv = {0, 100000};
	ULONGLONG	start, took;

	/* with no socket to watch */
	start = GetTickCount64();
	CHECK(ETIMEDOUT == hnd->perform_one_op(hnd, &tv));
	took = GetTickCount64() - start;
	CHECK(80 <= took && 1000 >= took);

	/* and with one, silent */
	CHECK(0 == udp_pair(&rx, &tx));
	CHECK(0 == hnd->add_fd_to_wait_for(hnd, (int)rx, fd_cb, &probe, NULL, &id));

	tv.tv_sec = 0;
	tv.tv_usec = 100000;
	start = GetTickCount64();
	CHECK(ETIMEDOUT == hnd->perform_one_op(hnd, &tv));
	took = GetTickCount64() - start;
	CHECK(80 <= took && 1000 >= took);
	CHECK(0 == probe.calls);

	hnd->free_os_handler(hnd);
	closesocket(rx);
	closesocket(tx);
	CASE_END();
}

static void	test_closed_socket_does_not_spin(void)
{
	CASE_BEGIN("closed_socket_does_not_spin");
	os_handler_t		*hnd = zbx_ipmi_win_setup_os_handler();
	os_hnd_fd_id_t		*id;
	os_hnd_timer_id_t	*timer;
	probe_t			fd_probe = {0}, timer_probe = {0};
	SOCKET			rx, tx;
	struct timeval		tv = {0, 30000}, wait = {0, 100000};
	ULONGLONG		start, took;
	int			i;

	CHECK(0 == udp_pair(&rx, &tx));
	CHECK(0 == hnd->add_fd_to_wait_for(hnd, (int)rx, fd_cb, &fd_probe, NULL, &id));

	/* closed while still registered: select() now fails for the whole set */
	closesocket(rx);

	/* The passes must not come back at once: with nothing it can watch, each */
	/* still lasts as long as it was told to wait.                            */
	start = GetTickCount64();
	for (i = 0; i < 5; i++)
		CHECK(ETIMEDOUT == hnd->perform_one_op(hnd, &wait));
	took = GetTickCount64() - start;
	CHECK(400 <= took);

	/* and the timers still run */
	CHECK(0 == hnd->alloc_timer(hnd, &timer));
	CHECK(0 == hnd->start_timer(hnd, timer, &tv, timer_cb, &timer_probe));

	run_for(hnd, 100, 20);
	CHECK(1 == timer_probe.calls);

	hnd->free_os_handler(hnd);
	closesocket(tx);
	CASE_END();
}

static void	test_reports_work_done(void)
{
	CASE_BEGIN("reports_work_done");
	os_handler_t		*hnd = zbx_ipmi_win_setup_os_handler();
	os_hnd_timer_id_t	*timer;
	probe_t			probe = {0};
	struct timeval		tv = {0, 30000}, wait = {2, 0};
	ULONGLONG		start, took;

	/* A pass that ran something answers 0 and does not sit out the rest of */
	/* its timeout: Zabbix loops on 0 and gives up on anything else.        */
	CHECK(0 == hnd->alloc_timer(hnd, &timer));
	CHECK(0 == hnd->start_timer(hnd, timer, &tv, timer_cb, &probe));

	start = GetTickCount64();
	CHECK(0 == hnd->perform_one_op(hnd, &wait));
	took = GetTickCount64() - start;
	CHECK(1 == probe.calls);
	CHECK(1000 >= took);

	hnd->free_timer(hnd, timer);
	hnd->free_os_handler(hnd);
	CASE_END();
}

typedef struct
{
	os_handler_t		*hnd;
	os_hnd_timer_id_t	*other;
	int			calls;
}
free_probe_t;

static void	freeing_timer_cb(void *cb_data, os_hnd_timer_id_t *id)
{
	free_probe_t	*probe = (free_probe_t *)cb_data;

	probe->calls++;

	/* its own timer, and one that is due in the same pass */
	probe->hnd->free_timer(probe->hnd, id);

	if (NULL != probe->other)
	{
		probe->hnd->free_timer(probe->hnd, probe->other);
		probe->other = NULL;
	}
}

static void	test_free_timers_in_callback(void)
{
	CASE_BEGIN("free_timers_in_callback");
	os_handler_t		*hnd = zbx_ipmi_win_setup_os_handler();
	os_hnd_timer_id_t	*first, *second;
	free_probe_t		probe = {0};
	probe_t			never = {0};
	struct timeval		tv = {0, 20000};

	probe.hnd = hnd;

	/* timers are run newest first: the newer one frees itself and the older */
	CHECK(0 == hnd->alloc_timer(hnd, &second));
	CHECK(0 == hnd->alloc_timer(hnd, &first));
	probe.other = second;
	CHECK(0 == hnd->start_timer(hnd, second, &tv, timer_cb, &never));
	CHECK(0 == hnd->start_timer(hnd, first, &tv, freeing_timer_cb, &probe));

	run_for(hnd, 200, 50);

	CHECK(1 == probe.calls);
	CHECK(0 == never.calls);

	hnd->free_os_handler(hnd);
	CASE_END();
}

static void	test_freed_called_on_handler_release(void)
{
	CASE_BEGIN("freed_called_on_handler_release");
	os_handler_t	*hnd = zbx_ipmi_win_setup_os_handler();
	os_hnd_fd_id_t	*id;
	probe_t		probe = {0};
	SOCKET		rx, tx;

	freed_calls = 0;

	CHECK(0 == udp_pair(&rx, &tx));
	CHECK(0 == hnd->add_fd_to_wait_for(hnd, (int)rx, fd_cb, &probe, fd_freed_cb, &id));

	hnd->free_os_handler(hnd);
	CHECK(1 == freed_calls);

	closesocket(rx);
	closesocket(tx);
	CASE_END();
}

static void	test_random_differs(void)
{
	CASE_BEGIN("random_differs");
	os_handler_t	*hnd = zbx_ipmi_win_setup_os_handler();
	unsigned char	a[16] = {0}, b[16] = {0};

	CHECK(0 == hnd->get_random(hnd, a, sizeof(a)));
	CHECK(0 == hnd->get_random(hnd, b, sizeof(b)));
	CHECK(0 != memcmp(a, b, sizeof(a)));

	hnd->free_os_handler(hnd);
	CASE_END();
}

static void	test_clocks(void)
{
	CASE_BEGIN("clocks");
	os_handler_t	*hnd = zbx_ipmi_win_setup_os_handler();
	struct timeval	m1, m2, real;

	CHECK(0 == hnd->get_monotonic_time(hnd, &m1));
	Sleep(30);
	CHECK(0 == hnd->get_monotonic_time(hnd, &m2));
	CHECK(m2.tv_sec > m1.tv_sec || (m2.tv_sec == m1.tv_sec && m2.tv_usec > m1.tv_usec));

	CHECK(0 == hnd->get_real_time(hnd, &real));
	/* after 2025-01-01, and microseconds in range */
	CHECK(1735689600 < real.tv_sec);
	CHECK(0 <= real.tv_usec && 1000000 > real.tv_usec);

	hnd->free_os_handler(hnd);
	CASE_END();
}

int	main(void)
{
	WSADATA	wsa;

	setvbuf(stdout, NULL, _IONBF, 0);

	if (0 != WSAStartup(MAKEWORD(2, 2), &wsa))
	{
		printf("WSAStartup failed\n");
		return 2;
	}

	test_timer_fires_once();
	test_stopped_timer_never_fires();
	test_timer_restarts_in_callback();
	test_fd_readable();
	test_remove_fd_in_callback();
	test_perform_one_op_honours_timeout();
	test_closed_socket_does_not_spin();
	test_reports_work_done();
	test_free_timers_in_callback();
	test_freed_called_on_handler_release();
	test_random_differs();
	test_clocks();

	WSACleanup();

	printf("%d case(s) failed\n", failures);

	return 0 == failures ? 0 : 1;
}
