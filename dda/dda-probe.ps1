<#
.SYNOPSIS
  Does this Windows host let Hyper-V hand a physical PCI device (DDA) to a VM?
  That is the prerequisite for giving WSL2 a real USB controller.

.DESCRIPTION
  Default (survey) mode only reads device and Hyper-V properties. It changes nothing.

  With -Go (elevated shell required) it:
    1. disables the target USB controller in Windows and dismounts it for assignment,
    2. creates a throwaway Gen2 VM (no disk, no OS) and assigns the controller to it,
    3. starts the VM and records whether the hypervisor allowed it,
    4. always undoes everything: stops and deletes the VM, remounts and re-enables
       the controller.

  The default target is the AMD USB 2.0 controller, which has nothing plugged in and
  sits alone behind its own PCIe bridge. The script refuses any controller that has
  USB devices attached.

.EXAMPLE
  .\dda-probe.ps1          # survey only
  .\dda-probe.ps1 -Go      # run the test (elevated)
#>
param(
    [string]$LocationPath = 'PCIROOT(0)#PCI(0803)#PCI(0000)',
    [switch]$Go,
    [string]$LogPath = (Join-Path $env:TEMP 'wsl2usb-dda-probe.log')
)

$ErrorActionPreference = 'Stop'
$VmName = 'wsl2usb-dda-probe'
Start-Transcript -Path $LogPath -Force | Out-Null

function Get-Prop([string]$Id, [string]$Key) {
    try { (Get-PnpDeviceProperty -InstanceId $Id -KeyName $Key -ErrorAction Stop).Data } catch { $null }
}

function Get-Descendants([string]$Id) {
    foreach ($kid in @(Get-Prop $Id 'DEVPKEY_Device_Children')) {
        if ($kid) { $kid; Get-Descendants $kid }
    }
}

try {
    $isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
        [Security.Principal.WindowsBuiltInRole]::Administrator)
    $os = Get-CimInstance Win32_OperatingSystem
    "Host: $($os.Caption) build $($os.BuildNumber)   elevated=$isAdmin"
    "Target: $LocationPath"

    # --- locate the target controller -------------------------------------------------
    $dev = @(Get-PnpDevice -PresentOnly | Where-Object { $_.InstanceId -like 'PCI\*' } |
        Where-Object { @(Get-Prop $_.InstanceId 'DEVPKEY_Device_LocationPaths') -contains $LocationPath })
    if ($dev.Count -ne 1) { throw "Expected exactly one PCI device at $LocationPath, found $($dev.Count)." }
    $dev = $dev[0]
    "Device: $($dev.FriendlyName) [$($dev.InstanceId)] status=$($dev.Status) class=$($dev.Class)"
    if ($dev.Class -ne 'USB') { throw 'Target is not a USB controller; refusing.' }

    # --- refuse if anything is plugged in below it -------------------------------------
    $attached = @(Get-Descendants $dev.InstanceId | Where-Object { $_ -like 'USB\VID_*' })
    if ($attached.Count) {
        "USB devices attached to this controller:"; $attached | ForEach-Object { "  $_" }
        throw 'Controller is in use; refusing to touch it.'
    }
    'Attached USB devices: none'

    # --- PCI properties that matter for assignment -------------------------------------
    'PCI properties:'
    Get-PnpDeviceProperty -InstanceId $dev.InstanceId |
        Where-Object { $_.KeyName -like 'DEVPKEY_PciDevice_*' -and $null -ne $_.Data } |
        ForEach-Object { '  {0,-52} {1}' -f $_.KeyName, ($_.Data -join ',') }
    '  (InterruptSupport bits: 1=line, 2=MSI, 4=MSI-X; DDA needs MSI or MSI-X)'

    if (-not $isAdmin) {
        'Not elevated: skipping Hyper-V checks. Re-run elevated for the full survey or with -Go for the test.'
        return
    }

    # --- Hyper-V host state --------------------------------------------------------------
    "vmms service: $((Get-Service vmms).Status)"
    $vmhost = Get-VMHost
    "IovSupport: $($vmhost.IovSupport)"
    if ($vmhost.IovSupportReasons) { $vmhost.IovSupportReasons | ForEach-Object { "  reason: $_" } }
    $already = @(Get-VMHostAssignableDevice -ErrorAction SilentlyContinue)
    "Devices already dismounted for assignment: $($already.Count)"

    if (-not $Go) { 'Survey complete. Nothing was changed. Run with -Go to perform the test.'; return }
    if (Get-VM -Name $VmName -ErrorAction SilentlyContinue) { throw "A VM named $VmName already exists; remove it first." }

    # --- the actual test (always cleaned up in finally) --------------------------------
    $done = @{ Disabled = $false; Dismounted = $false; Vm = $false; Assigned = $false }
    try {
        'Step 1/4: disabling controller in Windows'
        Disable-PnpDevice -InstanceId $dev.InstanceId -Confirm:$false
        $done.Disabled = $true

        'Step 2/4: dismounting controller for assignment'
        Dismount-VMHostAssignableDevice -LocationPath $LocationPath -Force
        $done.Dismounted = $true

        'Step 3/4: creating throwaway VM and assigning the controller'
        New-VM -Name $VmName -Generation 2 -MemoryStartupBytes 1GB -NoVHD | Out-Null
        $done.Vm = $true
        Set-VM -Name $VmName -AutomaticStopAction TurnOff -StaticMemory
        Add-VMAssignableDevice -LocationPath $LocationPath -VMName $VmName
        $done.Assigned = $true

        'Step 4/4: starting VM'
        $startTime = Get-Date
        try {
            Start-VM -Name $VmName
            Start-Sleep -Seconds 5
            "RESULT: PASS - VM is $((Get-VM -Name $VmName).State) with the USB controller assigned. This host allows device assignment."
        } catch {
            "RESULT: FAIL - VM did not start: $($_.Exception.Message)"
            if ($_.Exception.Message -match 'hypervisor feature is not available') {
                '=> The hypervisor blocks device assignment on this Windows edition.'
            }
        }
        'Hyper-V worker events since start:'
        Get-WinEvent -LogName 'Microsoft-Windows-Hyper-V-Worker-Admin' -MaxEvents 20 -ErrorAction SilentlyContinue |
            Where-Object { $_.TimeCreated -ge $startTime.AddSeconds(-2) } |
            ForEach-Object { '  [{0}] {1}' -f $_.Id, ($_.Message -replace '\s+', ' ') }
    } finally {
        # Each undo step runs on its own so one failure cannot skip the rest.
        'Cleanup:'
        $undo = @(
            @{ When = $done.Vm;         Name = 'stop VM';             Do = { Stop-VM -Name $VmName -TurnOff -Force } },
            @{ When = $done.Assigned;   Name = 'unassign controller'; Do = { Remove-VMAssignableDevice -LocationPath $LocationPath -VMName $VmName } },
            @{ When = $done.Dismounted; Name = 'remount controller';  Do = { Mount-VMHostAssignableDevice -LocationPath $LocationPath } },
            @{ When = $done.Disabled;   Name = 'enable controller';   Do = { Enable-PnpDevice -InstanceId $dev.InstanceId -Confirm:$false } },
            @{ When = $done.Vm;         Name = 'delete VM';           Do = { Remove-VM -Name $VmName -Force } }
        )
        foreach ($step in $undo) {
            if (-not $step.When) { continue }
            try { & $step.Do; "  $($step.Name): ok" } catch { "  $($step.Name): FAILED - $($_.Exception.Message)" }
        }
        $back = Get-PnpDevice -InstanceId $dev.InstanceId -ErrorAction SilentlyContinue
        "  controller status after cleanup: $($back.Status)"
        "  leftover VM: $([bool](Get-VM -Name $VmName -ErrorAction SilentlyContinue))"
    }
} catch {
    "ERROR: $($_.Exception.Message)"
} finally {
    Stop-Transcript | Out-Null
}
