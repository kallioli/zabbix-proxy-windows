"""Push the ICMP pingers far past an ordinary population and hold them there.

pinger_load_check.py answers "what does a realistic population cost". This one
asks what breaks when there is much more of it, for long enough to show: the
pingers are threads sharing one process, every call to the driver allocates an
event and a reply buffer per target, and a proxy in production runs them for
months. So the population is several hundred hosts on several pingers, with
everything a real one has mixed in:

  * three update intervals (10 s, 30 s, 1 m), so calls overlap between pingers;
  * default item parameters and explicit ones (count, interval, size, timeout);
  * addresses that answer, addresses that never do, IPv6, a name to resolve
    and a name that does not resolve;
  * a change of configuration half way: hosts that answered stop answering and
    the other way round, while the pingers are busy.

What is held against the run:

  * every value is the right one for the state its host was in;
  * no check is lost and none is late, on any item, for the whole run;
  * the proxy's handles, threads and private memory do not grow;
  * the pingers stay under the busy limit;
  * the proxy is still there at the end, with no exception in its log and no
    minidump beside it.

Usage:
    python pinger_stress_check.py --exe bin/win64/zabbix_proxy.exe
        [--hosts 240] [--dead-percent 10] [--pingers 4] [--minutes 8]
"""
import argparse
import ctypes
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time
from datetime import datetime
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import proxy_selftest as st  # noqa: E402

ITEM_TYPE_SIMPLE, ITEM_TYPE_INTERNAL = 3, 5
VALUE_FLOAT, VALUE_UINT64 = 0, 3

BUSY_AVG = "zabbix[process,icmp pinger,avg,busy]"
BUSY_ITEMID = 80001

DELAYS = (10, 30, 60)
EXPLICIT = ",5,200,120,800"  # count, interval ms, size, timeout ms

CONFIG = st.CONFIG + """\
StartPingers={pingers}
StartPollers=1
StartPollersUnreachable=1
StartHTTPPollers=0
StartDiscoverers=0
StartDBSyncers=2
StartPreprocessors=2
"""

# how long after a new configuration was handed over a value may still describe the old one:
# the syncer has to apply it and a call already in the driver has to come back
CHURN_GRACE = 20


def plan_hosts(hosts, dead_percent, ipv6):
    """What each host is, before and after the change of configuration."""
    plan = []
    dead = max(1, hosts * dead_percent // 100)
    for i in range(1, hosts + 1):
        h = {"n": i, "delay": DELAYS[i % 3], "explicit": 0 == i % 4, "kind": "v4"}
        h["up"] = (True, True)
        plan.append(h)
    # the last `dead` hosts never answer; half of them come back at the change
    for k, h in enumerate(plan[-dead:]):
        h["up"] = (False, 0 == k % 2)
    # as many of the first hosts stop answering at the change
    for h in plan[4:4 + max(1, dead // 2)]:
        h["up"] = (True, False)
    # the special cases keep their state for the whole run
    plan[0]["kind"], plan[1]["kind"] = "name", "name"
    plan[2]["kind"], plan[2]["up"] = "noname", (False, False)
    if ipv6:
        plan[3]["kind"] = "v6"
    return plan


def address(h, phase):
    n = h["n"]
    if "name" == h["kind"]:
        return {"useip": 0, "ip": "", "dns": "localhost"}
    if "noname" == h["kind"]:
        return {"useip": 0, "ip": "", "dns": "no-such-host.invalid"}
    if "v6" == h["kind"]:
        return {"useip": 1, "ip": "::1", "dns": ""}
    if h["up"][phase]:
        return {"useip": 1, "ip": f"127.0.{n // 250}.{n % 250 + 1}", "dns": ""}
    return {"useip": 1, "ip": f"192.0.2.{n % 250 + 1}", "dns": ""}  # TEST-NET-1, routed nowhere


def build_config(schema, plan, phase):
    s = schema
    host_rows, iface_rows, item_rows, rt_rows = [], [], [], []
    checks = {}
    for h in plan:
        n = h["n"]
        hostid, interfaceid = 50000 + n, 60000 + n * 7
        host_rows.append({"hostid": hostid, "host": f"icmp-{n:03d}", "name": f"icmp-{n:03d}", "status": 0})
        row = {"interfaceid": interfaceid, "hostid": hostid, "main": 1, "type": 1,
               "port": "10050", "available": 1}
        row.update(address(h, phase))
        iface_rows.append(row)
        p = EXPLICIT if h["explicit"] else ""
        keys = (("icmpping", f"icmpping[{p}]" if p else "icmpping", VALUE_UINT64),
                ("icmppingloss", f"icmppingloss[{p}]" if p else "icmppingloss", VALUE_FLOAT),
                ("icmppingsec", f"icmppingsec[{p}]" if p else "icmppingsec", VALUE_FLOAT))
        for k, (kind, key, vtype) in enumerate(keys):
            itemid = 100000 + n * 10 + k
            item_rows.append({"itemid": itemid, "hostid": hostid, "type": ITEM_TYPE_SIMPLE,
                              "key_": key, "params": "", "delay": f"{h['delay']}s", "status": 0,
                              "value_type": vtype, "history": "1d", "timeout": "3s",
                              "interfaceid": interfaceid})
            rt_rows.append({"itemid": itemid})
            checks[itemid] = {"kind": kind, "host": h}

    item_rows.append({"itemid": BUSY_ITEMID, "hostid": 50001, "type": ITEM_TYPE_INTERNAL,
                      "key_": BUSY_AVG, "params": "", "delay": "1m", "status": 0,
                      "value_type": VALUE_FLOAT, "history": "1d", "timeout": "3s",
                      "interfaceid": None})
    rt_rows.append({"itemid": BUSY_ITEMID})

    config = {name: s.table(name, []) for name in
              ("host_inventory", "interface_snmp", "item_parameter", "hosts_templates",
               "hostmacro", "item_preproc")}
    config["hosts"] = s.table("hosts", host_rows)
    config["interface"] = s.table("interface", iface_rows)
    config["items"] = s.table("items", item_rows)
    config["item_rtdata"] = s.table("item_rtdata", rt_rows)
    return config, checks


class StressSession(st.Session):
    """Keeps every value with its clock; says when each configuration was handed over."""

    def __init__(self, config, checks):
        self.config = config
        self.revision = 1
        self.served = 0
        self.served_at = {}
        self.values = {itemid: [] for itemid in checks}
        self.values[BUSY_ITEMID] = []
        self.configs = 0
        self.datas = 0
        self.lock = threading.Lock()

    def on_config(self, message):
        with self.lock:
            self.configs += 1
            revision, config = self.revision, self.config
        if int(message.get("config_revision", 0)) >= revision:
            return {"config_revision": revision}
        with self.lock:
            self.served = revision
            self.served_at.setdefault(revision, time.time())
        return {"config_revision": revision, "full_sync": 1, "data": config}

    def change(self, config):
        with self.lock:
            self.config = config
            self.revision += 1

    def on_data(self, message):
        with self.lock:
            self.datas += 1
            for entry in message.get("history data", []):
                itemid = int(entry.get("itemid", 0))
                if itemid in self.values:
                    state = int(entry.get("state", 0))
                    self.values[itemid].append((int(entry.get("clock", 0)), state, entry.get("value")))
        return {"response": "success", "upload": "enabled"}


# ---------------------------------------------------------- what the process holds

class Counters(ctypes.Structure):
    _fields_ = [("cb", ctypes.c_ulong), ("PageFaultCount", ctypes.c_ulong),
                ("PeakWorkingSetSize", ctypes.c_size_t), ("WorkingSetSize", ctypes.c_size_t),
                ("QuotaPeakPagedPoolUsage", ctypes.c_size_t), ("QuotaPagedPoolUsage", ctypes.c_size_t),
                ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t), ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
                ("PagefileUsage", ctypes.c_size_t), ("PeakPagefileUsage", ctypes.c_size_t),
                ("PrivateUsage", ctypes.c_size_t)]


class ThreadEntry(ctypes.Structure):
    _fields_ = [("dwSize", ctypes.c_ulong), ("cntUsage", ctypes.c_ulong), ("th32ThreadID", ctypes.c_ulong),
                ("th32OwnerProcessID", ctypes.c_ulong), ("tpBasePri", ctypes.c_long),
                ("tpDeltaPri", ctypes.c_long), ("dwFlags", ctypes.c_ulong)]


def count_threads(pid):
    k32 = ctypes.windll.kernel32
    k32.CreateToolhelp32Snapshot.restype = ctypes.c_void_p
    snap = k32.CreateToolhelp32Snapshot(0x00000004, 0)  # TH32CS_SNAPTHREAD
    if snap in (None, ctypes.c_void_p(-1).value):
        return None
    entry, n = ThreadEntry(), 0
    entry.dwSize = ctypes.sizeof(ThreadEntry)
    ok = k32.Thread32First(ctypes.c_void_p(snap), ctypes.byref(entry))
    while ok:
        if entry.th32OwnerProcessID == pid:
            n += 1
        ok = k32.Thread32Next(ctypes.c_void_p(snap), ctypes.byref(entry))
    k32.CloseHandle(ctypes.c_void_p(snap))
    return n


def sample(proxy):
    """(handles, threads, private bytes) of the proxy, or None where that cannot be asked."""
    if "nt" != os.name:
        return None
    k32 = ctypes.windll.kernel32
    handle = ctypes.c_void_p(int(proxy._handle))
    handles = ctypes.c_ulong(0)
    if not k32.GetProcessHandleCount(handle, ctypes.byref(handles)):
        return None
    counters = Counters()
    counters.cb = ctypes.sizeof(Counters)
    if not k32.K32GetProcessMemoryInfo(handle, ctypes.byref(counters), counters.cb):
        return None
    return handles.value, count_threads(proxy.pid), counters.PrivateUsage


# ------------------------------------------------------------------- the verdict

def window(values, start, end):
    return [v for v in values if start <= v[0] < end]


def judge_values(checks, session, t_first, t_change, t_changed, t_end, failures):
    """Right value for the state of the host, nothing lost, nothing late."""
    wrong, lost, late, unsupported = [], [], [], 0
    loopback_loss, loopback_n = 0, 0
    counts = {"up": 0, "down": 0}
    for itemid, c in checks.items():
        h, kind = c["host"], c["kind"]
        delay = h["delay"]
        name = f"icmp-{h['n']:03d} {kind}"
        got = sorted(session.values[itemid])
        unsupported += sum(1 for v in got if v[1])

        # the windows in which the state of the host is not in doubt
        if h["up"][0] == h["up"][1]:
            spans = [(t_first, t_end, h["up"][0])]
        else:
            spans = [(t_first, t_change, h["up"][0]), (t_changed + CHURN_GRACE + delay, t_end, h["up"][1])]

        for start, end, up in spans:
            if end - start < 3 * delay:
                continue
            vals = window(got, start, end)
            want = int((end - start) / delay) - 2
            if len(vals) < want:
                lost.append(f"{name}: {len(vals)} values in {end - start:.0f} s, wanted at least {want}")
            clocks = [v[0] for v in vals]
            gaps = [b - a for a, b in zip(clocks, clocks[1:])]
            if gaps and max(gaps) > 2 * delay + 5:
                late.append(f"{name}: {max(gaps)} s between two values of a {delay} s item")
            if "noname" == h["kind"]:
                # a name that does not resolve is an error or a host that is down, never one that is up
                if "icmpping" == kind and any(0 == v[1] and 1 == float(v[2]) for v in vals):
                    wrong.append(f"{name}: a name that does not resolve was reported up")
                continue
            for clock, state, value in vals:
                if state:
                    wrong.append(f"{name}: not supported: {value}")
                    break
                x = float(value)
                counts["up" if up else "down"] += 1
                if "icmpping" == kind and x != (1 if up else 0):
                    wrong.append(f"{name}: {x:g} while the host was {'up' if up else 'down'}")
                    break
                if "icmppingloss" == kind:
                    if not up and 100 != x:
                        wrong.append(f"{name}: loss {x:g} % on a host that never answers")
                        break
                    if up:
                        loopback_n += 1
                        loopback_loss += 1 if x > 0 else 0
                if "icmppingsec" == kind and up and not 0 < x < 0.5:
                    wrong.append(f"{name}: {x:g} s to a loopback address")
                    break

    print(f"\nvalues judged: {counts['up']} from hosts that answer, {counts['down']} from hosts that do not, "
          f"{unsupported} not supported")
    for title, found in (("wrong values", wrong), ("lost checks", lost), ("late checks", late)):
        print(f"  {'ok  ' if not found else 'FAIL'}  {title}: {len(found)}")
        for line in found[:8]:
            print(f"          {line}")
        if found:
            failures.append(f"{len(found)} {title}")
    # one packet in a few thousand may be dropped by a machine under load; a pattern may not
    if loopback_n:
        share = 100.0 * loopback_loss / loopback_n
        ok = share <= 0.5
        print(f"  {'ok  ' if ok else 'FAIL'}  loss reported on loopback: {loopback_loss} of {loopback_n} "
              f"samples ({share:.2f} %)")
        if not ok:
            failures.append(f"loss on loopback in {share:.2f} % of the samples")


def judge_resources(samples, failures):
    """Compare the first and the last third of what was held once the proxy had settled."""
    settled = [s for s in samples if s[0] >= 90]
    if len(settled) < 12:
        print("\nresources: too few samples to judge")
        return
    third = len(settled) // 3
    first, last = settled[:third], settled[-third:]
    mb = 1024.0 * 1024.0

    def med(xs):
        return sorted(xs)[len(xs) // 2]

    h0, h1 = min(s[1] for s in first), min(s[1] for s in last)
    # the system adds and retires pool threads of its own; a leak is a level that moves, not one sample
    t0, t1 = med([s[2] for s in first]), med([s[2] for s in last])
    m0, m1 = med([s[3] for s in first]), med([s[3] for s in last])
    print(f"\nresources, first third against last third of {len(settled)} samples:")
    for ok, text, what in (
            (h1 <= h0 + 16, f"handles {h0} -> {h1} (peak {max(s[1] for s in settled)})", "handles grow"),
            (t1 <= t0 + 2, f"threads {t0} -> {t1}", "threads grow"),
            (m1 <= m0 + 24 * mb, f"private memory {m0 / mb:.1f} -> {m1 / mb:.1f} MiB", "memory grows")):
        print(f"  {'ok  ' if ok else 'FAIL'}  {text}")
        if not ok:
            failures.append(what)


TROUBLE = re.compile(r"Unhandled exception|exception code|One child process died|Got signal|"
                     r"cannot allocate|out of memory|minidump written", re.IGNORECASE)


def main():
    here = Path(__file__).resolve()
    repo = here.parents[3]
    p = argparse.ArgumentParser()
    p.add_argument("--exe", default=str(repo / "bin" / "win64" / "zabbix_proxy.exe"))
    p.add_argument("--schema", default=str(repo / "create" / "src" / "schema.tmpl"))
    p.add_argument("--hosts", type=int, default=240)
    p.add_argument("--dead-percent", type=int, default=10, help="share of the hosts that never answer")
    p.add_argument("--pingers", type=int, default=4)
    p.add_argument("--minutes", type=int, default=8, help="how long to let it run")
    p.add_argument("--busy-limit", type=float, default=50.0, help="pinger busy percentage not to exceed")
    p.add_argument("--no-ipv6", action="store_true", help="leave the IPv6 loopback host out")
    p.add_argument("--server-port", type=int, default=10063)
    p.add_argument("--trapper-port", type=int, default=10053)
    p.add_argument("--keep", action="store_true")
    args = p.parse_args()

    exe = Path(args.exe)
    if not exe.is_file():
        print(f"no proxy binary at {exe}", file=sys.stderr)
        return 2

    workdir = Path(tempfile.mkdtemp(prefix="zbx_pingstress_"))
    conf = workdir / "zabbix_proxy.conf"
    conf.write_text(CONFIG.format(server_port=args.server_port, trapper_port=args.trapper_port,
                                  debug_level=3, workdir=workdir.as_posix(), pingers=args.pingers),
                    encoding="ascii")

    schema = st.Schema(args.schema)
    plan = plan_hosts(args.hosts, args.dead_percent, not args.no_ipv6)
    config, checks = build_config(schema, plan, 0)
    session = StressSession(config, checks)
    flips = sum(1 for h in plan if h["up"][0] != h["up"][1])
    per_minute = sum(3 * 60 // h["delay"] for h in plan)

    print(f"pinger stress: {args.hosts} hosts, {sum(1 for h in plan if not h['up'][0])} unreachable, "
          f"{flips} changing state half way, {per_minute} ICMP values a minute, "
          f"StartPingers={args.pingers}, {args.minutes} min", flush=True)

    proxy, samples, died = None, [], None
    t_change = t_end = None
    try:
        with st.Server(("127.0.0.1", args.server_port), st.Handler) as srv:
            srv.session = session
            threading.Thread(target=srv.serve_forever, daemon=True).start()
            console = open(workdir / "console.log", "wb")
            proxy = subprocess.Popen([str(exe), "-f", "-c", str(conf)],
                                     stdout=console, stderr=subprocess.STDOUT)
            started = time.monotonic()
            total = args.minutes * 60
            next_sample = 0
            while time.monotonic() - started < total:
                elapsed = time.monotonic() - started
                if proxy.poll() is not None:
                    died = proxy.returncode
                    print(f"proxy exited after {elapsed:.0f} s with code {died}", flush=True)
                    break
                if t_change is None and elapsed >= total / 2:
                    t_change = time.time()
                    session.change(build_config(schema, plan, 1)[0])
                    print(f"  {elapsed:5.0f} s  configuration changed: {flips} hosts swap state", flush=True)
                if elapsed >= next_sample:
                    next_sample += 5
                    s = sample(proxy)
                    if s is not None:
                        samples.append((elapsed,) + s)
                        if 0 == len(samples) % 12:
                            print(f"  {elapsed:5.0f} s  handles {s[0]}, threads {s[1]}, "
                                  f"private {s[2] / 1048576.0:.1f} MiB", flush=True)
                time.sleep(0.5)
            t_end = time.time()
            time.sleep(3)  # let the data sender hand over what the last checks produced
            srv.shutdown()
    finally:
        if proxy is not None and proxy.poll() is None:
            proxy.terminate()
            try:
                proxy.wait(timeout=15)
            except subprocess.TimeoutExpired:
                proxy.kill()

    failures = []
    if died is not None:
        failures.append(f"the proxy exited with code {died} during the run")

    # ------------------------------------------------- values
    all_clocks = [v[0] for itemid in checks for v in session.values[itemid]]
    t_changed = session.served_at.get(2)
    if not all_clocks:
        failures.append("no ICMP value came back at all")
    elif t_change is None or t_changed is None:
        failures.append("the changed configuration was never asked for")
    else:
        # judging starts once every interval has had the time to come round once
        t_first = min(all_clocks) + max(DELAYS)
        judge_values(checks, session, t_first, t_change - 1, t_changed, t_end - 2, failures)

    # ------------------------------------------------- what the proxy says of its pingers
    busy = [float(v[2]) for v in session.values[BUSY_ITEMID] if not v[1]]
    settled = busy[2:]
    if settled:
        peak = max(settled)
        ok = peak < args.busy_limit
        print(f"\n  {'ok  ' if ok else 'FAIL'}  pinger busy: average {sum(settled) / len(settled):.1f} %, "
              f"highest minute {peak:.1f} % (limit {args.busy_limit:.0f} %) on {args.pingers} pingers")
        if not ok:
            failures.append(f"pingers {peak:.1f} % busy")
    else:
        failures.append("no busy figure came back after the warm-up")

    # ------------------------------------------------- what the process held
    judge_resources(samples, failures)

    # ------------------------------------------------- what it left behind
    log = workdir / "zabbix_proxy.log"
    trouble = [line for line in log.read_text(encoding="utf-8", errors="replace").splitlines()
               if TROUBLE.search(line)] if log.is_file() else ["no log was written"]
    dumps = [f.name for f in workdir.rglob("*.dmp")]
    print()
    print(f"  {'ok  ' if not trouble else 'FAIL'}  nothing alarming in the log")
    for line in trouble[:10]:
        print(f"          {line}")
    print(f"  {'ok  ' if not dumps else 'FAIL'}  no minidump written{': ' + ', '.join(dumps) if dumps else ''}")
    if trouble:
        failures.append(f"{len(trouble)} alarming lines in the log")
    if dumps:
        failures.append("a minidump was written")

    print()
    for line in failures:
        print(f"  FAIL  {line}")
    if not failures:
        print(f"  ok    {datetime.now().strftime('%H:%M:%S')} pinger stress passed")

    if args.keep or failures:
        print(f"\nwork directory kept at {workdir}")
    else:
        shutil.rmtree(workdir, ignore_errors=True)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
