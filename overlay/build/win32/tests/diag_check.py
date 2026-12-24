"""Prove that a proxy in trouble says what happened to it.

A proxy that works needs none of this, which is why it has to be tested on
purpose: the first time anyone reads a crash report or asks a hung proxy what
its threads are doing must not also be the first time that code runs.

Three things are driven against a running proxy, from the outside, the way an
operator would:

  * `-R thread_report=<pid>` names the threads and shows where each one is;
  * `-R minidump=<pid>` writes a minidump beside the log;
  * a thread is started in the proxy at an address nothing is mapped at. No
    __try block surrounds it, as none surrounds a thread a library starts, so
    this is the crash that used to end the proxy without a word. The log must
    name the exception and the thread, and a minidump must be there.

No server is needed: a proxy with nobody to talk to still runs every worker.

Usage:
    python diag_check.py --exe bin/win64/zabbix_proxy.exe [--artifacts DIR]
"""
import argparse
import ctypes
import shutil
import subprocess
import sys
import tempfile
import time
from ctypes import wintypes
from pathlib import Path

CONFIG = """\
ProxyMode=0
Server=127.0.0.1:{server_port}
Hostname=win-proxy-diagcheck
ListenPort={trapper_port}
ListenIP=127.0.0.1
DBName={workdir}/proxy.db
SocketDir={workdir}
LogType=file
LogFile={workdir}/zabbix_proxy.log
LogFileSize=0
DebugLevel=3
"""

PROCESS_ALL_ACCESS = 0x1F0FFF
STATUS_ACCESS_VIOLATION = 0xC0000005


class Report:
    def __init__(self):
        self.failures = 0

    def note(self, ok, what, detail=""):
        print(f"  {'ok  ' if ok else 'FAIL'}  {what}{': ' + detail if detail and not ok else ''}", flush=True)
        if not ok:
            self.failures += 1
        return ok


def read_log(workdir):
    log = workdir / "zabbix_proxy.log"
    return log.read_text(encoding="utf-8", errors="replace") if log.is_file() else ""


def is_minidump(path):
    with open(path, "rb") as f:
        return f.read(4) == b"MDMP"


def dumps(workdir, reason):
    return sorted(workdir.glob(f"zabbix_proxy_*_{reason}.dmp"))


def wait_for_workers(proxy, workdir, timeout):
    """The workers announce themselves in the log; wait until the last kinds have."""
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if proxy.poll() is not None:
            return False
        text = read_log(workdir)
        if "[trapper #1]" in text and "[history syncer #1]" in text:
            return True
        time.sleep(0.5)
    return False


def check_thread_report(report, exe, conf, pid, has_symbols):
    print("\nthread report, from a separate process:", flush=True)
    done = subprocess.run([str(exe), "-c", str(conf), "-R", f"thread_report={pid}"],
                          capture_output=True, text=True, timeout=120)
    out = done.stdout
    report.note(0 == done.returncode, "the report is produced",
                (done.stderr.strip().splitlines() or ["no output"])[0][:200])

    for name in ("main", "trapper #1", "history syncer #1"):
        report.note(f"[{name}]" in out, f"thread \"{name}\" is named in it")

    report.note("[unnamed]" not in out or out.count("[unnamed]") < out.count("\nthread ") // 2,
                "most threads carry a name",
                f"{out.count('[unnamed]')} of {out.count(chr(10) + 'thread ')} unnamed")

    report.note("  #0 " in out, "stacks are walked")

    if has_symbols:
        report.note("zabbix_proxy!" in out, "frames resolve to function names")
    else:
        print("  note  no .pdb beside the binary, frames are addresses", flush=True)

    return out


def check_minidump(report, exe, conf, pid, workdir):
    print("\nminidump on request:", flush=True)
    done = subprocess.run([str(exe), "-c", str(conf), "-R", f"minidump={pid}"],
                          capture_output=True, text=True, timeout=180)
    report.note(0 == done.returncode and "minidump written to" in done.stdout, "the request succeeds",
                (done.stderr.strip().splitlines() or [done.stdout.strip()[:200] or "no output"])[0][:200])

    found = dumps(workdir, "request")
    if report.note(1 == len(found), "one file is written beside the log", f"{len(found)} found"):
        report.note(is_minidump(found[0]), "it is a minidump")
        print(f"        {found[0].name}, {found[0].stat().st_size // 1024} KiB", flush=True)


def crash(pid):
    """Start a thread in the proxy at address 1, where nothing is mapped."""
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.OpenProcess.restype = wintypes.HANDLE
    k32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
    k32.CreateRemoteThread.restype = wintypes.HANDLE
    k32.CreateRemoteThread.argtypes = [wintypes.HANDLE, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p,
                                       ctypes.c_void_p, wintypes.DWORD, ctypes.c_void_p]
    k32.CloseHandle.argtypes = [wintypes.HANDLE]

    process = k32.OpenProcess(PROCESS_ALL_ACCESS, False, pid)
    if not process:
        raise OSError(ctypes.get_last_error(), "OpenProcess failed")

    thread = k32.CreateRemoteThread(process, None, 0, ctypes.c_void_p(1), None, 0, None)
    error = ctypes.get_last_error()
    k32.CloseHandle(process)

    if not thread:
        raise OSError(error, "CreateRemoteThread failed")
    k32.CloseHandle(thread)


def check_crash(report, proxy, workdir):
    print("\na crash in a thread nothing guards:", flush=True)
    crash(proxy.pid)

    try:
        proxy.wait(timeout=180)
    except subprocess.TimeoutExpired:
        report.note(False, "the proxy exits", "still running three minutes after the fault")
        return

    code = proxy.returncode & 0xFFFFFFFF
    report.note(0 != code, "the proxy exits with a failure status", f"exit code {code:#x}")
    print(f"        exit code {code:#x}", flush=True)

    text = read_log(workdir)
    report.note("Unhandled exception" in text and f"{STATUS_ACCESS_VIOLATION:x}" in text.lower(),
                "the log names the exception")
    report.note("the exception is in thread" in text, "the log names the thread")
    report.note("=== Backtrace: ===" in text, "the log carries a backtrace")
    report.note("minidump written to" in text, "the log says where the minidump is",
                next((l.split("]", 1)[-1].strip() for l in text.splitlines() if "no minidump" in l),
                     "no line about a minidump at all"))

    found = dumps(workdir, "crash")
    if report.note(1 == len(found), "one crash minidump is beside the log", f"{len(found)} found"):
        report.note(is_minidump(found[0]), "it is a minidump")
        print(f"        {found[0].name}, {found[0].stat().st_size // 1024} KiB", flush=True)


def main():
    repo = Path(__file__).resolve().parents[3]

    p = argparse.ArgumentParser()
    p.add_argument("--exe", default=str(repo / "bin" / "win64" / "zabbix_proxy.exe"))
    p.add_argument("--server-port", type=int, default=10062)
    p.add_argument("--trapper-port", type=int, default=10052)
    p.add_argument("--timeout", type=int, default=120)
    p.add_argument("--artifacts", help="directory the log and the minidumps are copied to when a check fails")
    args = p.parse_args()

    exe = Path(args.exe)
    if not exe.is_file():
        print(f"no proxy binary at {exe}", file=sys.stderr)
        return 2

    workdir = Path(tempfile.mkdtemp(prefix="zbx_diagcheck_"))
    conf = workdir / "zabbix_proxy.conf"
    conf.write_text(CONFIG.format(server_port=args.server_port, trapper_port=args.trapper_port,
                                  workdir=workdir.as_posix()), encoding="ascii")

    report = Report()
    console = open(workdir / "console.log", "wb")
    proxy = subprocess.Popen([str(exe), "-f", "-c", str(conf)], stdout=console, stderr=subprocess.STDOUT)
    print(f"proxy started, pid {proxy.pid}", flush=True)

    try:
        if report.note(wait_for_workers(proxy, workdir, args.timeout), "the workers start",
                       "the proxy exited" if proxy.poll() is not None else "not within the timeout"):
            report.note("minidumps go to" in read_log(workdir), "the log says where minidumps go")
            check_thread_report(report, exe, conf, proxy.pid, exe.with_suffix(".pdb").is_file())
            check_minidump(report, exe, conf, proxy.pid, workdir)
            if proxy.poll() is None:
                check_crash(report, proxy, workdir)
            else:
                report.note(False, "the proxy survives being looked at", f"exit code {proxy.returncode}")
    finally:
        if proxy.poll() is None:
            proxy.kill()
            proxy.wait(timeout=30)
        console.close()

    if report.failures:
        print(f"\n{report.failures} check(s) failed", flush=True)
        text = read_log(workdir).splitlines()
        print("\nlast lines of zabbix_proxy.log:", flush=True)
        for line in text[-40:]:
            print("  " + line[:220], flush=True)
        console_text = (workdir / "console.log").read_text(encoding="utf-8", errors="replace").strip()
        if console_text:
            print("\nwhat the proxy wrote to its console:", flush=True)
            for line in console_text.splitlines()[:40]:
                print("  " + line[:220], flush=True)
        if args.artifacts:
            target = Path(args.artifacts)
            target.mkdir(parents=True, exist_ok=True)
            for f in list(workdir.glob("*.dmp")) + list(workdir.glob("*.log")):
                shutil.copy2(f, target / f.name)
            print(f"\nlog and minidumps copied to {target}", flush=True)
    else:
        print("\nevery diagnostic check passed", flush=True)

    shutil.rmtree(workdir, ignore_errors=True)

    return 1 if report.failures else 0


if __name__ == "__main__":
    sys.exit(main())
