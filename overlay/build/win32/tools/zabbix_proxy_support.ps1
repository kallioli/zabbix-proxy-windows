<#
.SYNOPSIS
    Collects what is needed to diagnose a Zabbix proxy on Windows into one zip.

.DESCRIPTION
    Run it from an elevated PowerShell on the machine the proxy runs on, while
    the problem is there if at all possible: a proxy that hangs is worth far
    more looked at hung than after a restart.

    The archive holds:
      - the thread report of the running proxy (who each thread is, where it is);
      - the proxy log and its rotated predecessor;
      - the configuration, with every secret replaced by "<redacted>";
      - the service definition, its recovery actions and its state;
      - the System and Application events about the proxy for the last days;
      - the list of minidumps beside the log, and the minidumps themselves
        with -IncludeDumps;
      - the Windows version, memory and disk space.

    A minidump holds memory of the proxy, which can include a pre-shared key or
    an SNMP community. That is why they are left out unless asked for: read
    "Minidumps" in OPERATING.txt before sending one to anybody.

.PARAMETER Config
    The configuration the proxy runs with. Defaults to the one the installer
    writes.

.PARAMETER Output
    Directory the zip is written to. Defaults to the desktop of the current user.

.PARAMETER Days
    How far back the event logs are read. Default 7.

.PARAMETER IncludeDumps
    Add the minidumps to the archive.

.PARAMETER NewDump
    Have a minidump of the running proxy written first (implies -IncludeDumps).

.EXAMPLE
    .\zabbix_proxy_support.ps1
.EXAMPLE
    .\zabbix_proxy_support.ps1 -NewDump -Output D:\tmp
#>
[CmdletBinding()]
param(
	[string]$Config = (Join-Path $PSScriptRoot 'zabbix_proxy.conf'),
	[string]$Output = [Environment]::GetFolderPath('Desktop'),
	[int]$Days = 7,
	[switch]$IncludeDumps,
	[switch]$NewDump
)

$ErrorActionPreference = 'Continue'
$service = 'Zabbix Proxy'
$exe = Join-Path $PSScriptRoot 'zabbix_proxy.exe'
$secret = '^\s*(TLSPSKIdentity|TLSPSKFile|TLSKeyFile|TLSCertFile|DBPassword|DBUser|VaultToken|VaultTLSKeyFile|SSLKeyLocation|SSLKeyPassword)\s*='

if (-not ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()
		).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
	Write-Warning 'Not elevated: the thread report and the minidump of a proxy running as a service will be missing.'
}

$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$work = Join-Path ([IO.Path]::GetTempPath()) "zabbix_proxy_support_$stamp"
New-Item -ItemType Directory -Force -Path $work | Out-Null

function Save($name, [scriptblock]$what) {
	try { & $what 2>&1 | Out-File -FilePath (Join-Path $work $name) -Encoding utf8 -Width 400 }
	catch { "failed: $_" | Out-File -FilePath (Join-Path $work $name) -Encoding utf8 }
}

function Setting($name) {
	if (-not (Test-Path -LiteralPath $Config)) { return $null }
	$line = Get-Content -LiteralPath $Config | Where-Object { $_ -match "^\s*$name\s*=" } | Select-Object -Last 1
	if ($line) { return ($line -split '=', 2)[1].Trim() }
	return $null
}

# First, and before anything that takes time: the state of a proxy in trouble
# is what cannot be had later.
if (Test-Path -LiteralPath $exe) {
	Save 'thread_report.txt' { & $exe -c $Config -R thread_report }
	if ($NewDump) {
		Save 'minidump_request.txt' { & $exe -c $Config -R minidump }
		$IncludeDumps = $true
	}
	Save 'version.txt' { & $exe -V }
} else {
	"no zabbix_proxy.exe beside this script ($exe)" | Out-File (Join-Path $work 'thread_report.txt')
}

Save 'service.txt' {
	'--- sc queryex';  sc.exe queryex $service
	'--- sc qc';       sc.exe qc $service
	'--- sc qfailure'; sc.exe qfailure $service
	'--- trap receiver'; sc.exe queryex 'Net-SNMP Trap Handler'
}

if (Test-Path -LiteralPath $Config) {
	Save 'zabbix_proxy.conf.txt' {
		Get-Content -LiteralPath $Config | ForEach-Object {
			if ($_ -match $secret) { ($_ -split '=', 2)[0] + '=<redacted>' } else { $_ }
		}
	}
} else {
	"no configuration at $Config" | Out-File (Join-Path $work 'zabbix_proxy.conf.txt')
}

$log = Setting 'LogFile'
$data = if ($log) { Split-Path -Parent $log } else { Join-Path $env:ProgramData 'Zabbix Proxy' }

foreach ($f in @($log, "$log.old")) {
	if ($f -and (Test-Path -LiteralPath $f)) { Copy-Item -LiteralPath $f -Destination $work }
}

Save 'data_directory.txt' {
	"directory: $data"
	Get-ChildItem -LiteralPath $data -Force -ErrorAction SilentlyContinue |
		Sort-Object LastWriteTime | Format-Table Mode, LastWriteTime, Length, Name -AutoSize
}

if ($IncludeDumps) {
	Get-ChildItem -LiteralPath $data -Filter 'zabbix_proxy_*.dmp' -ErrorAction SilentlyContinue |
		Copy-Item -Destination $work
}

$since = (Get-Date).AddDays(-$Days)
Save 'events_system.txt' {
	Get-WinEvent -FilterHashtable @{ LogName = 'System'; ProviderName = 'Service Control Manager'; StartTime = $since } -ErrorAction SilentlyContinue |
		Where-Object { $_.Message -match 'Zabbix Proxy|Net-SNMP' } |
		Sort-Object TimeCreated | Format-List TimeCreated, Id, LevelDisplayName, Message
}
Save 'events_application.txt' {
	Get-WinEvent -FilterHashtable @{ LogName = 'Application'; StartTime = $since } -ErrorAction SilentlyContinue |
		Where-Object { $_.Message -match 'zabbix_proxy|Zabbix Proxy' } |
		Sort-Object TimeCreated | Format-List TimeCreated, Id, ProviderName, LevelDisplayName, Message
}

Save 'system.txt' {
	$os = Get-CimInstance Win32_OperatingSystem
	"{0} {1} build {2}" -f $os.Caption, $os.Version, $os.BuildNumber
	"last boot:    {0}" -f $os.LastBootUpTime
	"memory:       {0:N0} MiB free of {1:N0} MiB" -f ($os.FreePhysicalMemory / 1KB), ($os.TotalVisibleMemorySize / 1KB)
	"processors:   {0}" -f $env:NUMBER_OF_PROCESSORS
	''
	Get-CimInstance Win32_LogicalDisk -Filter 'DriveType=3' |
		Format-Table DeviceID, @{n = 'FreeGiB'; e = { [math]::Round($_.FreeSpace / 1GB, 1) } },
			@{n = 'SizeGiB'; e = { [math]::Round($_.Size / 1GB, 1) } } -AutoSize
	Get-Process zabbix_proxy, snmptrapd -ErrorAction SilentlyContinue |
		Format-Table Id, Name, StartTime, @{n = 'WorkingSetMiB'; e = { [math]::Round($_.WorkingSet64 / 1MB) } },
			@{n = 'PrivateMiB'; e = { [math]::Round($_.PrivateMemorySize64 / 1MB) } }, @{n = 'Threads'; e = { $_.Threads.Count } }, HandleCount,
			@{n = 'CpuSeconds'; e = { [math]::Round($_.CPU) } } -AutoSize
	'--- crash dumps Windows Error Reporting keeps for the proxy'
	Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows\Windows Error Reporting\LocalDumps\zabbix_proxy.exe' -ErrorAction SilentlyContinue |
		Format-List DumpFolder, DumpCount, DumpType
}

New-Item -ItemType Directory -Force -Path $Output | Out-Null
$zip = Join-Path $Output "zabbix_proxy_support_$stamp.zip"
Compress-Archive -Path (Join-Path $work '*') -DestinationPath $zip -Force
Remove-Item -LiteralPath $work -Recurse -Force

"written: $zip"
if ($IncludeDumps) { 'It contains minidumps: they hold memory of the proxy and may hold secrets. Send it accordingly.' }
