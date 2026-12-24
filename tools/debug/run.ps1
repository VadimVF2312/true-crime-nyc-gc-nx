# Автопроверка на ПК: запускает игру без окна и звука на Seconds секунд, лог и кадры кладёт в OutDir.
#   powershell -File tools\debug\run.ps1 -OutDir C:\путь\прогон1 -Seconds 40 -Speed 4 -Dump 60 -InputScript "1300:S,1306:-"
# Процесс, который не завершился сам, останавливается по своему Id.
param([Parameter(Mandatory)][string]$OutDir, [int]$Seconds = 40, [int]$Speed = 1, [int]$Dump = 0,
      [string]$InputScript = '', [string]$Vars = '', [string]$Exe = '')
$root = Split-Path (Split-Path $PSScriptRoot)
if (-not $Exe) { $Exe = "$root\build\pc\tc_pc.exe" }
New-Item -ItemType Directory -Force "$OutDir\build\pc\frames" | Out-Null
$env:PATH = "C:\devkitPro\msys2\usr\bin;$env:PATH"
$env:TC_NOWINDOW = '1'; $env:TC_NOAUDIO = '1'; $env:TC_SPEED = "$Speed"
if ($Dump) { $env:TC_DUMP = "$Dump" }
if ($InputScript) { $env:TC_INPUT = $InputScript }
foreach ($v in ($Vars -split ' ' | Where-Object { $_ })) { $k, $x = $v -split '=', 2; Set-Item "env:$k" $x }
$disc = (Resolve-Path "$root\..\tcnyc_extract").Path -replace '\\', '/'
$p = Start-Process $Exe -ArgumentList "`"$disc`"" -WorkingDirectory $OutDir -NoNewWindow -PassThru `
     -RedirectStandardOutput "$OutDir\log.txt" -RedirectStandardError "$OutDir\err.txt"
$null = $p.Handle
if ($p.WaitForExit($Seconds * 1000)) { "завершился сам, код $($p.ExitCode)" } else { Stop-Process -Id $p.Id -Force; "остановлен через $Seconds с" }
