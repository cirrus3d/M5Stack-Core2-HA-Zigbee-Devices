# Resets the Core2 and prints its serial log for a few seconds.
param([string]$Port = 'COM6', [int]$Seconds = 20)
$p = New-Object System.IO.Ports.SerialPort $Port, 115200
$p.DtrEnable = $false; $p.RtsEnable = $false
$p.Open()
$p.RtsEnable = $true; Start-Sleep -Milliseconds 150; $p.RtsEnable = $false
$end = (Get-Date).AddSeconds($Seconds); $out = ''
while ((Get-Date) -lt $end) { $out += $p.ReadExisting(); Start-Sleep -Milliseconds 100 }
$p.Close()
$out -split "`n" | Where-Object { $_ -match '^\[|Guru|panic|rst:' }
