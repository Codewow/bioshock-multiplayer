# Starts two game instances for local co-op testing: one host, one client, loopback only.
# Requires Build\Final\dinput8.dll and coop.ini with AllowMultipleInstances=1. Steam must be running.
# -Bind 0.0.0.0 lets LAN players join the host too (the local client still joins 127.0.0.1).
param([int]$Port = 27960, [int]$DelaySeconds = 15, [string]$Bind = "127.0.0.1")
$game = Resolve-Path "$PSScriptRoot\..\..\Build\Final"
$exe = Join-Path $game "BioshockHD.exe"
$hostProc = Start-Process -FilePath $exe -WorkingDirectory $game -PassThru `
  -ArgumentList "-coophost", "-coopbind=$Bind", "-coopport=$Port", "-coopname=Host"
Start-Sleep -Seconds $DelaySeconds
$clientProc = Start-Process -FilePath $exe -WorkingDirectory $game -PassThru `
  -ArgumentList "-coopjoin=127.0.0.1", "-coopport=$Port", "-coopname=Guest"
"host pid $($hostProc.Id), client pid $($clientProc.Id)"
