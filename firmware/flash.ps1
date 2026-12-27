<#
.SYNOPSIS
    Luma Air (ESP32-C3) one-command flasher & ROM Download Mode helper.
.DESCRIPTION
    Automatically waits for an ESP32-C3 native USB Serial/JTAG port (including
    a blank PCB in a connect/disconnect boot loop), locks it into ROM Download
    Mode, and optionally flashes firmware from firmware/build/ or a flat
    GitHub Release binary folder.
.EXAMPLE
    .\flash.ps1 -Full
    Full initial flash for a brand-new blank PCB (4 partitions).
.EXAMPLE
    .\flash.ps1
    Update existing device (updates partition table, otadata, and app; keeps NVS).
.EXAMPLE
    .\flash.ps1 -DownloadOnly
    Lock a rebooting blank PCB into ROM Download Mode for Chrome Web Serial flashing.
#>
param(
    [string]$Port = '',
    [string]$BuildDirectory = 'build',
    [switch]$Full,
    [switch]$DownloadOnly,
    [int]$Baud = 460800,
    [int]$WaitSeconds = 30
)

$ErrorActionPreference = 'Stop'
Set-Location -LiteralPath $PSScriptRoot

function Test-PythonEsptool {
    param([string]$PythonExe)
    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $ver = & $PythonExe -m esptool version 2>&1
        if ($LASTEXITCODE -eq 0) {
            return ($ver | Out-String)
        }
    } catch {
    } finally {
        $ErrorActionPreference = $prevEap
    }
    return $null
}

function Resolve-EsptoolEnv {
    foreach ($candidate in @('python', 'python3')) {
        if (Get-Command $candidate -ErrorAction SilentlyContinue) {
            $ver = Test-PythonEsptool -PythonExe $candidate
            if ($ver) {
                return @{ Python = $candidate; VersionOutput = $ver }
            }
        }
    }

    $idfRoot = if ($env:IDF_PATH) { $env:IDF_PATH } else { Join-Path $env:USERPROFILE 'esp\esp-idf' }
    $exportScript = Join-Path $idfRoot 'export.ps1'
    if (Test-Path -LiteralPath $exportScript) {
        Write-Host "Activating ESP-IDF environment: $idfRoot" -ForegroundColor DarkGray
        & $exportScript | Out-Null
        if ($LASTEXITCODE -eq 0 -or $?) {
            $ver = Test-PythonEsptool -PythonExe 'python'
            if ($ver) {
                return @{ Python = 'python'; VersionOutput = $ver }
            }
        }
    }

    throw "esptool not found. Activate ESP-IDF v5.5 or install with: python -m pip install esptool pyserial"
}

function Get-EspToolMajor {
    param([string]$VersionOutput)
    if ($VersionOutput -match '(?:esptool(?:\.py)?\s+v?|^\s*)([45])\.\d') {
        return [int]$Matches[1]
    }
    return 4
}

function Format-EspArg {
    param([string]$Value, [bool]$Modern)
    if ($Modern) { return $Value.Replace('_', '-') }
    return $Value
}

function Resolve-BinaryFile {
    param([string]$Root, [string[]]$RelativeCandidates, [string]$Label)
    foreach ($rel in $RelativeCandidates) {
        $full = Join-Path $Root $rel
        if (Test-Path -LiteralPath $full) {
            return (Resolve-Path -LiteralPath $full).Path
        }
    }
    throw "Missing $Label in '$Root'. Run .\build.ps1 first or pass -BuildDirectory pointing to downloaded Release binaries."
}

function Find-EspPorts {
    param([string]$PythonExe)
    $py = @'
from serial.tools import list_ports
ports = [p.device for p in list_ports.comports() if p.vid == 0x303A]
for port in sorted(ports):
    print(port)
'@
    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $lines = & $PythonExe -c $py 2>$null
        if ($LASTEXITCODE -ne 0 -or -not $lines) {
            return ,@()
        }
        $result = @($lines | ForEach-Object { $_.Trim() } | Where-Object { $_ -ne '' })
        return ,$result
    } finally {
        $ErrorActionPreference = $prevEap
    }
}

$envInfo = Resolve-EsptoolEnv
$python = $envInfo.Python
$modern = (Get-EspToolMajor -VersionOutput $envInfo.VersionOutput) -ge 5

$flashPairs = @()
if (-not $DownloadOnly) {
    $buildRoot = if ([System.IO.Path]::IsPathRooted($BuildDirectory)) {
        $BuildDirectory
    } else {
        Join-Path $PSScriptRoot $BuildDirectory
    }
    if (-not (Test-Path -LiteralPath $buildRoot)) {
        throw "Build directory not found: $buildRoot. Run .\build.ps1 first or pass -BuildDirectory."
    }

    $partBin = Resolve-BinaryFile -Root $buildRoot -RelativeCandidates @('partition_table\partition-table.bin', 'partition-table.bin') -Label 'partition-table.bin'
    $otaBin  = Resolve-BinaryFile -Root $buildRoot -RelativeCandidates @('ota_data_initial.bin') -Label 'ota_data_initial.bin'
    $appBin  = Resolve-BinaryFile -Root $buildRoot -RelativeCandidates @('luma_air.bin') -Label 'luma_air.bin'

    if ($Full) {
        $bootBin = Resolve-BinaryFile -Root $buildRoot -RelativeCandidates @('bootloader\bootloader.bin', 'bootloader.bin') -Label 'bootloader.bin'
        $flashPairs = @('0x0', $bootBin, '0x8000', $partBin, '0x10000', $otaBin, '0x20000', $appBin)
    } else {
        $flashPairs = @('0x8000', $partBin, '0x10000', $otaBin, '0x20000', $appBin)
    }
}

if ($DownloadOnly) {
    Write-Host "Mode: ROM Download Mode only (no flash)" -ForegroundColor Cyan
} elseif ($Full) {
    Write-Host "Mode: Full initial flash (0x0 bootloader + 0x8000 partition-table + 0x10000 otadata + 0x20000 app)" -ForegroundColor Cyan
} else {
    Write-Host "Mode: Firmware update (0x8000 partition-table + 0x10000 otadata + 0x20000 app; preserves NVS)" -ForegroundColor Cyan
}

$deadline = (Get-Date).AddSeconds($WaitSeconds)
$hintShown = $false
$lockedPort = $null

Write-Host "Waiting for Luma Air (ESP32-C3 USB Serial/JTAG) up to ${WaitSeconds}s..." -ForegroundColor Yellow

while ((Get-Date) -lt $deadline) {
    $targetPort = $Port
    if (-not $targetPort) {
        $ports = @(Find-EspPorts -PythonExe $python)
        if ($ports.Count -gt 1) {
            throw "Multiple ESP32-C3 USB ports detected ($($ports -join ', ')). Re-run with -Port COMx."
        }
        if ($ports.Count -eq 1) {
            $targetPort = $ports[0]
        }
    }

    if ($targetPort) {
        Write-Host "Trying to enter ROM Download Mode on $targetPort..." -ForegroundColor DarkGray
        $probeArgs = @(
            '-m', 'esptool',
            '--chip', 'esp32c3',
            '--port', $targetPort,
            '--baud', "$Baud",
            '--before', (Format-EspArg 'usb_reset' $modern),
            '--after',  (Format-EspArg 'no_reset'  $modern),
            (Format-EspArg 'read_mac' $modern)
        )
        $prevEap = $ErrorActionPreference
        $ErrorActionPreference = 'Continue'
        try {
            & $python @probeArgs 2>&1 | Out-Null
        } finally {
            $ErrorActionPreference = $prevEap
        }
        if ($LASTEXITCODE -eq 0) {
            $lockedPort = $targetPort
            break
        }
    }

    if (-not $hintShown -and ((Get-Date) -gt $deadline.AddSeconds(-($WaitSeconds - 6)))) {
        $hintShown = $true
        Write-Host "Tip: If a blank PCB reconnects too quickly, unplug USB/battery, short rear BOOT + GND pads with tweezers, plug in USB-C, then release." -ForegroundColor Yellow
    }
    Start-Sleep -Milliseconds 300
}

if (-not $lockedPort) {
    throw "Timed out waiting for ESP32-C3 ROM Download Mode. Short rear BOOT + GND while plugging in USB-C, then re-run."
}

Write-Host "Locked in ROM Download Mode on $lockedPort." -ForegroundColor Green

if ($DownloadOnly) {
    Write-Host "Port $lockedPort is now stable. You can flash via https://luma.zusheng.cc/air/flash/ or esptool." -ForegroundColor Green
    exit 0
}

$writeArgs = @(
    '-m', 'esptool',
    '--chip', 'esp32c3',
    '--port', $lockedPort,
    '--baud', "$Baud",
    '--before', (Format-EspArg 'no_reset'   $modern),
    '--after',  (Format-EspArg 'hard_reset' $modern),
    (Format-EspArg 'write_flash'  $modern),
    (Format-EspArg '--flash_mode' $modern), 'dio',
    (Format-EspArg '--flash_size' $modern), '4MB',
    (Format-EspArg '--flash_freq' $modern), '80m'
) + $flashPairs

& $python @writeArgs
if ($LASTEXITCODE -ne 0) {
    exit $LASTEXITCODE
}

Write-Host "Flash complete on $lockedPort. Note: if you entered Download Mode via BOOT+GND, unplug and replug USB-C once to boot." -ForegroundColor Green
exit 0
