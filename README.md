# Zabbix proxy for Windows

**A native Windows build of the Zabbix proxy, packaged as an MSI.**

Zabbix ships its proxy for Linux only. If the site you need to monitor has a
Windows server and nothing else, you have been choosing between a Linux VM you
must now maintain, WSL, or no proxy at all. This project builds the official
Zabbix proxy source for Windows, as a regular Windows service.

[![Build](../../actions/workflows/build.yml/badge.svg)](../../actions/workflows/build.yml)

> Unofficial community build. Not affiliated with or endorsed by Zabbix SIA.
> "Zabbix" is a trademark of Zabbix SIA.

## Quick start

Download the MSI from the [latest release](../../releases/latest), then from an
elevated prompt:

```powershell
msiexec /i zabbix_proxy-8.0.1-x64.msi SERVER=zabbix.example.com HOSTNAME=proxy-site-a /qn
Start-Service "Zabbix Proxy"
```

Declare `proxy-site-a` as an active proxy on your Zabbix server, assign hosts
to it, done. The configuration lands in `%ProgramFiles%\Zabbix Proxy`, the log
and the SQLite buffer in `%ProgramData%\Zabbix Proxy`. Upgrades keep your edited
`zabbix_proxy.conf`.

The binary is not code-signed yet: check it against `SHA256SUMS` in the release.

## When it misbehaves

The proxy is one process whose workers are threads, so it carries its own
diagnostics. From an elevated prompt, in `%ProgramFiles%\Zabbix Proxy`:

```powershell
.\zabbix_proxy.exe -c zabbix_proxy.conf -R thread_report   # who each thread is, where it is; works on a hung proxy
.\zabbix_proxy.exe -c zabbix_proxy.conf -R minidump        # a dump beside the log
.\zabbix_proxy_support.ps1                                 # one zip to attach to an issue
```

A crash writes the exception, the thread and a backtrace to the log and leaves
a minidump in `%ProgramData%\Zabbix Proxy`. Each release ships the matching
symbols as `zabbix_proxy-<version>-x64-symbols.zip`. The operator guide has the
details under "When the proxy itself is the problem".

## Supported Zabbix series

One branch per Zabbix series, each with its own pinned version, overlay and
patches. Releases are tagged on the branch of their series.

| Series | Branch | Releases | Notes |
|---|---|---|---|
| 8.0 (LTS) | `main` | [v8.0.x](../../releases?q=v8.0&expanded=true) | current line |
| 7.4 | `7.4` | [v7.4.x](../../releases?q=v7.4&expanded=true) | maintenance until Zabbix ends 7.4 support |

A `port-<series>` branch carries the work on the next series until its final
release, then merges into `main`. The proxy version must match the server
major version (a 7.4 server takes a 7.4 proxy); pick the series accordingly.

## What works

| Feature | Status |
|---|---|
| Active and passive proxy, SQLite buffer | Yes |
| Zabbix agent checks, simple checks, trapper, HTTP agent | Yes |
| ICMP ping (native Windows ICMP API, no fping, no elevation) | Yes |
| SNMP v1 / v2c / v3 authPriv (SHA + AES) | Yes, numeric OIDs (no MIBs shipped) |
| SNMP traps (bundled `snmptrapd` service) | Yes |
| SSH, ODBC, LDAP checks | Yes |
| Preprocessing, including JavaScript | Yes |
| Runtime control (`-R config_cache_reload`, log levels) | Yes |
| Crash reports: named threads, backtrace in the log, minidump | Yes |
| Thread report and minidump of a running or hung proxy (`-R thread_report`, `-R minidump`) | Yes |
| VMware monitoring | Built, not yet tested against a live vCenter |
| IPMI (OpenIPMI, IPMI 1.5 and 2.0 over LAN) | Yes, one IPMI poller; tested against the OpenIPMI simulator, not yet against real hardware |

Tested in CI on Windows Server 2022 and 2025: install, service start and stop,
upgrade, end-to-end collection against a stand-in server, a deliberate crash
that must leave a report and a minidump, and the full proxy under
AddressSanitizer.

The operator guide, with every log message the port can emit, is in
[`overlay/build/win32/OPERATING_proxy`](overlay/build/win32/OPERATING_proxy).

## How it works

The proxy source is upstream Zabbix, unchanged except where Windows needs it.
On Unix the proxy forks one process per worker; here each worker is a thread
of a single process. That one decision drives most of the port:

- shared memory becomes ordinary heap memory, and locks map onto Windows
  synchronisation primitives;
- the internal IPC moves from Unix sockets to loopback TCP;
- ICMP ping talks to the Windows ICMP driver instead of fping;
- the SQLite buffer runs in WAL mode so the syncer threads do not block each
  other.

## Repository layout

This repository does not copy the Zabbix source. Like a Linux distribution
package, it holds the pinned upstream version and the changes on top of it:

```
UPSTREAM_VERSION   Zabbix release this port applies to
overlay/           files the port adds (Windows code, nmake files, MSI, tests)
patches/           changes to upstream files, one patch per topic, in `series` order
scripts/
  prepare.sh       upstream tag + overlay + patches -> ./zabbix
  prepare.ps1      the same, from PowerShell (uses Git for Windows' bash)
  refresh-patches.sh   turn edits made in ./zabbix back into overlay/ and patches/
  rebase.sh        carry the port onto another Zabbix release, three-way, with a report
.github/workflows/ build, test, package, release
```

Read `patches/` to see exactly what the port changes in Zabbix.

## Building

```bash
scripts/prepare.sh        # ./zabbix: the pinned Zabbix release with the port applied
```

Then follow [`overlay/build/win32/README_proxy`](overlay/build/win32/README_proxy)
(Visual Studio Build Tools, vcpkg, nmake, WiX). The CI workflow is the
reference build and runs the same steps.

## Contributing and maintaining

Work in the prepared tree, then fold the changes back:

```bash
scripts/prepare.sh
# edit, build, test in ./zabbix
scripts/refresh-patches.sh
git diff patches/ overlay/    # review, commit
```

A change to an upstream file goes to the patch that already owns that file.
A file no patch owns goes to `patches/9999-unsorted.patch` until you move it.

Moving to a new Zabbix release: `scripts/rebase.sh <version>` applies every
patch three-way and lists the conflicts. Resolve them in `./zabbix`, write the
version to `UPSTREAM_VERSION`, run `refresh-patches.sh`. A weekly workflow
(`upstream-watch.yml`) runs the same check for every series branch against the
newest release of its series, and for `main` against the next series too, so a
breaking upstream change shows up before release day.

Releases: on the branch of the series, push a tag `v<zabbix version>-<n>`
(for example `v8.0.1-1` on `main`, `v7.4.17-1` on `7.4`); the tag must match
the branch's `UPSTREAM_VERSION`. CI publishes the MSI once every job passes.
Only a release from `main` is marked as the latest one.

Issues and pull requests are welcome, especially test reports from real
deployments (VMware, large SNMP fleets, many hosts per proxy).

## License

AGPL-3.0, like Zabbix itself. See [LICENSE](LICENSE).
