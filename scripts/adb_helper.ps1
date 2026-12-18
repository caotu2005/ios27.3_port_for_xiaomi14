param(
    [Parameter(Position = 0)]
    [string]$Command = "",
    [Parameter(Position = 1)]
    [string]$Arg1 = "",
    [Parameter(Position = 2)]
    [string]$Arg2 = "",
    [switch]$CheckDevice,
    [switch]$PushDsu,
    [switch]$SystemOnly,
    [switch]$CollectLogs,
    [string]$AdbPath = "C:\platform-tools\adb.exe"
)

$ErrorActionPreference = "Stop"

if (-not (Test-Path $AdbPath)) {
    $cmd = Get-Command adb -ErrorAction SilentlyContinue
    if ($cmd) { $AdbPath = $cmd.Source } else { throw "adb.exe not found at $AdbPath" }
}

function Invoke-Adb {
    param([Parameter(ValueFromRemainingArguments = $true)][string[]]$Args)
    & $AdbPath @Args
    if ($LASTEXITCODE -ne 0) {
        throw "adb command failed (exit $LASTEXITCODE): adb $($Args -join ' ')"
    }
}

function Ensure-Device {
    $out = & $AdbPath devices
    $lines = $out | Select-String -Pattern "^\S+\s+device$"
    if (-not $lines) {
        throw "No authorized ADB device connected. Enable USB debugging and connect Xiaomi 14."
    }
}

if (-not ($CheckDevice -or $PushDsu -or $CollectLogs -or $Command)) {
    Write-Host "Usage:"
    Write-Host "  .\adb_helper.ps1 -CheckDevice"
    Write-Host "  .\adb_helper.ps1 -PushDsu [-SystemOnly]"
    Write-Host "  .\adb_helper.ps1 -CollectLogs"
    Write-Host "  .\adb_helper.ps1 wifi <SSID> [PSK]        (write /data/ios27/wifi.conf live)"
    Write-Host "  .\adb_helper.ps1 cellular <APN> [SLOT]    (write /data/ios27/cellular.conf)"
    Write-Host "  .\adb_helper.ps1 island-offset <PX>       (set /data/ios27/island_offset, default 36)"
    Write-Host "  .\adb_helper.ps1 location <LAT> <LON>     (set /data/ios27/location.conf)"
    Write-Host "  .\adb_helper.ps1 skip-setup               (rescue: skip iOS Setup Assistant)"
    Write-Host "  .\adb_helper.ps1 restart-ios              (live restart gpu-host + ikernel without reboot)"
    Write-Host "  .\adb_helper.ps1 diag                     (print status + all HAL/iOS log tails)"
    exit 0
}

Ensure-Device

switch ($Command.ToLowerInvariant()) {
    "wifi" {
        if (-not $Arg1) { throw "Usage: .\adb_helper.ps1 wifi <SSID> [PSK]" }
        $lines = @("SSID=$Arg1")
        if ($Arg2) { $lines += "PSK=$Arg2" }
        $b64 = [Convert]::ToBase64String([System.Text.Encoding]::UTF8.GetBytes(($lines -join "`n") + "`n"))
        Invoke-Adb shell "echo '$b64' | base64 -d > /data/ios27/wifi.conf && chmod 644 /data/ios27/wifi.conf"
        Write-Host "Updated /data/ios27/wifi.conf (SSID=$Arg1). iosport-hald will reconnect automatically." -ForegroundColor Green
        exit 0
    }
    "cellular" {
        if (-not $Arg1) { throw "Usage: .\adb_helper.ps1 cellular <APN> [SLOT]" }
        $slot = if ($Arg2) { $Arg2 } else { "1" }
        $content = "APN=$Arg1`nUSER=`nPASS=`nSLOT=$slot`n"
        $b64 = [Convert]::ToBase64String([System.Text.Encoding]::UTF8.GetBytes($content))
        Invoke-Adb shell "echo '$b64' | base64 -d > /data/ios27/cellular.conf && chmod 644 /data/ios27/cellular.conf"
        Write-Host "Updated /data/ios27/cellular.conf (APN=$Arg1, SLOT=$slot)." -ForegroundColor Green
        exit 0
    }
    "island-offset" {
        if (-not $Arg1) { throw "Usage: .\adb_helper.ps1 island-offset <PX>" }
        Invoke-Adb shell "echo '$Arg1' > /data/ios27/island_offset && chmod 644 /data/ios27/island_offset"
        Write-Host "Set /data/ios27/island_offset=$Arg1. Run .\adb_helper.ps1 restart-ios (or reboot DSU)." -ForegroundColor Green
        exit 0
    }
    "location" {
        if (-not $Arg1 -or -not $Arg2) { throw "Usage: .\adb_helper.ps1 location <LAT> <LON>" }
        $content = "LAT=$Arg1`nLON=$Arg2`nACC=15`n"
        $b64 = [Convert]::ToBase64String([System.Text.Encoding]::UTF8.GetBytes($content))
        Invoke-Adb shell "echo '$b64' | base64 -d > /data/ios27/location.conf && chmod 644 /data/ios27/location.conf"
        Write-Host "Updated /data/ios27/location.conf (LAT=$Arg1, LON=$Arg2)." -ForegroundColor Green
        exit 0
    }
    "skip-setup" {
        Invoke-Adb shell "mkdir -p /data/ios27 && touch /data/ios27/skip_setup && chmod 644 /data/ios27/skip_setup"
        Write-Host "Created /data/ios27/skip_setup. Run .\adb_helper.ps1 restart-ios (or reboot DSU) to enter iOS Home Screen directly." -ForegroundColor Yellow
        exit 0
    }
    "restart-ios" {
        Invoke-Adb shell "mkdir -p /data/ios27 && touch /data/ios27/.restart_ios && chmod 644 /data/ios27/.restart_ios"
        Write-Host "Requested live iOS runtime restart (gpu-host + ikernel)." -ForegroundColor Cyan
        exit 0
    }
    "diag" {
        Write-Host "=== /data/ios27/status.txt ===" -ForegroundColor Cyan
        & $AdbPath shell cat /data/ios27/status.txt 2>&1
        foreach ($log in @("boot.log", "fwprep.log", "compositor.log", "hald.log", "camera-prep.log", "wifi-prep.log", "job.log", "battery.log", "audio.log", "wifi.log", "cellular.log", "camera.log", "torch.log", "mic.log", "location.log")) {
            Write-Host "=== $log (tail 25) ===" -ForegroundColor Cyan
            & $AdbPath shell "tail -n 25 /data/ios27/logs/$log 2>/dev/null" 2>&1
        }
        foreach ($log in @("gpu-host.log", "ikernel.log")) {
            Write-Host "=== $log (tail 60) ===" -ForegroundColor Cyan
            & $AdbPath shell "tail -n 60 /data/ios27/logs/$log 2>/dev/null" 2>&1
        }
        Write-Host "=== /data/ios27/root/private/var/{idroid,SpringBoard} ===" -ForegroundColor Cyan
        & $AdbPath shell "ls -la /data/ios27/root/private/var/idroid /data/ios27/root/private/var/mobile/Library/SpringBoard 2>&1"
        Write-Host "=== logcat iOSPortBoot / iOSPort (tail 80) ===" -ForegroundColor Cyan
        & $AdbPath shell "logcat -d -s iOSPortBoot:* iOSPort:* | tail -n 80" 2>&1
        exit 0
    }
    "" { }
    default {
        throw "Unknown command: $Command (expected wifi, cellular, island-offset, location, skip-setup, restart-ios, or diag)"
    }
}

if ($CheckDevice) {
    Write-Host "=== Xiaomi 14 / Bare-Init iOS 27.3 DSU Diagnostics ===" -ForegroundColor Cyan
    Write-Host "Model   :" (& $AdbPath shell getprop ro.product.model)
    Write-Host "Device  :" (& $AdbPath shell getprop ro.product.device)
    Write-Host "SoC     :" (& $AdbPath shell getprop ro.soc.model)
    Write-Host "Kernel  :" (& $AdbPath shell uname -r)
    Write-Host "iOSPort :" (& $AdbPath shell getprop ro.iosport.mode) (& $AdbPath shell getprop ro.iosport.ios_build)
    Write-Host "--- DSU Status ---" -ForegroundColor Cyan
    & $AdbPath shell gsi_tool status 2>&1
    Write-Host "--- Native Processes ---" -ForegroundColor Cyan
    & $AdbPath shell "ps -ef | grep -E 'iosport|ikernel|gpu-host|wpa_supplicant|qcrilNrd|audioserver|surfaceflinger|zygote'" 2>&1
    Write-Host "--- Live HUD Status (/data/ios27/status.txt) ---" -ForegroundColor Cyan
    & $AdbPath shell cat /data/ios27/status.txt 2>&1
}

if ($PushDsu) {
    $remoteDir = "/sdcard/Download/iosport"
    Invoke-Adb shell mkdir -p $remoteDir
    if ($SystemOnly) {
        foreach ($imgName in @("system.img", "vendor.img")) {
            $src = "D:\iosport\$imgName"
            if (-not (Test-Path $src)) { throw "Missing $src" }
            Write-Host "Pushing $imgName to $remoteDir/ ..." -ForegroundColor Cyan
            Invoke-Adb push $src "$remoteDir/$imgName"
        }
    } else {
        $src = "D:\iosport\iosport-27.3-native-dsu.zip"
        if (-not (Test-Path $src)) { throw "Missing $src" }
        Write-Host "Pushing Full-Super iosport-27.3-native-dsu.zip (system + vendor + product) to $remoteDir/ ..." -ForegroundColor Cyan
        Invoke-Adb push $src "$remoteDir/iosport-27.3-native-dsu.zip"
    }
    Write-Host "Push DSU complete!" -ForegroundColor Green
}

if ($CollectLogs) {
    $logOut = "D:\iosport\device_logs"
    New-Item -ItemType Directory -Force -Path $logOut | Out-Null
    Write-Host "Pulling /data/ios27/logs and logcat/dmesg into $logOut ..." -ForegroundColor Cyan
    & $AdbPath pull /data/ios27/logs $logOut 2>&1
    & $AdbPath pull /data/ios27/status.txt "$logOut\status.txt" 2>&1
    & $AdbPath shell logcat -d > "$logOut\logcat.txt" 2>&1
    & $AdbPath shell dmesg > "$logOut\dmesg.txt" 2>&1
    Write-Host "Logs saved to $logOut" -ForegroundColor Green
}
