# Wait for a new boot if ADB is already online.
param([ValidateSet('waitboot', 'current')][string]$Mode = 'waitboot')

$ErrorActionPreference = 'Stop'
$collector = Join-Path $PSScriptRoot 'capture-boot.py'
$collectorArgs = @()
if ($Mode -eq 'waitboot') { $collectorArgs += '--wait-for-reboot' }
if (Get-Command py -CommandType Application -ErrorAction SilentlyContinue) {
    & py -3 $collector @collectorArgs @args
} elseif (Get-Command python -CommandType Application -ErrorAction SilentlyContinue) {
    & python $collector @collectorArgs @args
} else {
    & python3 $collector @collectorArgs @args
}
exit $LASTEXITCODE
