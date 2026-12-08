param(
    [string]$InstallRoot = "",
    [switch]$AfterRestart
)

$ErrorActionPreference = "Stop"
if ([string]::IsNullOrWhiteSpace($InstallRoot)) {
    $InstallRoot = $PSScriptRoot
}
if (-not [IO.Path]::IsPathRooted($InstallRoot)) {
    throw "InstallRoot must be an absolute NSTU client directory."
}
$clientRoot = [IO.Path]::GetFullPath($InstallRoot).TrimEnd('\')
if ((Split-Path -Leaf $clientRoot) -ne "client") {
    throw "InstallRoot must be the installed client directory."
}
$packageRoot = Split-Path -Parent $clientRoot
$uninstaller = Join-Path $packageRoot "Uninstall.exe"
if (-not (Test-Path -LiteralPath $uninstaller -PathType Leaf)) {
    throw "The installed unified uninstaller was not found: $uninstaller"
}
$baseKey = [Microsoft.Win32.RegistryKey]::OpenBaseKey(
    [Microsoft.Win32.RegistryHive]::LocalMachine,
    [Microsoft.Win32.RegistryView]::Registry64)
try {
    $key = $baseKey.OpenSubKey("Software\Microsoft\Windows\CurrentVersion\Uninstall\NSTU", $false)
    try {
        if ($null -eq $key -or -not [string]::Equals(
            [IO.Path]::GetFullPath([string]$key.GetValue("InstallLocation", "")).TrimEnd('\'),
            $packageRoot, [StringComparison]::OrdinalIgnoreCase)) {
            throw "InstallRoot does not match the registered NSTU installation."
        }
    } finally {
        if ($null -ne $key) { $key.Dispose() }
    }
} finally {
    $baseKey.Dispose()
}
# NSIS owns service, process, firewall, file and deferred-removal checks.
$arguments = "/S /ROLE=Client"
if ($AfterRestart) { $arguments += " /AFTERRESTART=1" }
$result = Start-Process -FilePath $uninstaller -ArgumentList $arguments -Wait -PassThru
if ($result.ExitCode -notin @(0, 3010)) {
    throw "NSTU client removal failed with exit code $($result.ExitCode)."
}
if ($result.ExitCode -eq 3010) {
    Write-Host "NSTU removal is pending. Restart Windows to complete it."
}
exit $result.ExitCode
