"""Keep several VMware collectors busy at once, against a simulated vCenter.

The collectors are threads of one process here, and what they kept as file
scope state was shared between them: with two collectors and two vCenters the
event log code corrupted its string pool and the proxy died within minutes.
The defaults are the load under which a proxy without the fix ended with a
corrupted heap in under three minutes, every time it was tried; with two
collectors and eight services it sometimes lasted the whole run.
A single collector never shows it, and neither does a vCenter where nothing
happens, so this drives the case that does:

  * several services at once (one vCenter read under several accounts is as
    many services to the proxy), so every collector has work at the same time;
  * the event log of each, while virtual machines are powered off and on to
    keep new events coming;
  * the shortest collection interval the proxy accepts;
  * a vCenter that takes its time to answer, as real ones do: a collector is
    then inside a collection for most of the run, and so are the others.

The vCenter is vcsim, from VMware's govmomi; govc, from the same release, is
what flips the power. Neither is started from a package: pass where they are.

What is held against the run: every service is read (version, inventory
discovery), events arrive for every service, and the proxy is still there at
the end with no exception in its log and no minidump beside it.

Usage:
    python vmware_check.py --vcsim path/to/vcsim.exe --govc path/to/govc.exe
        [--exe bin/win64/zabbix_proxy.exe] [--collectors 6] [--services 24] [--minutes 6]
"""
import argparse
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import proxy_selftest as st  # noqa: E402

ITEM_TYPE_SIMPLE = 3
VALUE_STR, VALUE_LOG, VALUE_TEXT = 1, 2, 4

CONFIG = st.CONFIG + """\
StartVMwareCollectors={collectors}
VMwareFrequency=10
VMwarePerfFrequency=10
VMwareTimeout=10
VMwareCacheSize=64M
StartPollers=4
StartPollersUnreachable=1
StartPingers=1
StartHTTPPollers=0
StartDiscoverers=0
"""

# key, value type, what it shows
KEYS = (("vmware.version[{url}]", VALUE_STR, "version"),
        ("vmware.fullname[{url}]", VALUE_STR, "fullname"),
        ("vmware.hv.discovery[{url}]", VALUE_TEXT, "hv"),
        ("vmware.vm.discovery[{url}]", VALUE_TEXT, "vm"),
        ("vmware.cluster.discovery[{url}]", VALUE_TEXT, "cluster"),
        ("vmware.datastore.discovery[{url}]", VALUE_TEXT, "datastore"),
        ("vmware.eventlog[{url},skip]", VALUE_LOG, "eventlog"))


def build_config(schema, url, services):
    s = schema
    host_rows, item_rows, rt_rows, checks = [], [], [], {}
    for n in range(1, services + 1):
        hostid = 41000 + n
        host_rows.append({"hostid": hostid, "host": f"vcenter-{n}", "name": f"vcenter-{n}", "status": 0})
        for k, (key, vtype, what) in enumerate(KEYS):
            itemid = 42000 + n * 10 + k
            # a different account is a different service to the proxy, with its own data and event log
            item_rows.append({"itemid": itemid, "hostid": hostid, "type": ITEM_TYPE_SIMPLE,
                              "key_": key.format(url=url), "params": "", "delay": "5s", "status": 0,
                              "value_type": vtype, "history": "1d", "timeout": "10s",
                              "username": f"account{n}", "password": "secret", "interfaceid": None})
            rt_rows.append({"itemid": itemid})
            checks[itemid] = {"service": n, "what": what}

    config = {name: s.table(name, []) for name in
              ("host_inventory", "interface", "interface_snmp", "item_parameter", "hosts_templates",
               "hostmacro", "item_preproc")}
    config["hosts"] = s.table("hosts", host_rows)
    config["items"] = s.table("items", item_rows)
    config["item_rtdata"] = s.table("item_rtdata", rt_rows)
    return config, checks


class Session(st.Session):
    def __init__(self, config, checks):
        self.config = config
        self.revision = 1
        self.served = 0
        self.values = {itemid: [] for itemid in checks}
        self.errors = {itemid: [] for itemid in checks}
        self.configs = 0
        self.datas = 0
        self.lock = threading.Lock()

    def on_config(self, message):
        with self.lock:
            self.configs += 1
            revision, config = self.revision, self.config
        if int(message.get("config_revision", 0)) >= revision:
            return {"config_revision": revision}
        return {"config_revision": revision, "full_sync": 1, "data": config}

    def on_data(self, message):
        with self.lock:
            self.datas += 1
            for entry in message.get("history data", []):
                itemid = int(entry.get("itemid", 0))
                if itemid not in self.values:
                    continue
                if int(entry.get("state", 0)):
                    self.errors[itemid].append(str(entry.get("value")))
                else:
                    self.values[itemid].append(str(entry.get("value")))
        return {"response": "success", "upload": "enabled"}


def flip_power(govc, env, stop, counter, flippers):
    """Power virtual machines off and on for as long as the run lasts: every flip is events."""
    listed = subprocess.run([govc, "find", "/", "-type", "m"], env=env, capture_output=True, text=True)
    vms = [line.strip() for line in listed.stdout.splitlines() if line.strip()]
    if not vms:
        counter["error"] = f"no virtual machine found: {listed.stderr.strip()[:200]}"
        return

    def flip(mine):
        on = True
        while not stop.is_set():
            r = subprocess.run([govc, "vm.power", "-off" if on else "-on"] + mine, env=env, capture_output=True)
            counter["flips"] += len(mine) if 0 == r.returncode else 0
            on = not on
            stop.wait(0.5)

    share = max(1, len(vms) // flippers)
    for k in range(flippers):
        threading.Thread(target=flip, args=(vms[k * share:(k + 1) * share],), daemon=True).start()


TROUBLE = re.compile(r"Unhandled exception|exception code|One child process died|Got signal|"
                     r"cannot allocate|out of memory|minidump written", re.IGNORECASE)


def main():
    here = Path(__file__).resolve()
    repo = here.parents[3]
    p = argparse.ArgumentParser()
    p.add_argument("--exe", default=str(repo / "bin" / "win64" / "zabbix_proxy.exe"))
    p.add_argument("--schema", default=str(repo / "create" / "src" / "schema.tmpl"))
    p.add_argument("--vcsim", required=True)
    p.add_argument("--govc", required=True)
    p.add_argument("--collectors", type=int, default=6)
    p.add_argument("--services", type=int, default=24)
    p.add_argument("--minutes", type=int, default=6)
    p.add_argument("--vms", type=int, default=40, help="virtual machines per resource pool of the vCenter")
    p.add_argument("--flippers", type=int, default=2, help="how many govc run at once")
    p.add_argument("--delay", type=int, default=20, help="milliseconds the vCenter takes to answer a call")
    p.add_argument("--vcsim-port", type=int, default=8989)
    p.add_argument("--server-port", type=int, default=10064)
    p.add_argument("--trapper-port", type=int, default=10054)
    p.add_argument("--keep", action="store_true")
    args = p.parse_args()

    exe = Path(args.exe)
    for f in (exe, Path(args.vcsim), Path(args.govc)):
        if not f.is_file():
            print(f"nothing at {f}", file=sys.stderr)
            return 2

    workdir = Path(tempfile.mkdtemp(prefix="zbx_vmware_"))
    conf = workdir / "zabbix_proxy.conf"
    conf.write_text(CONFIG.format(server_port=args.server_port, trapper_port=args.trapper_port,
                                  debug_level=3, workdir=workdir.as_posix(), collectors=args.collectors),
                    encoding="ascii")

    url = f"https://127.0.0.1:{args.vcsim_port}/sdk"
    config, checks = build_config(st.Schema(args.schema), url, args.services)
    session = Session(config, checks)

    print(f"vmware: {args.services} services on one simulated vCenter, "
          f"StartVMwareCollectors={args.collectors}, {args.minutes} min", flush=True)

    env = dict(os.environ, GOVC_URL=f"https://flipper:secret@127.0.0.1:{args.vcsim_port}/sdk", GOVC_INSECURE="1")
    for name in ("HTTP_PROXY", "HTTPS_PROXY", "http_proxy", "https_proxy"):
        env.pop(name, None)  # the simulator is on this machine

    vcsim = subprocess.Popen([args.vcsim, "-l", f"127.0.0.1:{args.vcsim_port}", "-host", "3", "-vm", str(args.vms),
                              "-delay", str(args.delay), "-delay-jitter", "0.5"],
                             stdout=open(workdir / "vcsim.log", "wb"), stderr=subprocess.STDOUT, env=env)
    proxy, died = None, None
    stop, counter = threading.Event(), {"flips": 0}
    try:
        # a large inventory takes the simulator a while to build
        deadline = time.monotonic() + 120
        while True:
            if vcsim.poll() is not None:
                print(f"vcsim exited with code {vcsim.returncode}, see {workdir / 'vcsim.log'}")
                return 2
            try:
                socket.create_connection(("127.0.0.1", args.vcsim_port), timeout=1).close()
                break
            except OSError:
                if time.monotonic() > deadline:
                    print("vcsim does not listen")
                    return 2
                time.sleep(1)
        threading.Thread(target=flip_power, args=(args.govc, env, stop, counter, args.flippers), daemon=True).start()

        with st.Server(("127.0.0.1", args.server_port), st.Handler) as srv:
            srv.session = session
            threading.Thread(target=srv.serve_forever, daemon=True).start()
            proxy = subprocess.Popen([str(exe), "-f", "-c", str(conf)], env=env,
                                     stdout=open(workdir / "console.log", "wb"), stderr=subprocess.STDOUT)
            started = time.monotonic()
            shown = 0
            while time.monotonic() - started < args.minutes * 60:
                if proxy.poll() is not None:
                    died = proxy.returncode
                    print(f"proxy exited after {time.monotonic() - started:.0f} s with code {died:#x}", flush=True)
                    break
                elapsed = int(time.monotonic() - started)
                if elapsed >= shown + 60:
                    shown = elapsed
                    with session.lock:
                        events = sum(len(session.values[i]) for i, c in checks.items() if "eventlog" == c["what"])
                    print(f"  {elapsed:4d} s  {events} events received, {counter['flips']} power changes", flush=True)
                time.sleep(1)
            time.sleep(2)
            srv.shutdown()
    finally:
        stop.set()
        for process in (proxy, vcsim):
            if process is not None and process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=15)
                except subprocess.TimeoutExpired:
                    process.kill()

    failures = []
    if died is not None:
        failures.append(f"the proxy exited with code {died:#x} during the run")
    if "error" in counter:
        failures.append(counter["error"])

    print()
    for n in range(1, args.services + 1):
        mine = {c["what"]: i for i, c in checks.items() if c["service"] == n}
        version = session.values[mine["version"]]
        discovered = [w for w in ("hv", "vm", "cluster", "datastore")
                      if any(len(v) > 2 for v in session.values[mine[w]])]
        events = len(session.values[mine["eventlog"]])
        errors = sorted({e for w, i in mine.items() for e in session.errors[i]})
        ok = bool(version) and 4 == len(discovered) and events > 0
        print(f"  {'ok  ' if ok else 'FAIL'}  vcenter-{n}: version {version[-1] if version else 'none'}, "
              f"discovery of {', '.join(discovered) or 'nothing'}, {events} events")
        for e in errors[:3]:
            print(f"          {e[:160]}")
        if not ok:
            failures.append(f"vcenter-{n} was not read in full")

    log = workdir / "zabbix_proxy.log"
    trouble = [line for line in log.read_text(encoding="utf-8", errors="replace").splitlines()
               if TROUBLE.search(line)] if log.is_file() else ["no log was written"]
    dumps = [f.name for f in workdir.rglob("*.dmp")]
    print(f"  {'ok  ' if not trouble else 'FAIL'}  nothing alarming in the log")
    for line in trouble[:12]:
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
        print(f"  ok    vmware check passed, {counter['flips']} power changes made")

    if args.keep or failures:
        print(f"\nwork directory kept at {workdir}")
    else:
        shutil.rmtree(workdir, ignore_errors=True)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
