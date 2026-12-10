# Capture the first Android boot available over ADB.
& (Join-Path $PSScriptRoot 'capture-boot2.ps1') -Mode current @args
exit $LASTEXITCODE
