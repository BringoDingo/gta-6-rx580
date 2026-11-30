param([string]$Out, [int]$Seconds = 1700, [int]$MaxGameWsMB = 13800, [int]$MinCFreeMB = 3000, [string]$Drive = 'C')
# Logs system pressure every 5 s and stops gta6rt before the PC can stall: the game's resident memory leaving too little
# for Windows, or a nearly full system drive. (The perf-counter classes are unavailable on some PCs, so this uses the process.)
$ncpu = [Environment]::ProcessorCount
"t,free_ram_mb,commit_used_gb,drive_free_mb,game_cpu_pct,game_ws_mb,game_priv_mb,read_mb_s,faults_k_s,action" | Set-Content $Out
$t0 = Get-Date; $prevCpu = $null; $prevT = $null; $prevIo = $null
while (((Get-Date) - $t0).TotalSeconds -lt $Seconds) {
    $p = Get-Process gta6rt -ErrorAction SilentlyContinue | Select-Object -First 1
    $os = Get-CimInstance Win32_OperatingSystem
    $free = [int]($os.FreePhysicalMemory / 1024)
    $used = [math]::Round(($os.TotalVirtualMemorySize - $os.FreeVirtualMemory) / 1MB, 1)
    $cf = [int]((Get-PSDrive $Drive).Free / 1MB)
    $cpu = ''; $ws = ''; $pv = ''; $rd = ''; $pf = ''; $action = ''
    if ($p) {
        $now = Get-Date; $c = $p.TotalProcessorTime.TotalSeconds
        if ($prevCpu -ne $null) { $cpu = [math]::Round(100 * ($c - $prevCpu) / ((($now - $prevT).TotalSeconds) * $ncpu), 1) }
        $prevCpu = $c; $prevT = $now
        $w = Get-CimInstance Win32_Process -Filter "ProcessId=$($p.Id)"
        if ($w) {
            if ($prevIo -ne $null) { $dt = ($now - $prevIo.T).TotalSeconds; $rd = [math]::Round(($w.ReadTransferCount - $prevIo.R) / 1MB / $dt, 1); $pf = [math]::Round(($w.PageFaults - $prevIo.F) / 1000 / $dt, 1) }
            $prevIo = @{ T = $now; R = $w.ReadTransferCount; F = $w.PageFaults }
        }
        $ws = [int]($p.WorkingSet64 / 1MB); $pv = [int]($p.PrivateMemorySize64 / 1MB)
        if ($ws -gt $MaxGameWsMB) { $action = "KILL game working set over limit"; Stop-Process -Id $p.Id -Force }
        elseif ($cf -lt $MinCFreeMB) { $action = "KILL drive nearly full"; Stop-Process -Id $p.Id -Force }
    }
    Add-Content $Out ('{0},{1},{2},{3},{4},{5},{6},{7},{8},{9}' -f [int]((Get-Date) - $t0).TotalSeconds, $free, $used, $cf, $cpu, $ws, $pv, $rd, $pf, $action)
    if ($action) { break }
    Start-Sleep -Seconds 5
}
