# Shared helpers for the device scripts (Exynos 990 Galaxy S20 phones). Dot-source, don't run.
# All scripts talk to the phone over adb while it is booted into TWRP.

$ErrorActionPreference = "Stop"
$script:DefaultDataDir = if ($env:WOA_ROOT) { $env:WOA_ROOT } else { "D:\woa" }

# adb: PATH first, then a platform-tools folder next to these scripts or in D:\woa.
$script:Adb = (Get-Command adb -ErrorAction SilentlyContinue).Source
if (-not $script:Adb) {
    foreach ($dir in @("$PSScriptRoot\platform-tools", "$PSScriptRoot\..\..\platform-tools", "$script:DefaultDataDir\platform-tools")) {
        if (Test-Path "$dir\adb.exe") { $script:Adb = (Resolve-Path "$dir\adb.exe").Path; break }
    }
}

# Run adb without letting Windows PowerShell 5.1 turn its stderr (daemon
# start-up notices, dd progress) into a terminating error. Returns stdout
# lines, stderr lines and the exit code separately.
function Invoke-AdbRaw([string[]]$AdbArgs) {
    if (-not $script:Adb) {
        throw "adb not found. Put platform-tools in $PSScriptRoot\platform-tools or D:\woa\platform-tools, or add adb to PATH."
    }
    $prev = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    try {
        $all  = & $script:Adb @AdbArgs 2>&1
        $code = $LASTEXITCODE
    } finally { $ErrorActionPreference = $prev }
    $stdout = @($all | Where-Object { $_ -isnot [System.Management.Automation.ErrorRecord] } | ForEach-Object { "$_" })
    $stderr = @($all | Where-Object { $_ -is    [System.Management.Automation.ErrorRecord] } | ForEach-Object { "$_" })
    [pscustomobject]@{ Out = ($stdout -join "`n").Trim(); Err = ($stderr -join "`n").Trim(); Code = $code }
}

function Invoke-Adb {
    param([Parameter(ValueFromRemainingArguments)][string[]]$AdbArgs)
    $r = Invoke-AdbRaw $AdbArgs
    if ($r.Code -ne 0) { throw "adb $($AdbArgs -join ' ') failed (exit $($r.Code)):`n$($r.Out)`n$($r.Err)" }
    return $r.Out
}

function Invoke-PhoneShell([string]$Command) {
    $r = Invoke-AdbRaw @("shell", $Command)
    if ($r.Code -ne 0) { throw "adb shell '$Command' failed (exit $($r.Code)):`n$($r.Out)`n$($r.Err)" }
    return $r.Out
}

# Exynos 990 phones these scripts support (firmware/devices.toml). Key: TWRP's
# ro.product.device; Model: the start of ro.boot.bootloader (e.g. G780FXXSOFYJ1).
$script:Devices = [ordered]@{
    r8s    = @{ Name = "Galaxy S20 FE";       Model = "G780F"; Tested = $true  }
    x1slte = @{ Name = "Galaxy S20";          Model = "G980F"; Tested = $false }
    x1s    = @{ Name = "Galaxy S20 5G";       Model = "G981B"; Tested = $false }
    y2slte = @{ Name = "Galaxy S20+";         Model = "G985F"; Tested = $false }
    y2s    = @{ Name = "Galaxy S20+ 5G";      Model = "G986B"; Tested = $false }
    z3s    = @{ Name = "Galaxy S20 Ultra 5G"; Model = "G988B"; Tested = $false }
}
$script:Device = $null   # codename, set by Assert-R8sInRecovery

# Codename of the phone in TWRP, from ro.product.device, else from the bootloader version.
function Get-PhoneCodename([string]$ProductDevice, [string]$Bootloader) {
    $d = $ProductDevice.Trim().ToLower()
    if ($script:Devices.Contains($d)) { return $d }
    foreach ($k in $script:Devices.Keys) {
        if ($Bootloader.ToUpper().StartsWith($script:Devices[$k].Model)) { return $k }
    }
    return $null
}

# Checks the phone is in TWRP and is a supported Exynos 990 S20. Sets $script:Device and
# returns the bootloader version. (Name kept from when only r8s was supported.)
function Assert-R8sInRecovery {
    Write-Host "Using adb: $script:Adb"
    $r = Invoke-AdbRaw @("get-state")
    if ($r.Out -ne "recovery") {
        $devices = (Invoke-AdbRaw @("devices")).Out
        throw "Phone is not in TWRP (adb state: '$($r.Out)' $($r.Err)).`nadb devices:`n$devices`nBoot TWRP, plug in USB, and retry."
    }

    $device = Invoke-PhoneShell "getprop ro.product.device"
    $bl = Invoke-PhoneShell "getprop ro.boot.bootloader"
    $code = Get-PhoneCodename $device $bl
    if (-not $code) {
        $list = ($script:Devices.Keys | ForEach-Object { "$_ ($($script:Devices[$_].Name), SM-$($script:Devices[$_].Model))" }) -join ", "
        throw "Connected device is '$device' (bootloader '$bl'), not a supported Exynos 990 phone: $list. Refusing to continue."
    }
    $script:Device = $code
    Write-Host "Device: $code ($($script:Devices[$code].Name))  Bootloader: $bl"
    if (-not $script:Devices[$code].Tested) {
        Write-Warning "$($script:Devices[$code].Name) support is untested: the UEFI and drivers are built for it, but nobody has booted Windows on one yet."
    }
    return $bl
}

# The UEFI ESP image for this phone (Shell + R8sDiag + R8sTrace). Its content is the same
# for every device, so any build's esp-*.img.gz works; this phone's own is preferred.
function Find-EspImage([string]$Flavor = "RELEASE") {
    $dev = if ($script:Device) { $script:Device } else { "r8s" }
    $candidates = @(
        "$script:DefaultDataDir\out\esp-$dev.img.gz",
        "$script:DefaultDataDir\Mu-$dev-$Flavor\esp-$dev.img.gz",
        "$script:DefaultDataDir\Mu-$dev-RELEASE\esp-$dev.img.gz"
    )
    foreach ($k in $script:Devices.Keys) {
        $candidates += "$script:DefaultDataDir\Mu-$k-$Flavor\esp-$k.img.gz", "$script:DefaultDataDir\Mu-$k-RELEASE\esp-$k.img.gz"
    }
    foreach ($c in $candidates) { if (Test-Path $c) { return $c } }
    throw "No ESP image found (looked for esp-$dev.img.gz in $script:DefaultDataDir\out and $script:DefaultDataDir\Mu-$dev-$Flavor). It comes with the GitHub Actions UEFI build; pass -EspImage."
}

function Get-PartitionNode([string]$Name) {
    $node = Invoke-PhoneShell "readlink -f /dev/block/by-name/$Name"
    if (-not $node -or $node -notmatch "^/dev/block/") { throw "Partition '$Name' not found." }
    return $node
}

# WOA_YES=1 (set by the installer app, which asked the user once up front) answers YES.
function Confirm-Danger([string]$What) {
    Write-Warning $What
    if ($env:WOA_YES -eq "1") { Write-Host "Type YES to continue: YES (installer)"; return }
    $answer = Read-Host "Type YES to continue"
    if ($answer -ne "YES") { throw "Aborted by user." }
}
