<#
.SYNOPSIS
    Installs and starts the Windows companion (desk_media_sync.exe) to auto-start silently on sign-in.

.DESCRIPTION
    Copies desk_media_sync.exe into %LOCALAPPDATA%\DeskMediaController\ and registers
    HKCU:\Software\Microsoft\Windows\CurrentVersion\Run\DeskMediaControllerSync using
    Windows' built-in windowless conhost.exe (--headless) wrapper so no console window appears.

.PARAMETER HostAddress
    Optional ESP32 IP or hostname. Leave empty to use zero-config UDP auto-discovery (recommended).

.PARAMETER BinaryPath
    Optional path to desk_media_sync.exe. Defaults to the Cargo release build output or script directory.

.PARAMETER NoStart
    Register auto-start without launching the companion immediately.
#>
[CmdletBinding()]
param(
    [string]$HostAddress = "",
    [string]$BinaryPath = "",
    [switch]$NoStart
)

$ErrorActionPreference = "Stop"

if ([string]::IsNullOrWhiteSpace($BinaryPath)) {
    $candidates = @(
        (Join-Path $PSScriptRoot "target\x86_64-pc-windows-gnu\release\desk_media_sync.exe"),
        (Join-Path $PSScriptRoot "desk_media_sync.exe")
    )
    foreach ($candidate in $candidates) {
        if (Test-Path -LiteralPath $candidate) {
            $BinaryPath = $candidate
            break
        }
    }
}

if ([string]::IsNullOrWhiteSpace($BinaryPath) -or -not (Test-Path -LiteralPath $BinaryPath)) {
    throw @"
Could not find desk_media_sync.exe.
Build it first from the repository root:
  cargo build --release --manifest-path companion/windows/Cargo.toml --target x86_64-pc-windows-gnu
Or pass -BinaryPath <path-to-exe>.
"@
}

$BinaryPath = (Resolve-Path -LiteralPath $BinaryPath).Path

# Stop any running instance so the installed binary can be overwritten cleanly.
$running = Get-Process -Name "desk_media_sync" -ErrorAction SilentlyContinue
if ($running) {
    Write-Host "Stopping running desk_media_sync process..."
    $running | Stop-Process -Force -ErrorAction SilentlyContinue
    for ($i = 0; $i -lt 20; $i++) {
        if (-not (Get-Process -Name "desk_media_sync" -ErrorAction SilentlyContinue)) {
            break
        }
        Start-Sleep -Milliseconds 150
    }
}

$installDir = Join-Path $env:LOCALAPPDATA "DeskMediaController"
$installExe = Join-Path $installDir "desk_media_sync.exe"
New-Item -ItemType Directory -Path $installDir -Force | Out-Null
Copy-Item -LiteralPath $BinaryPath -Destination $installExe -Force

$conhostExe = Join-Path $env:SystemRoot "System32\conhost.exe"
$trimmedHost = $HostAddress.Trim()
if ([string]::IsNullOrWhiteSpace($trimmedHost)) {
    $conhostArgs = "--headless `"$installExe`" --quiet"
} else {
    $conhostArgs = "--headless `"$installExe`" `"$trimmedHost`" --quiet"
}

$runRegPath = "HKCU:\Software\Microsoft\Windows\CurrentVersion\Run"
$runValueName = "DeskMediaControllerSync"
$runCommand = "$conhostExe $conhostArgs"

New-Item -Path $runRegPath -Force | Out-Null
Set-ItemProperty -Path $runRegPath -Name $runValueName -Value $runCommand

Write-Host "Installed binary : $installExe"
Write-Host "Startup registry : $runRegPath\$runValueName"
Write-Host "Command          : $runCommand"

if (-not $NoStart) {
    Start-Process -FilePath $conhostExe -ArgumentList $conhostArgs
    Start-Sleep -Seconds 1
    $proc = Get-Process -Name "desk_media_sync" -ErrorAction SilentlyContinue
    if ($proc) {
        $pids = ($proc | Select-Object -ExpandProperty Id) -join ", "
        Write-Host "Started cleanly in background (PID: $pids)."
    } else {
        Write-Warning "Auto-start entry saved, but desk_media_sync did not stay running immediately."
    }
}
