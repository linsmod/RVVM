param(
  [Parameter(Mandatory = $true)]
  [ValidateSet("stop", "restart")]
  [string]$Action
)

$ErrorActionPreference = "Stop"
# qcmd is the stable entry on PATH (deploy.py repoints it at the newest
# release); the old hardcoded dist\quickcmd.exe path goes stale on upgrade.
$Quickcmd = (Get-Command qcmd -ErrorAction Stop).Source
$ShortId = "7aec2859"
$Port = 7911

function Get-SupervisorProcess {
  $listeners = Get-NetTCPConnection -LocalPort $Port -State Listen -ErrorAction SilentlyContinue
  if (-not $listeners) { return @() }
  $found = @()
  foreach ($listener in $listeners) {
    $proc = Get-CimInstance Win32_Process -Filter "ProcessId=$($listener.OwningProcess)" -ErrorAction SilentlyContinue
    if ($proc -and $proc.CommandLine -match 'supervisor\.py' -and
        $proc.CommandLine -match '--bind\s+127\.0\.0\.1:7911') {
      $found += $proc
    } elseif ($proc) {
      throw "port $Port is owned by pid $($proc.ProcessId) ($($proc.Name)), not supervisor; refusing to kill it"
    }
  }
  return $found
}

$targets = Get-SupervisorProcess
foreach ($proc in $targets) {
  # /T also kills every core this daemon spawned.
  & taskkill.exe /PID $proc.ProcessId /T /F 2>$null | Out-Null
}

if ($Action -eq "stop") {
  $deadline = (Get-Date).AddSeconds(10)
  while ((Get-Date) -lt $deadline -and (Get-NetTCPConnection -LocalPort $Port -State Listen -ErrorAction SilentlyContinue)) {
    Start-Sleep -Milliseconds 200
  }
  if (Get-NetTCPConnection -LocalPort $Port -State Listen -ErrorAction SilentlyContinue) {
    throw "port $Port is still listening after stop"
  }
  exit 0
}

if (-not (Test-Path $Quickcmd)) {
  throw "qcmd not found on PATH (resolved: $Quickcmd)"
}
& $Quickcmd run-job $ShortId

$deadline = (Get-Date).AddSeconds(15)
$up = $false
while ((Get-Date) -lt $deadline) {
  try {
    if ((Get-SupervisorProcess).Count -gt 0) { $up = $true; break }
  } catch {
    # A foreign owner on 7911 is a real failure, not a retry condition.
    throw
  }
  Start-Sleep -Milliseconds 300
}
if (-not $up) {
  throw "supervisor did not come back on port $Port; see quickcmd logs $ShortId"
}
