param(
    [Parameter(Mandatory = $true)][ValidateSet("Client", "Server")]
    [string]$Role,
    [Parameter(Mandatory = $true)][string]$InstallRoot,
    [switch]$AfterRestart,
    [switch]$Complete
)

$ErrorActionPreference = "Stop"
$taskName = "NSTU-FinalizeUninstall"
$statePath = Join-Path (Join-Path $env:ProgramData "NSTU") "uninstall-state.json"

function Assert-NstuCleanup {
    param([string]$Root, [string]$InstallRole)

    foreach ($directory in @("client", "server", "diagnostics")) {
        if (Test-Path -LiteralPath (Join-Path $Root $directory)) {
            throw "NSTU package directory remains: $directory"
        }
    }
    if ($InstallRole -eq "Client") {
        foreach ($name in @("nstu-service", "NSTUClientService")) {
            & sc.exe query $name | Out-Null
            if ($LASTEXITCODE -ne 1060) {
                throw "Service '$name' is still registered or could not be checked (exit $LASTEXITCODE)."
            }
        }
    }
    $queryErrors = @()
    $processes = @(Get-Process -Name "nstu-agent", "nstu-service", "nstu-server", "nstu-diagnostics" `
        -ErrorAction SilentlyContinue -ErrorVariable +queryErrors)
    if (@($queryErrors | Where-Object {
        $_.FullyQualifiedErrorId -notlike "NoProcessFoundForGivenName*"
    }).Count -gt 0) {
        throw "Unable to verify NSTU process cleanup."
    }
    foreach ($process in $processes) {
        try {
            if ([string]::IsNullOrWhiteSpace($process.Path) -or
                [IO.Path]::GetFullPath($process.Path).StartsWith(
                    $Root + '\', [StringComparison]::OrdinalIgnoreCase)) {
                throw "NSTU process $($process.Id) is still running or its path cannot be verified."
            }
        } finally {
            $process.Dispose()
        }
    }
}

$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = [Security.Principal.WindowsPrincipal]::new($identity)
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw "NSTU removal requires Administrator privileges."
}
if (-not [IO.Path]::IsPathRooted($InstallRoot)) {
    throw "InstallRoot must be an absolute NSTU installation directory."
}
$expectedRoot = [IO.Path]::GetFullPath($InstallRoot).TrimEnd('\')
if ($expectedRoot -eq [IO.Path]::GetPathRoot($expectedRoot).TrimEnd('\')) {
    throw "InstallRoot must not be a drive root."
}
$baseKey = [Microsoft.Win32.RegistryKey]::OpenBaseKey(
    [Microsoft.Win32.RegistryHive]::LocalMachine,
    [Microsoft.Win32.RegistryView]::Registry64)
try {
    $nstuKey = $baseKey.OpenSubKey("Software\NSTU", $false)
    $uninstallKey = $baseKey.OpenSubKey(
        "Software\Microsoft\Windows\CurrentVersion\Uninstall\NSTU", $false)
    try {
        if ($null -eq $nstuKey -or $null -eq $uninstallKey -or
            [string]$nstuKey.GetValue("InstallRole", "") -ne $Role -or
            -not [string]::Equals([IO.Path]::GetFullPath(
                [string]$uninstallKey.GetValue("InstallLocation", "")).TrimEnd('\'),
                $expectedRoot, [StringComparison]::OrdinalIgnoreCase)) {
            throw "The registered NSTU installation does not match this role and path."
        }
        if ($Role -eq "Client" -and [int]$nstuKey.GetValue("Frozen", 0) -ne 0) {
            throw "Disable Managed mode before uninstalling NSTU."
        }
        $dataRoot = [string]$nstuKey.GetValue("DataRoot", (Join-Path $env:ProgramData "NSTU"))
        if ([string]::IsNullOrEmpty($dataRoot)) { $dataRoot = Join-Path $env:ProgramData "NSTU" }
        $dataRoot = [IO.Path]::GetFullPath($dataRoot).TrimEnd('\')
        if ($dataRoot -eq $expectedRoot -or
            $dataRoot.StartsWith($expectedRoot + '\', [StringComparison]::OrdinalIgnoreCase) -or
            $expectedRoot.StartsWith($dataRoot + '\', [StringComparison]::OrdinalIgnoreCase)) {
            throw "NSTU DataRoot overlaps the installation directory; no files were changed."
        }
    } finally {
        if ($null -ne $nstuKey) { $nstuKey.Dispose() }
        if ($null -ne $uninstallKey) { $uninstallKey.Dispose() }
    }
} finally {
    $baseKey.Dispose()
}

$state = $null
if (Test-Path -LiteralPath $statePath -PathType Leaf) {
    $state = Get-Content -LiteralPath $statePath -Raw | ConvertFrom-Json
    $stagedRoot = [IO.Path]::GetFullPath([string]$state.install_root).TrimEnd('\')
    if ([int]$state.schema -ne 2 -or [string]$state.role -ne $Role -or
        -not [string]::Equals($stagedRoot, $expectedRoot, [StringComparison]::OrdinalIgnoreCase) -or
        -not [string]::Equals([string]$state.uninstaller, (Join-Path $expectedRoot "Uninstall.exe"),
            [StringComparison]::OrdinalIgnoreCase)) {
        throw "The staged removal does not match this installation."
    }
    if (-not $AfterRestart) {
        throw "NSTU removal is already staged. Restart Windows to continue."
    }
}
if ($AfterRestart) {
    if ($identity.User.Value -ne "S-1-5-18" -or $null -eq $state) {
        throw "Staged NSTU removal must run as LocalSystem with saved state after a Windows restart."
    }
    $stagedBootUtc = [DateTimeOffset]::Parse([string]$state.boot_utc,
        [Globalization.CultureInfo]::InvariantCulture)
    $currentBootUtc = [DateTimeOffset](Get-CimInstance Win32_OperatingSystem `
        -ErrorAction Stop).LastBootUpTime.ToUniversalTime()
    if ($currentBootUtc -le $stagedBootUtc.AddSeconds(1)) {
        throw "Windows has not restarted since NSTU removal was staged."
    }
}
if (-not $Complete) { return }

# This check precedes every deletion of uninstall identity, including immediate removal.
Assert-NstuCleanup -Root $expectedRoot -InstallRole $Role
$tasks = @(Get-ScheduledTask -TaskPath "\" -ErrorAction Stop | Where-Object {
    $_.TaskName -eq $taskName
})
if ($tasks.Count -gt 0 -and $null -eq $state) {
    throw "A removal task exists without matching staged state; uninstall identity was retained."
}
try {
    foreach ($name in @("uninstall-server.ps1", "stage-uninstall.ps1", "finalize-uninstall.ps1")) {
        $path = Join-Path $expectedRoot ("docs\deployment\" + $name)
        if (Test-Path -LiteralPath $path) {
            Remove-Item -LiteralPath $path -Force -ErrorAction Stop
        }
    }
} catch {
    Write-Warning "NSTU cleanup helpers are locked; removal needs another Windows restart."
    exit 3010
}
if ($tasks.Count -gt 0) {
    Unregister-ScheduledTask -TaskName $taskName -TaskPath "\" -Confirm:$false -ErrorAction Stop
}
try {
    # Keep the recovery entry point until all other package files are gone.
    Remove-Item -LiteralPath (Join-Path $expectedRoot "Uninstall.exe") -Force -ErrorAction Stop
} catch {
    Write-Warning "The installed uninstaller is locked; removal needs another Windows restart."
    exit 3010
}
$baseKey = [Microsoft.Win32.RegistryKey]::OpenBaseKey(
    [Microsoft.Win32.RegistryHive]::LocalMachine,
    [Microsoft.Win32.RegistryView]::Registry64)
try {
    $baseKey.DeleteSubKeyTree("Software\Microsoft\Windows\CurrentVersion\Uninstall\NSTU", $false)
    $baseKey.DeleteSubKeyTree("Software\NSTU", $false)
} finally {
    $baseKey.Dispose()
}
if ($null -ne $state) {
    Remove-Item -LiteralPath $statePath -Force -ErrorAction Stop
}
exit 0
