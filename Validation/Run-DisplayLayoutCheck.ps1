param([Parameter(Mandatory=$true)][string]$CompilerPath)
# 编译并运行翻页显示负载检查。$CompilerPath 可指向 zig.exe 或任意 gcc 兼容编译器；
# 指向 zig 时自动补上 cc 子命令，其余按 C 编译器直接调用。
$ErrorActionPreference = 'Stop'
$applicationPath = Join-Path $PSScriptRoot '..\Firmware\Application'
$driver = Get-Content -LiteralPath (Join-Path $applicationPath 'lcd1602.c') -Raw -Encoding UTF8
$start = $driver.IndexOf('void LCD_PrintLine(')
$end = $driver.IndexOf('void LCD_SetCursor(', $start)
if ($start -lt 0 -or $end -le $start) { throw 'Display functions could not be located.' }
$fixture = Get-Content -LiteralPath (Join-Path $PSScriptRoot 'display-layout-test.c') -Raw -Encoding UTF8
$testSource = $fixture.Replace('/* CURRENT_LCD_PRINT_LINE */', $driver.Substring($start, $end - $start))
$checkDirectory = Join-Path $env:TEMP ('washer-layout-check-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $checkDirectory | Out-Null
$sourcePath = Join-Path $checkDirectory 'layout-check.c'
$binaryPath = Join-Path $checkDirectory 'layout-check.exe'
[System.IO.File]::WriteAllText($sourcePath, $testSource, [System.Text.UTF8Encoding]::new($false))
$compilerArguments = @()
if ([System.IO.Path]::GetFileNameWithoutExtension($CompilerPath) -eq 'zig') { $compilerArguments += 'cc' }
& $CompilerPath $compilerArguments -I $applicationPath $sourcePath -o $binaryPath
if ($LASTEXITCODE -ne 0) { throw 'Layout check compilation failed.' }
& $binaryPath
if ($LASTEXITCODE -ne 0) { throw 'Layout check failed.' }
