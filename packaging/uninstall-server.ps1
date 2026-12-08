param(
    [string]$InstallRoot = "",
    [switch]$AfterRestart
)

$ErrorActionPreference = "Stop"
if ([string]::IsNullOrWhiteSpace($InstallRoot)) {
    $deploymentDirectory = Get-Item -LiteralPath $PSScriptRoot -ErrorAction Stop
    if ($deploymentDirectory.Name -ne "deployment" -or
        $null -eq $deploymentDirectory.Parent -or
        $deploymentDirectory.Parent.Name -ne "docs" -or
        $null -eq $deploymentDirectory.Parent.Parent) {
        throw "InstallRoot must be supplied outside the installed docs\deployment layout."
    }
    $InstallRoot = $deploymentDirectory.Parent.Parent.FullName
}
if (-not [IO.Path]::IsPathRooted($InstallRoot)) {
    throw "InstallRoot must be an absolute NSTU installation directory."
}
$installRoot = [IO.Path]::GetFullPath($InstallRoot).TrimEnd('\')
$uninstaller = Join-Path $installRoot "Uninstall.exe"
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
            $installRoot, [StringComparison]::OrdinalIgnoreCase)) {
            throw "InstallRoot does not match the registered NSTU installation."
        }
    } finally {
        if ($null -ne $key) { $key.Dispose() }
    }
} finally {
    $baseKey.Dispose()
}
# Use the same checked cleanup and reboot contract as direct NSIS removal.
$arguments = "/S /ROLE=Server"
if ($AfterRestart) { $arguments += " /AFTERRESTART=1" }
$result = Start-Process -FilePath $uninstaller -ArgumentList $arguments -Wait -PassThru
if ($result.ExitCode -notin @(0, 3010)) {
    throw "NSTU server removal failed with exit code $($result.ExitCode)."
}
if ($result.ExitCode -eq 3010) {
    Write-Host "NSTU removal is pending. Restart Windows to complete it."
}
exit $result.ExitCode
