<#
.SYNOPSIS
  串口抓 HM2004-DU 启动日志（U-Boot 探测用），带时间戳并落盘。

.DESCRIPTION
  只读不写，不会向板子发送任何字节（除了可选的回车，用于抢 U-Boot 中断）。

.EXAMPLE
  .\serial_capture.ps1 -Port COM3 -Baud 115200
  .\serial_capture.ps1 -List
  .\serial_capture.ps1 -Port COM3 -SendEnter     # 上电时连续回车抢 U-Boot
#>
param(
    [string]$Port,
    [int]$Baud = 115200,
    [string]$LogDir = ".\logs",
    [switch]$SendEnter,
    [switch]$List
)

if ($List) {
    [System.IO.Ports.SerialPort]::GetPortNames() | ForEach-Object { Write-Host $_ }
    return
}

if (-not $Port) {
    Write-Error "缺 -Port，先跑 .\serial_capture.ps1 -List 看有哪些串口"
    return
}

$stamp = Get-Date -Format "yyyyMMdd-HHmmss"
if (-not (Test-Path $LogDir)) { New-Item -ItemType Directory -Path $LogDir | Out-Null }
$logPath = Join-Path $LogDir "uboot-$Port-$stamp.log"

$sp = New-Object System.IO.Ports.SerialPort $Port, $Baud, "None", 8, "One"
$sp.ReadTimeout = 500
$sp.NewLine = "`n"

try {
    $sp.Open()
} catch {
    Write-Error "打开 $Port 失败：$($_.Exception.Message)"
    return
}

Write-Host "已连接 $Port @ $Baud ，日志：$logPath"
Write-Host "现在给板子上电。Ctrl+C 结束。" -ForegroundColor Yellow
"# capture start $(Get-Date -Format o) port=$Port baud=$Baud" | Out-File -FilePath $logPath -Encoding utf8

$buffer = ""
$lastSend = Get-Date

try {
    while ($true) {
        if ($SendEnter -and ((Get-Date) - $lastSend).TotalMilliseconds -ge 300) {
            $sp.Write("`r")
            $lastSend = Get-Date
        }
        try {
            $chunk = $sp.ReadExisting()
        } catch {
            $chunk = ""
        }
        if ([string]::IsNullOrEmpty($chunk)) { Start-Sleep -Milliseconds 50; continue }

        $buffer += $chunk
        while ($buffer.Contains("`n")) {
            $idx = $buffer.IndexOf("`n")
            $line = $buffer.Substring(0, $idx).TrimEnd("`r")
            $buffer = $buffer.Substring($idx + 1)
            $entry = "[{0}] {1}" -f (Get-Date -Format "HH:mm:ss.fff"), $line
            Write-Host $entry
            $entry | Out-File -FilePath $logPath -Encoding utf8 -Append
        }
    }
}
finally {
    $sp.Close()
    Write-Host "`n串口已关闭，日志：$logPath"
}
