# Virtual Wii U — Windows USB Wi-Fi Adapter Probe
# Safe, read-only diagnostic script for community hardware reports.
# Collects only USB hardware IDs, driver service names, and Windows version.
# No usernames, MAC addresses, Wi-Fi SSIDs, or IP addresses are collected.

[CmdletBinding()]
param(
    [switch]$Copy
)

$ErrorActionPreference = 'SilentlyContinue'

$knownRtw8822bu = @{
    '0846:9055' = 'NETGEAR A6150 (RTL8822BU) [Verified]'
    '0BDA:B812' = 'Realtek RTL8822BU'
    '0BDA:B82C' = 'Realtek RTL8822BU'
    '0BDA:B81A' = 'Realtek RTL8822BU'
    '2357:012D' = 'TP-Link Archer T3U (RTL8822BU)'
    '2357:0138' = 'TP-Link Archer T3U Plus (RTL8822BU)'
    '2357:0115' = 'TP-Link Archer T4U v3 (RTL8822BU)'
    '0B05:1841' = 'ASUS USB-AC55 B1 (RTL8822BU)'
    '0B05:184C' = 'ASUS USB-AC53 Nano (RTL8822BU)'
    '0B05:19AA' = 'ASUS USB-AC58 (RTL8822BU)'
    '13B1:0043' = 'Linksys WUSB6400M (RTL8822BU)'
    '2001:331C' = 'D-Link DWA-182 D1 (RTL8822BU)'
    '2001:331E' = 'D-Link DWA-181 (RTL8822BU)'
    '7392:B822' = 'Edimax EW-7822ULC (RTL8822BU)'
    '7392:C822' = 'Edimax EW-7822UTC (RTL8822BU)'
    '20F4:808A' = 'TRENDnet TEW-808UBM (RTL8822BU)'
}

$os = Get-CimInstance Win32_OperatingSystem
$osLine = "{0} (Build {1}, {2})" -f $os.Caption.Trim(), $os.BuildNumber, $os.OSArchitecture

# Find present USB devices that are either:
#  - Net class (Wi-Fi / Ethernet USB adapters)
#  - USBDevice / libusb / WinUSB class (already bound to WinUSB)
#  - Unknown / problem devices matching a known RTL8822BU VID:PID
$allUsb = Get-PnpDevice -PresentOnly | Where-Object {
    $_.InstanceId -like 'USB\VID_*'
}

$candidates = foreach ($dev in $allUsb) {
    if ($dev.InstanceId -notmatch 'VID_([0-9A-Fa-f]{4})&PID_([0-9A-Fa-f]{4})') { continue }
    $vidPid = ("{0}:{1}" -f $Matches[1], $Matches[2]).ToUpperInvariant()
    $isKnown = $knownRtw8822bu.ContainsKey($vidPid)
    $isNetOrWinUsb = ($dev.Class -in @('Net', 'USBDevice', 'libusbK', 'libusb-win32')) -or
                     ($dev.Service -in @('WinUSB', 'libusbK', 'libusb0')) -or
                     ($dev.FriendlyName -match 'Wi-Fi|WiFi|Wireless|802\.11|WLAN|RTL88|MT76|AR9271')

    if (-not ($isKnown -or $isNetOrWinUsb)) { continue }

    $inf = (Get-PnpDeviceProperty -InstanceId $dev.InstanceId -KeyName 'DEVPKEY_Device_DriverInfPath').Data
    $drvVer = (Get-PnpDeviceProperty -InstanceId $dev.InstanceId -KeyName 'DEVPKEY_Device_DriverVersion').Data

    $matchStatus = if ($isKnown) {
        "Supported: $($knownRtw8822bu[$vidPid])"
    } elseif ($dev.Service -eq 'WinUSB') {
        'Unlisted VID:PID (WinUSB bound)'
    } else {
        'Unlisted VID:PID'
    }

    [PSCustomObject]@{
        VidPid       = $vidPid
        Name         = if ($dev.FriendlyName) { $dev.FriendlyName } else { '(Unnamed USB device)' }
        Class        = $dev.Class
        Service      = if ($dev.Service) { $dev.Service } else { '(none)' }
        Inf          = if ($inf) { $inf } else { '(none)' }
        DriverVer    = if ($drvVer) { $drvVer } else { '(none)' }
        Status       = $dev.Status
        Match        = $matchStatus
    }
}

$lines = [System.Collections.Generic.List[string]]::new()
$lines.Add('### Virtual Wii U — USB Wi-Fi Adapter Probe')
$lines.Add("- **OS:** $osLine")
$lines.Add('')

if (-not $candidates -or @($candidates).Count -eq 0) {
    $lines.Add('No USB Wi-Fi or WinUSB adapters were detected.')
    $lines.Add('Make sure the adapter is plugged directly into a USB port and try again.')
} else {
    $lines.Add('| VID:PID | Device Name | Class | Service | INF | Match |')
    $lines.Add('|---|---|---|---|---|---|')
    foreach ($c in $candidates) {
        $safeName = ($c.Name -replace '\|', '/')
        $lines.Add("| ``$($c.VidPid)`` | $safeName | $($c.Class) | ``$($c.Service)`` | ``$($c.Inf)`` | $($c.Match) |")
    }
}

$report = $lines -join "`r`n"
Write-Output $report

if ($Copy) {
    Set-Clipboard -Value $report
    Write-Host ''
    Write-Host 'Copied probe report to clipboard. Paste it into the GitHub Wi-Fi Adapter Report form.' -ForegroundColor Cyan
}
