<#
.SYNOPSIS
    Stops and removes the Desk Media Controller Windows companion auto-start entry.
#>
[CmdletBinding()]
param()

$ErrorActionPreference = "Stop"

$runRegPath = "HKCU:\Software\Microsoft\Windows\CurrentVersion\Run"
$runValueName = "DeskMediaControllerSync"
$installDir = Join-Path $env:LOCALAPPDATA "DeskMediaController"

if (Test-Path -Path $runRegPath) {
    $existing = Get-ItemProperty -Path $runRegPath -Name $runValueName -ErrorAction SilentlyContinue
    if ($null -ne $existing) {
        Remove-ItemProperty -Path $runRegPath -Name $runValueName
        Write-Host "Removed startup entry: $runRegPath\$runValueName"
    } else {
        Write-Host "Startup entry not present."
    }
}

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

if (Test-Path -LiteralPath $installDir) {
    Remove-Item -LiteralPath $installDir -Recurse -Force
    Write-Host "Removed installed folder: $installDir"
}

Write-Host "Windows companion auto-start uninstalled."
