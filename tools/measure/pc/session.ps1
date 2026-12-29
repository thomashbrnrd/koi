# session.ps1 <command>: runs it in the open Windows session (over SSH there is no screen); its output is in session.log
param([string]$cmd)
Set-Content $PSScriptRoot\session.cmd "@echo off`r`n$cmd > $PSScriptRoot\session.log 2>&1" -Encoding ascii
$a = New-ScheduledTaskAction -Execute "$env:SystemRoot\System32\conhost.exe" -Argument "--headless cmd /c $PSScriptRoot\session.cmd"
$p = New-ScheduledTaskPrincipal -UserId "$env:COMPUTERNAME\$env:USERNAME" -LogonType Interactive -RunLevel Limited
$s = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -ExecutionTimeLimit (New-TimeSpan -Hours 2) -Priority 4  # 4: as a program started by hand
Register-ScheduledTask -TaskName 'koi-measure' -Action $a -Principal $p -Settings $s -Force | Out-Null
Start-ScheduledTask -TaskName 'koi-measure'
