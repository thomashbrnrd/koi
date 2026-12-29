# pace.ps1 <process> <seconds>: the pace of any game, ours or an emulator's, from Windows' own graphics trace, with its CPU and
# memory. The moment of each image, in ms, goes to pace.times. Needs an administrator (an SSH session of one is enough).
param([string]$name, [int]$sec = 30)
$ErrorActionPreference = 'Stop'
$p = Get-Process $name | Sort-Object WorkingSet64 -Descending | Select-Object -First 1
$etl = "$PSScriptRoot\pace.etl"; Remove-Item $etl -ErrorAction SilentlyContinue
logman start koipace -ets -p Microsoft-Windows-DxgKrnl 0x8000000 4 -o $etl -bs 1024 -nb 64 256 | Out-Null
try {
  $c = $p.TotalProcessorTime.TotalMilliseconds; $w = [Diagnostics.Stopwatch]::StartNew(); Start-Sleep $sec
  $p.Refresh(); $cpu = ($p.TotalProcessorTime.TotalMilliseconds - $c) / $w.Elapsed.TotalMilliseconds * 100
} finally { logman stop koipace -ets | Out-Null }
$v = (Get-CimInstance Win32_PerfFormattedData_GPUPerformanceCounters_GPUProcessMemory | ? Name -like "pid_$($p.Id)_*" | Measure-Object DedicatedUsage -Sum).Sum
# event 184: one image handed to the screen
$q = New-Object Diagnostics.Eventing.Reader.EventLogQuery($etl, 'FilePath', "*[System[(EventID=184) and Execution[@ProcessID=$($p.Id)]]]")
$r = New-Object Diagnostics.Eventing.Reader.EventLogReader($q); $r.BatchSize = 500
$t = while ($e = $r.ReadEvent()) { ($e.TimeCreated.Ticks / 10000.0).ToString([Globalization.CultureInfo]::InvariantCulture) }
$r.Dispose(); Remove-Item $etl
$t | Set-Content "$PSScriptRoot\pace.times"
"CPU {0:0} % of a core, memory {1:0} MiB, video memory {2:0} MiB" -f $cpu, ($p.WorkingSet64 / 1MB), ($v / 1MB)
