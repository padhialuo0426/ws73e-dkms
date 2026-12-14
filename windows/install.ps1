#Requires -RunAsAdministrator
# SPDX-License-Identifier: GPL-2.0-only
$ErrorActionPreference = 'Stop'
if (![Environment]::Is64BitProcess) { throw 'Use 64-bit Windows PowerShell.' }
if (!(Test-Path "$PSScriptRoot\ws73e.exe")) { throw 'Run build.cmd first.' }
if (!('WS73E.Bind' -as [type])) { Add-Type -Path "$PSScriptRoot\Bind.cs" }

function Get-Ws73eDevices {
    Get-CimInstance Win32_PnPEntity -Filter "PNPDeviceID LIKE 'USB%VID_FFFF&PID_3733%'" |
        Where-Object { $_.PNPDeviceID -like 'USB\VID_FFFF&PID_3733\*' -and $_.Present }
}

function Install-Ws73eDevice($device) {
    if ($device.Service -eq 'WinUSB' -and $device.ConfigManagerErrorCode -eq 0) { return }
    if ($device.Service -or $device.ConfigManagerErrorCode -ne 28 -or
        $device.CompatibleID -notcontains 'USB\Class_E0&SubClass_02&Prot_02') {
        throw 'Unexpected interface or existing driver. Check Device Manager before installing.'
    }
    [WS73E.Bind]::Install($device.PNPDeviceID)
    Write-Host 'Installed Microsoft WinUSB for WS73E'
}

$devices = @(Get-Ws73eDevices)
if (!$devices.Count) { throw 'Connect a WS73E to this Windows host first.' }
foreach ($device in $devices) { Install-Ws73eDevice $device }

# Windows can treat the runtime revision as a new installation after QUIT.
$start = [System.Diagnostics.ProcessStartInfo]::new("$PSScriptRoot\ws73e.exe", 'boot')
$start.UseShellExecute = $false
$loader = [System.Diagnostics.Process]::Start($start)
try {
    while (!$loader.WaitForExit(250)) {
        foreach ($device in Get-Ws73eDevices) {
            if ($device.ConfigManagerErrorCode -eq 28 -and
                $device.HardwareID -contains 'USB\VID_FFFF&PID_3733&REV_0318') {
                Install-Ws73eDevice $device
            }
        }
    }
    if ($loader.ExitCode -ne 0) { throw 'Boot failed. Check USB ownership and reconnect the device.' }
} finally { $loader.Dispose() }

$ready = @(Get-Ws73eDevices | Where-Object {
    $_.Service -eq 'WinUSB' -and $_.ConfigManagerErrorCode -eq 0 -and
    $_.HardwareID -contains 'USB\VID_FFFF&PID_3733&REV_0318'
})
if ($ready.Count -ne $devices.Count) { throw 'Runtime device count changed. Check USB ownership.' }
& "$PSScriptRoot\ws73e.exe" probe
if ($LASTEXITCODE -ne 0) { throw 'WS73E controller probe failed.' }
