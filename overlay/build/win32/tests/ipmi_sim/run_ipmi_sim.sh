#!/bin/sh
# Start or stop the simulated BMC that build/win32/tests/ipmi_check.py polls.
#
#   run_ipmi_sim.sh start    compile the SDRs, start ipmi_sim in the background
#   run_ipmi_sim.sh stop     stop it
#   run_ipmi_sim.sh status   exit 0 if it is running
#
# Needs ipmi_sim and sdrcomp, from the OpenIPMI lanserv package (OpenIPMI-lanserv
# on Red Hat systems, openipmi on Debian). The state lives in $IPMI_SIM_STATE,
# /tmp/zbx_ipmi_sim by default; the simulator listens on UDP 9001.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
state=${IPMI_SIM_STATE:-/tmp/zbx_ipmi_sim}
pidfile=$state/ipmi_sim.pid

running() { [ -f "$pidfile" ] && kill -0 "$(cat "$pidfile")" 2>/dev/null; }

case "${1:-}" in
start)
	if running; then echo "ipmi_sim already running, pid $(cat "$pidfile")"; exit 0; fi
	mkdir -p "$state/ipmi_sim/zbxsim"
	# the main SDR repository of the MC at 0x20, where ipmi_sim looks for it
	sdrcomp -o "$state/ipmi_sim/zbxsim/sdr.20.main" "$here/sim.sdrs"
	# what the sensors read, see sim.emu
	echo 40 > "$state/Temp1.val"
	echo 2 > "$state/Fan1.val"
	cd "$state"
	# -n: no console. Not -p: without persistence the SDR file is not read.
	nohup ipmi_sim -c "$here/lan.conf" -f "$here/sim.emu" -s "$state" -n \
		> "$state/ipmi_sim.log" 2>&1 &
	echo $! > "$pidfile"
	sleep 1
	if ! running; then echo "ipmi_sim did not start:"; cat "$state/ipmi_sim.log"; exit 1; fi
	echo "ipmi_sim started, pid $(cat "$pidfile"), UDP 9001"
	;;
stop)
	if running; then kill "$(cat "$pidfile")"; fi
	rm -f "$pidfile"
	echo "ipmi_sim stopped"
	;;
status)
	running
	;;
*)
	echo "usage: $0 start|stop|status" >&2
	exit 2
	;;
esac
