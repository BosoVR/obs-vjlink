param(
    [Parameter(Mandatory = $true)]
    [int]$ObsProcessId
)

$ErrorActionPreference = 'Stop'
$expectedPath = 'F:\obs-studio\bin\64bit\obs64.exe'
$process = Get-Process -Id $ObsProcessId -ErrorAction SilentlyContinue
if (-not $process) {
    Write-Output "OBS test process $ObsProcessId already exited"
    exit 0
}
if ($process.Path -ne $expectedPath) {
    throw "PID $ObsProcessId is not the expected OBS test executable"
}

# No /F: request normal window closure and let OBS clear its own shutdown
# sentinel. A failed graceful request does not become a forced termination.
& taskkill.exe /PID $ObsProcessId
if ($LASTEXITCODE -ne 0) {
    throw "OBS did not accept a graceful close request (PID $ObsProcessId)"
}
if (Get-Process -Id $ObsProcessId -ErrorAction SilentlyContinue) {
    try {
        Wait-Process -Id $ObsProcessId -Timeout 10 -ErrorAction Stop
    } catch {
        if (Get-Process -Id $ObsProcessId -ErrorAction SilentlyContinue) {
            throw "OBS remained active after a graceful close request (PID $ObsProcessId)"
        }
    }
}
Write-Output "OBS test process $ObsProcessId closed gracefully"
