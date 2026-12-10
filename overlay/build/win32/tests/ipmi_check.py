"""Prove that a built proxy collects over IPMI, against a simulated BMC.

proxy_selftest.py shows a proxy collects at all. This one gives it hosts that
can only be read through the IPMI manager and poller, and a BMC to read them
from: ipmi_sim, from OpenIPMI's lanserv, started beforehand with
ipmi_sim/run_ipmi_sim.sh on Linux or under WSL. The simulator is not started
from here because it does not run on Windows, where this script does.

What is checked, by name (see --only):

  collects_sensor_values  a threshold sensor and a discrete one are read
  collects_over_ipmi_2_0  the same BMC read over an IPMI 2.0 (RMCP+) session,
                          which is where OpenSSL comes in: key exchange,
                          integrity and encryption of every packet
  pollers_capped          StartIPMIPollers above 1 is brought back to 1, in
                          words, and collection goes on (with --pollers > 1)
  unreachable_bmc         a BMC that never answers is reported, and the BMC
                          that does answer is still read meanwhile
  wrong_password          a BMC that refuses the login is reported
  bmc_returns             a BMC that goes away and comes back is read again,
                          without restarting the proxy (with --sim-control)
  stop_during_poll        the proxy stops cleanly while a BMC is not answering
                          (not on Windows, where a console proxy cannot be asked
                          to stop; service_stop_check.ps1 stops IPMI workers
                          there, but idle ones)

The same script runs against a Linux proxy built --with-openipmi, which tells a
defect of the Windows port from one of the test or of Zabbix itself.

Usage:
    python ipmi_check.py --bmc 172.20.0.2:9001 [--exe bin/win64/zabbix_proxy.exe]
"""
import argparse
import os
import re
import shlex
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import proxy_selftest as ps  # noqa: E402

ITEM_TYPE_IPMI = 12
INTERFACE_TYPE_IPMI = 3
IPMI_AUTHTYPE_DEFAULT, IPMI_AUTHTYPE_RMCP_PLUS, IPMI_PRIVILEGE_USER = -1, 6, 2
ITEM_STATE_NOTSUPPORTED = 1
INTERFACE_AVAILABLE_FALSE = 2

BMC_USER, BMC_PASSWORD = "zbx", "zbxpass123"

# hostid, interfaceid, host name
GOOD, UNREACHABLE, WRONG_PASSWORD, RMCP_PLUS = 1, 2, 3, 4
HOSTS = {GOOD: (11001, 21001, "ipmi-host"),
         UNREACHABLE: (11002, 21002, "ipmi-unreachable"),
         WRONG_PASSWORD: (11003, 21003, "ipmi-wrong-password"),
         RMCP_PLUS: (11004, 21004, "ipmi-host-2-0")}

TEMP, FAN, DEAD, REFUSED, TEMP_2_0 = 31001, 31002, 31003, 31004, 31005

ITEMS = [
    {"itemid": TEMP, "host": GOOD, "key": "ipmi.temp", "sensor": "Temp1",
     "value_type": ps.ITEM_VALUE_TYPE_FLOAT},
    {"itemid": FAN, "host": GOOD, "key": "ipmi.fan", "sensor": "Fan1",
     "value_type": ps.ITEM_VALUE_TYPE_UINT64},
    {"itemid": DEAD, "host": UNREACHABLE, "key": "ipmi.temp", "sensor": "Temp1",
     "value_type": ps.ITEM_VALUE_TYPE_FLOAT},
    {"itemid": REFUSED, "host": WRONG_PASSWORD, "key": "ipmi.temp", "sensor": "Temp1",
     "value_type": ps.ITEM_VALUE_TYPE_FLOAT},
    {"itemid": TEMP_2_0, "host": RMCP_PLUS, "key": "ipmi.temp", "sensor": "Temp1",
     "value_type": ps.ITEM_VALUE_TYPE_FLOAT},
]

CASES = ("collects_sensor_values", "collects_over_ipmi_2_0", "pollers_capped", "unreachable_bmc",
         "wrong_password", "bmc_returns", "stop_during_poll")

CAP_MESSAGE = "StartIPMIPollers is limited to 1 in this build: using 1 instead of {n}"


def build_config(schema, bmc_host, bmc_port, silent_port, hosts):
    """The configuration for the IPMI hosts numbered in hosts."""
    s = schema
    items = [i for i in ITEMS if i["host"] in hosts]

    # the companions a proxy insists on whenever hosts are sent, even empty
    config = {name: s.table(name, []) for name in
              ("host_inventory", "interface_snmp", "item_parameter", "hosts_templates",
               "hostmacro", "item_preproc")}

    config["item_rtdata"] = s.table("item_rtdata", [{"itemid": i["itemid"]} for i in items])

    passwords = {GOOD: BMC_PASSWORD, UNREACHABLE: BMC_PASSWORD, WRONG_PASSWORD: "wrong",
                 RMCP_PLUS: BMC_PASSWORD}
    # the default lets OpenIPMI settle on a session type with the BMC; one host
    # insists on IPMI 2.0
    authtype = {h: IPMI_AUTHTYPE_DEFAULT for h in HOSTS}
    authtype[RMCP_PLUS] = IPMI_AUTHTYPE_RMCP_PLUS
    config["hosts"] = s.table("hosts", [
        {"hostid": HOSTS[h][0], "host": HOSTS[h][2], "name": HOSTS[h][2], "status": 0,
         "ipmi_authtype": authtype[h], "ipmi_privilege": IPMI_PRIVILEGE_USER,
         "ipmi_username": BMC_USER, "ipmi_password": passwords[h]}
        for h in hosts])

    # silent_port is a socket this script holds and never reads: requests sent
    # there are lost without a word, the way they are to a BMC that is down
    address = {GOOD: (bmc_host, bmc_port), UNREACHABLE: ("127.0.0.1", silent_port),
               WRONG_PASSWORD: (bmc_host, bmc_port), RMCP_PLUS: (bmc_host, bmc_port)}
    config["interface"] = s.table("interface", [
        {"interfaceid": HOSTS[h][1], "hostid": HOSTS[h][0], "main": 1,
         "type": INTERFACE_TYPE_IPMI, "useip": 1, "ip": address[h][0], "dns": "",
         "port": str(address[h][1]), "available": 0}
        for h in hosts])

    config["items"] = s.table("items", [
        {"itemid": i["itemid"], "hostid": HOSTS[i["host"]][0], "type": ITEM_TYPE_IPMI,
         "key_": i["key"], "ipmi_sensor": i["sensor"], "delay": "5s", "status": 0,
         "value_type": i["value_type"], "history": "1d", "timeout": "3s",
         "interfaceid": HOSTS[i["host"]][1]}
        for i in items])

    return config


class Session(ps.Session):
    """What the proxy reports: values, items it gave up on, interfaces it lost."""

    def __init__(self, config):
        checks = [{"itemid": i["itemid"], "key": f"{HOSTS[i['host']][2]}:{i['key']}"}
                  for i in ITEMS]
        super().__init__(config, checks)
        self.errors = {i["itemid"]: [] for i in ITEMS}
        self.unavailable = {}

    def on_data(self, message):
        with self.lock:
            self.datas += 1
            for entry in message.get("history data", []):
                itemid = int(entry.get("itemid", 0))
                if itemid not in self.values:
                    continue
                # A failure reaches the server in one of three ways, depending on
                # how OpenIPMI reported it: the item marked not supported, the
                # interface marked unavailable (below), or, for a BMC that never
                # answers, the error text sent where the value should be. Every
                # item here is numeric, so text is that third case.
                if int(entry.get("state", 0)) == ITEM_STATE_NOTSUPPORTED:
                    self.errors[itemid].append(str(entry.get("value", "")))
                    print(f"<- {self.keys[itemid]} not supported: {entry.get('value')}", flush=True)
                elif not ps.is_number(entry.get("value")):
                    self.errors[itemid].append(str(entry.get("value", "")))
                    print(f"<- {self.keys[itemid]} failed: {entry.get('value')}", flush=True)
                else:
                    self.values[itemid].append(entry.get("value"))
                    print(f"<- {self.keys[itemid]} = {entry.get('value')}", flush=True)
            for entry in message.get("interface availability", []):
                if int(entry.get("available", 0)) == INTERFACE_AVAILABLE_FALSE:
                    interfaceid = int(entry.get("interfaceid", 0))
                    self.unavailable[interfaceid] = str(entry.get("error", ""))
                    print(f"<- interface {interfaceid} unavailable: {entry.get('error')}", flush=True)
        return {"response": "success", "upload": "enabled"}

    def count(self, itemid):
        with self.lock:
            return len(self.values[itemid])

    def last(self, itemid):
        with self.lock:
            return self.values[itemid][-1] if self.values[itemid] else None

    def trouble(self, host):
        """Why the proxy says it cannot read this host, or None if it has not said."""
        with self.lock:
            for i in ITEMS:
                if i["host"] == host and self.errors[i["itemid"]]:
                    return self.errors[i["itemid"]][-1]
            return self.unavailable.get(HOSTS[host][1])


def wait_for(predicate, timeout, proxy):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if predicate():
            return True
        if proxy.poll() is not None:
            return False
        time.sleep(0.5)
    return predicate()


class Run:
    def __init__(self, args, session, proxy, log):
        self.args, self.session, self.proxy, self.log = args, session, proxy, log
        self.results = []

    def record(self, name, problem):
        self.results.append((name, problem))
        print(f"  {'FAIL' if problem else 'ok':4s}  {name}" + (f": {problem}" if problem else ""),
              flush=True)

    def skip(self, name, why):
        print(f"  skip  {name}: {why}", flush=True)

    def log_text(self):
        return self.log.read_text(encoding="utf-8", errors="replace") if self.log.is_file() else ""

    # ------------------------------------------------------------ the cases

    def collects_sensor_values(self):
        s = self.session
        got = wait_for(lambda: s.count(TEMP) and s.count(FAN), self.args.timeout, self.proxy)
        if not got:
            missing = [k for i, k in ((TEMP, "ipmi.temp"), (FAN, "ipmi.fan")) if not s.count(i)]
            reason = s.trouble(GOOD)
            return f"nothing collected for {', '.join(missing)}" + (f" ({reason})" if reason else "")
        temp, fan = s.last(TEMP), s.last(FAN)
        if not ps.is_number(temp) or float(temp) != 40:
            return f"ipmi.temp is {temp!r}, wanted exactly 40"
        if not ps.is_number(fan) or float(fan) != 2:
            return f"ipmi.fan is {fan!r}, wanted exactly 2 (state 1 set)"
        return None

    def collects_over_ipmi_2_0(self):
        s = self.session
        if not wait_for(lambda: s.count(TEMP_2_0), self.args.timeout, self.proxy):
            reason = s.trouble(RMCP_PLUS)
            return "nothing collected over RMCP+" + (f" ({reason})" if reason else "")
        temp = s.last(TEMP_2_0)
        if not ps.is_number(temp) or float(temp) != 40:
            return f"ipmi.temp is {temp!r}, wanted exactly 40"
        return None

    def pollers_capped(self):
        text = self.log_text()
        message = CAP_MESSAGE.format(n=self.args.pollers)
        if message not in text:
            return f"the log does not say {message!r}"
        if not re.search(r"started \[ipmi poller #1\]", text):
            return "no IPMI poller was started"
        if re.search(r"started \[ipmi poller #2\]", text):
            return "a second IPMI poller was started all the same"
        before = self.session.count(TEMP)
        if not wait_for(lambda: self.session.count(TEMP) > before, 60, self.proxy):
            return "ipmi.temp stopped arriving"
        return None

    def _reported(self, host, what):
        s = self.session
        if not wait_for(lambda: s.trouble(host) is not None, self.args.timeout, self.proxy):
            return f"the proxy never said it cannot read {what}"
        if not s.trouble(host).strip():
            return f"{what} was reported without a reason"
        return None

    def unreachable_bmc(self):
        problem = self._reported(UNREACHABLE, "a BMC that does not answer")
        if problem:
            return problem
        # One host timing out must not starve the others. The poller does wait
        # on it, so this does not ask for the full rate: three more values in
        # ninety seconds, of an item due every five.
        before = self.session.count(TEMP)
        if not wait_for(lambda: self.session.count(TEMP) >= before + 3, 90, self.proxy):
            got = self.session.count(TEMP) - before
            return f"only {got} values of the reachable BMC in 90 seconds meanwhile"
        return None

    def wrong_password(self):
        problem = self._reported(WRONG_PASSWORD, "a BMC that refuses the login")
        if problem:
            return problem
        if self.proxy.poll() is not None:
            return f"the proxy exited with code {self.proxy.returncode}"
        return None

    def bmc_returns(self):
        control = shlex.split(self.args.sim_control, posix=(os.name != "nt"))
        s = self.session

        subprocess.run(control + ["stop"], check=True, timeout=60)
        print("  simulator stopped, for 30 seconds", flush=True)
        time.sleep(30)
        try:
            if self.proxy.poll() is not None:
                return f"the proxy exited with code {self.proxy.returncode} while the BMC was away"
        finally:
            subprocess.run(control + ["start"], check=True, timeout=60)
        print("  simulator started again", flush=True)

        # only what arrives from here on counts as the BMC being read again
        time.sleep(2)
        before = s.count(TEMP)
        if not wait_for(lambda: s.count(TEMP) > before, 120, self.proxy):
            return "ipmi.temp did not come back within 120 seconds"
        return None

    def stop_during_poll(self):
        # the unreachable host keeps the poller in a request the whole time
        self.proxy.send_signal(signal.SIGTERM)
        try:
            self.proxy.wait(timeout=30)
        except subprocess.TimeoutExpired:
            return "still running 30 seconds after being asked to stop"
        tail = self.log_text().strip().splitlines()[-1:]
        if not tail or "Zabbix Proxy stopped." not in tail[0]:
            return f"the log does not end with the stop message: {tail[0][-120:] if tail else 'empty'}"
        return None


def main():
    here = Path(__file__).resolve()
    repo = here.parents[3]
    default_exe = (repo / "bin" / "win64" / "zabbix_proxy.exe" if os.name == "nt"
                   else repo / "src" / "zabbix_proxy" / "zabbix_proxy")

    p = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    p.add_argument("--exe", default=str(default_exe))
    p.add_argument("--schema", default=str(repo / "create" / "src" / "schema.tmpl"))
    p.add_argument("--bmc", required=True, help="host:port of the simulated BMC")
    p.add_argument("--timeout", type=int, default=120, help="seconds to wait for each thing expected")
    p.add_argument("--pollers", type=int, default=1, help="StartIPMIPollers to configure")
    p.add_argument("--sim-control", help="command that takes 'stop' or 'start' and does that to the "
                                         "simulator, for example: sh ipmi_sim/run_ipmi_sim.sh")
    p.add_argument("--server-port", type=int, default=10062)
    p.add_argument("--trapper-port", type=int, default=10052)
    p.add_argument("--debug-level", type=int, default=3)
    p.add_argument("--only", help="comma separated case names")
    p.add_argument("--keep", action="store_true", help="leave the work directory behind")
    args = p.parse_args()

    exe = Path(args.exe)
    if not exe.is_file():
        print(f"no proxy binary at {exe}", file=sys.stderr)
        return 2

    bmc_host, _, bmc_port = args.bmc.rpartition(":")
    if not bmc_host or not bmc_port.isdigit():
        print(f"--bmc wants host:port, not {args.bmc!r}", file=sys.stderr)
        return 2

    wanted = [w.strip() for w in args.only.split(",")] if args.only else list(CASES)
    unknown = [w for w in wanted if w not in CASES]
    if unknown:
        print(f"no such case: {', '.join(unknown)} (there are: {', '.join(CASES)})", file=sys.stderr)
        return 2

    # a host is only configured when a case needs it: one that never answers
    # keeps the poller waiting, and that must not blur the plain collection
    hosts = [GOOD]
    if "collects_over_ipmi_2_0" in wanted:
        hosts.append(RMCP_PLUS)
    if "unreachable_bmc" in wanted or "stop_during_poll" in wanted:
        hosts.append(UNREACHABLE)
    if "wrong_password" in wanted:
        hosts.append(WRONG_PASSWORD)

    workdir = Path(tempfile.mkdtemp(prefix="zbx_ipmi_"))
    conf = workdir / "zabbix_proxy.conf"
    conf.write_text(ps.CONFIG.format(server_port=args.server_port,
                                     trapper_port=args.trapper_port,
                                     debug_level=args.debug_level,
                                     workdir=workdir.as_posix())
                    + f"StartIPMIPollers={args.pollers}\n", encoding="ascii")
    log = workdir / "zabbix_proxy.log"

    silent = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    silent.bind(("127.0.0.1", 0))

    schema = ps.Schema(args.schema)
    session = Session(build_config(schema, bmc_host, int(bmc_port), silent.getsockname()[1], hosts))

    proxy, run, console = None, None, None
    try:
        with ps.Server(("127.0.0.1", args.server_port), ps.Handler) as srv:
            srv.session = session
            threading.Thread(target=srv.serve_forever, daemon=True).start()
            print(f"stand-in server on 127.0.0.1:{args.server_port}, BMC at {args.bmc}", flush=True)

            console = open(workdir / "console.log", "wb")
            proxy = subprocess.Popen([str(exe), "-f", "-c", str(conf)],
                                     stdout=console, stderr=subprocess.STDOUT)
            print(f"proxy started, pid {proxy.pid}\n", flush=True)

            run = Run(args, session, proxy, log)
            for name in CASES:
                if name not in wanted:
                    continue
                if name == "pollers_capped" and args.pollers < 2:
                    run.skip(name, "needs --pollers above 1")
                elif name == "bmc_returns" and not args.sim_control:
                    run.skip(name, "needs --sim-control")
                elif name == "stop_during_poll" and os.name == "nt":
                    run.skip(name, "a console proxy cannot be asked to stop on Windows")
                elif proxy.poll() is not None and name != "stop_during_poll":
                    run.record(name, f"the proxy had exited with code {proxy.returncode}")
                else:
                    run.record(name, getattr(run, name)())

            srv.shutdown()
    finally:
        if proxy is not None and proxy.poll() is None:
            proxy.terminate()
            try:
                proxy.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proxy.kill()
        if console is not None:
            console.close()
        silent.close()

    failed = [name for name, problem in run.results if problem] if run else ["start"]
    print(f"\nconfig requests: {session.configs}   data requests: {session.datas}", flush=True)
    if failed:
        print(f"{len(failed)} of {len(run.results) if run else 1} cases failed: {', '.join(failed)}",
              flush=True)
    else:
        print(f"all {len(run.results)} cases passed", flush=True)

    if failed:
        console_log = workdir / "console.log"
        if console_log.is_file() and console_log.stat().st_size:
            print("\nwhat the proxy wrote to its console:", flush=True)
            for line in console_log.read_text(encoding="utf-8", errors="replace").splitlines()[:60]:
                print("  " + line[:220], flush=True)
        if log.is_file():
            lines = log.read_text(encoding="utf-8", errors="replace").splitlines()
            hits = [l for l in lines if re.search(r"ipmi|cannot |failed|unsupported|Sanitizer", l, re.I)]
            if hits:
                print(f"\nwhat {log.name} says about it:", flush=True)
                for line in list(dict.fromkeys(hits))[:30]:
                    print("  " + line[:220], flush=True)
            print(f"\nlast lines of {log.name}:", flush=True)
            for line in lines[-15:]:
                print("  " + line[:220], flush=True)

    if args.keep:
        print(f"\nwork directory kept at {workdir}", flush=True)
    else:
        shutil.rmtree(workdir, ignore_errors=True)

    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
