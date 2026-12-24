"""Stop a running proxy the ordinary way, many times over, and read what each stop left.

service_stop_check.ps1 stops the proxy as a service, which needs an elevated
prompt and so is run by the build and seldom by hand. The same shutdown runs
when a proxy started in a console gets Ctrl+C, and that needs nothing: this
starts the proxy in a console of its own, sends it Ctrl+C from a helper
process attached to that console, and does it again.

Again, because what goes wrong at a stop is a race: the workers are threads,
the main thread frees what they use, and a stop that ends a thread too early
or frees a block twice gets away with it most of the time.

Every stop has to:

  * end the process with status 0, within the time allowed;
  * run the whole shutdown, down to "Zabbix Proxy stopped";
  * have the supervisor say it stopped, before that: its units (preprocessing
    manager, configuration syncer) are threads only it can stop and wait for;
  * leave no exception in the log and no minidump beside it.

Usage:
    python console_stop_check.py --exe bin/win64/zabbix_proxy.exe [--rounds 10] [--extra-config "StartIPMIPollers=1"]
"""
import argparse
import ctypes
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

CONFIG = """\
ProxyMode=0
Server=127.0.0.1:{server_port}
Hostname=win-proxy-stopcheck
ListenPort={trapper_port}
ListenIP=127.0.0.1
DBName={workdir}/proxy.db
SocketDir={workdir}
LogType=file
LogFile={workdir}/zabbix_proxy.log
LogFileSize=0
DebugLevel=3
StartPreprocessors=4
"""

# Ctrl+C reaches the processes of one console. The helper leaves the console it was given, joins the proxy's,
# makes itself deaf to the event and raises it.
CTRL_C = """
import ctypes, sys, time
k = ctypes.windll.kernel32
k.FreeConsole()
if not k.AttachConsole(int(sys.argv[1])):
    sys.exit(3)
k.SetConsoleCtrlHandler(None, 1)
if not k.GenerateConsoleCtrlEvent(0, 0):
    sys.exit(4)
time.sleep(0.5)
"""

CREATE_NEW_CONSOLE = 0x00000010
STARTED = "started [supervisor #1]"
STOPPED = "Zabbix Proxy stopped. Zabbix"
SUPERVISOR_STOPPED = "[supervisor #1] stopped"


def wait_for(path, text, timeout):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if path.is_file() and text in path.read_text(encoding="utf-8", errors="replace"):
            return True
        time.sleep(0.2)
    return False


def stuck_report(exe, conf, proxy, log):
    """What a proxy that does not stop is doing: whether it heard the request, and where its threads are."""
    text = log.read_text(encoding="utf-8", errors="replace") if log.is_file() else ""
    said = [f"Ctrl+C was {'received' if 'Got signal' in text else 'NOT received'} by the proxy"]
    tail = [line.strip()[:200] for line in text.splitlines()[-25:]]
    try:
        report = subprocess.run([str(exe), "-c", str(conf), "-R", f"thread_report={proxy.pid}"],
                                capture_output=True, text=True, timeout=60).stdout.splitlines()
    except (OSError, subprocess.TimeoutExpired) as e:
        report = [f"no thread report: {e}"]
    print("  --- last lines of the log of the proxy that did not stop:", flush=True)
    for line in tail:
        print(f"      {line}", flush=True)
    print("  --- its threads:", flush=True)
    for line in report[:400]:
        print(f"      {line[:200]}", flush=True)
    return said


def one_round(exe, conf, workdir, uptime, stop_timeout):
    """Start, let it run, stop it. Returns the list of what was wrong with the stop."""
    log = workdir / "zabbix_proxy.log"
    for leftover in list(workdir.glob("*.dmp")) + [log]:
        leftover.unlink(missing_ok=True)

    # A process told to ignore Ctrl+C hands that down to its children, and a test is often started by one
    # that was (a build runner, a shell in the background). The proxy has to be born listening.
    ctypes.windll.kernel32.SetConsoleCtrlHandler(None, 0)

    startup = subprocess.STARTUPINFO()
    startup.dwFlags |= subprocess.STARTF_USESHOWWINDOW
    startup.wShowWindow = 0  # the console is needed, not its window
    proxy = subprocess.Popen([str(exe), "-f", "-c", str(conf)], creationflags=CREATE_NEW_CONSOLE,
                             startupinfo=startup, stdout=open(workdir / "console.log", "ab"),
                             stderr=subprocess.STDOUT)
    wrong = []
    try:
        if not wait_for(log, STARTED, 60):
            return ["the proxy did not start"]
        time.sleep(uptime)
        if proxy.poll() is not None:
            return [f"the proxy exited by itself with status {proxy.returncode:#x}"]

        helper = subprocess.run([sys.executable, "-c", CTRL_C, str(proxy.pid)],
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        if 0 != helper.returncode:
            return [f"Ctrl+C could not be sent (helper status {helper.returncode})"]
        asked = time.monotonic()
        try:
            proxy.wait(timeout=stop_timeout)
        except subprocess.TimeoutExpired:
            return [f"still running {stop_timeout} s after Ctrl+C"] + stuck_report(exe, conf, proxy, log)
        took = time.monotonic() - asked
    finally:
        if proxy.poll() is None:
            proxy.kill()
            proxy.wait()

    text = log.read_text(encoding="utf-8", errors="replace") if log.is_file() else ""
    if 0 != proxy.returncode:
        wrong.append(f"exit status {proxy.returncode & 0xffffffff:#x}")
    if STOPPED not in text:
        wrong.append("the shutdown did not reach 'Zabbix Proxy stopped'")
    at = text.find(SUPERVISOR_STOPPED)
    if 0 > at:
        wrong.append("the supervisor never said it stopped")
    elif STOPPED in text and at > text.find(STOPPED):
        wrong.append("the supervisor said it stopped after the proxy did")
    for line in text.splitlines():
        if "Unhandled exception" in line or "terminated unexpectedly" in line:
            wrong.append(line.strip()[:160])
            break
    dumps = [f.name for f in workdir.glob("*.dmp")]
    if dumps:
        wrong.append(f"minidump written: {', '.join(dumps)}")
    return wrong or [f"ok {took:.1f} s"]


def main():
    here = Path(__file__).resolve()
    repo = here.parents[3]
    p = argparse.ArgumentParser()
    p.add_argument("--exe", default=str(repo / "bin" / "win64" / "zabbix_proxy.exe"))
    p.add_argument("--rounds", type=int, default=10)
    p.add_argument("--uptime", type=float, default=3.0, help="seconds the proxy runs before it is stopped")
    p.add_argument("--stop-timeout", type=int, default=60)
    p.add_argument("--extra-config", action="append", default=[], help="a line added to the configuration")
    p.add_argument("--server-port", type=int, default=10066)
    p.add_argument("--trapper-port", type=int, default=10057)
    p.add_argument("--keep", action="store_true")
    args = p.parse_args()

    exe = Path(args.exe)
    if not exe.is_file():
        print(f"no proxy binary at {exe}", file=sys.stderr)
        return 2

    workdir = Path(tempfile.mkdtemp(prefix="zbx_stop_"))
    conf = workdir / "zabbix_proxy.conf"
    conf.write_text(CONFIG.format(server_port=args.server_port, trapper_port=args.trapper_port,
                                  workdir=workdir.as_posix()) + "\n".join(args.extra_config) + "\n",
                    encoding="ascii")

    print(f"console stop: {args.rounds} stops by Ctrl+C", flush=True)
    failed = 0
    for n in range(1, args.rounds + 1):
        result = one_round(exe, conf, workdir, args.uptime, args.stop_timeout)
        ok = 1 == len(result) and result[0].startswith("ok ")
        print(f"  {'ok  ' if ok else 'FAIL'}  stop {n:2d}: {'; '.join(result)[3 if ok else 0:]}", flush=True)
        if not ok:
            failed += 1
            shutil.copy(workdir / "zabbix_proxy.log", workdir / f"failed_stop_{n}.log")

    print()
    if failed:
        print(f"  FAIL  {failed} of {args.rounds} stops went wrong; logs kept at {workdir}")
        return 1
    print(f"  ok    all {args.rounds} stops were clean")
    if args.keep:
        print(f"work directory kept at {workdir}")
    else:
        shutil.rmtree(workdir, ignore_errors=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
