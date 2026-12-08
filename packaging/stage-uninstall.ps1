param(
    [Parameter(Mandatory = $true)][ValidateSet("Client", "Server")]
    [string]$Role,
    [Parameter(Mandatory = $true)][string]$InstallRoot,
    [Parameter(Mandatory = $true)][string]$UninstallerPath,
    [switch]$AfterRestart,
    [switch]$PendingReboot
)

$ErrorActionPreference = "Stop"
$taskName = "NSTU-FinalizeUninstall"
$stateRoot = Join-Path $env:ProgramData "NSTU"
$statePath = Join-Path $stateRoot "uninstall-state.json"

if (-not [IO.Path]::IsPathRooted($InstallRoot) -or
    -not [IO.Path]::IsPathRooted($UninstallerPath)) {
    throw "InstallRoot and UninstallerPath must be absolute paths."
}
$installRootFull = [IO.Path]::GetFullPath($InstallRoot).TrimEnd('\')
$uninstallerFull = [IO.Path]::GetFullPath($UninstallerPath)
$installRootName = [IO.Path]::GetPathRoot($installRootFull)
if ([string]::IsNullOrWhiteSpace($installRootName) -or
    $installRootFull -eq $installRootName.TrimEnd('\')) {
    throw "InstallRoot must be an absolute NSTU installation directory, not a drive root."
}
if (-not [string]::Equals($uninstallerFull, (Join-Path $installRootFull "Uninstall.exe"),
                          [StringComparison]::OrdinalIgnoreCase)) {
    throw "UninstallerPath must be the installed Uninstall.exe below InstallRoot."
}
if (-not (Test-Path -LiteralPath $uninstallerFull -PathType Leaf)) {
    throw "Installed uninstaller was not found: $uninstallerFull"
}

$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = [Security.Principal.WindowsPrincipal]::new($identity)
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw "Staging NSTU removal requires Administrator privileges."
}

$finalizeScript = Join-Path $PSScriptRoot "finalize-uninstall.ps1"
& $finalizeScript -Role $Role -InstallRoot $installRootFull -AfterRestart:$AfterRestart

$active = [Collections.Generic.List[string]]::new()
foreach ($name in @("DFServ", "DeepFrz")) {
    $service = $null
    try {
        $service = Get-Service -Name $name -ErrorAction Stop
    } catch {
        if ($_.FullyQualifiedErrorId -like "NoServiceFoundForGivenName*" -or
            $_.Exception.Message -match "cannot find any service with service name") {
            continue
        }
        throw "Unable to query Deep Freeze service '$name': $($_.Exception.Message)"
    }
    try {
        if ($service.Status -ne "Stopped" -or
            $service.StartType -ne "Disabled") {
            [void]$active.Add($name)
        }
    } finally {
        $service.Dispose()
    }
}
if ($active.Count -gt 0) {
    throw "Deep Freeze protection appears active. Boot Thawed, disable protection, and retry."
}

function Test-NstuRestartRequired {
    param([switch]$PendingReboot)

    $requiresRestart = [bool]$PendingReboot
    try {
        $filter = Get-CimInstance -Namespace "root\standardcimv2\embedded" `
            -ClassName UWF_Filter -ErrorAction Stop
        if ($null -eq $filter -or $filter.CurrentEnabled -isnot [bool] -or
            $filter.NextEnabled -isnot [bool]) {
            throw "Unable to determine current and next-session UWF protection."
        }
        if ($filter.NextEnabled) {
            throw "Disable UWF protection for the next Windows session before uninstalling NSTU."
        }
        $requiresRestart = $requiresRestart -or $filter.CurrentEnabled
    } catch [Microsoft.Management.Infrastructure.CimException] {
        if ($_.Exception.NativeErrorCode -notin @("InvalidNamespace", "InvalidClass")) { throw }
    }
    return $requiresRestart
}
if (-not (Test-NstuRestartRequired -PendingReboot:$PendingReboot)) { exit 0 }

New-Item -ItemType Directory -Path $stateRoot -Force | Out-Null
$state = [ordered]@{
    schema = 2
    role = $Role
    install_root = $installRootFull
    uninstaller = $uninstallerFull
    staged_utc = [DateTimeOffset]::UtcNow.ToString("o")
    boot_utc = ([DateTimeOffset](Get-CimInstance Win32_OperatingSystem `
        -ErrorAction Stop).LastBootUpTime.ToUniversalTime()).ToString("o")
}
$temporaryState = $statePath + "." + [guid]::NewGuid().ToString("N") + ".tmp"
try {
    $state | ConvertTo-Json -Depth 5 |
        Set-Content -LiteralPath $temporaryState -Encoding UTF8
    $action = New-ScheduledTaskAction -Execute $state.uninstaller `
        -Argument "/S /AFTERRESTART=1"
    $trigger = New-ScheduledTaskTrigger -AtStartup
    $system = New-ScheduledTaskPrincipal -UserId "SYSTEM" `
        -LogonType ServiceAccount -RunLevel Highest
    Register-ScheduledTask -TaskName $taskName -TaskPath "\" -Action $action `
        -Trigger $trigger -Principal $system -Force | Out-Null
    Move-Item -LiteralPath $temporaryState -Destination $statePath -Force -ErrorAction Stop
} catch {
    Remove-Item -LiteralPath $temporaryState -Force -ErrorAction SilentlyContinue
    throw
}
Write-Host "NSTU removal is staged. Uninstall identity was retained. Restart Windows to continue."
exit 3010
