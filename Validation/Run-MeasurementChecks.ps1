param([Parameter(Mandatory=$true)][string]$ZigPath)
$ErrorActionPreference = 'Stop'
$applicationPath = Join-Path $PSScriptRoot '..\Firmware\Application'
$binaryPath = Join-Path $env:TEMP ('washer-measurement-' + [guid]::NewGuid().ToString('N') + '.exe')
& $ZigPath cc -I $applicationPath (Join-Path $PSScriptRoot 'measurement-scale-test.c') -o $binaryPath
if ($LASTEXITCODE -ne 0) { throw 'Measurement check compilation failed.' }
& $binaryPath
if ($LASTEXITCODE -ne 0) { throw 'Measurement check failed.' }
