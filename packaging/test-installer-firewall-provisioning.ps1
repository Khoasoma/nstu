[CmdletBinding()]
param()

$ErrorActionPreference = "Stop"

function Assert-Condition {
    param(
        [Parameter(Mandatory = $true)][bool]$Condition,
        [Parameter(Mandatory = $true)][string]$Message
    )
    if (-not $Condition) {
        throw "ASSERTION FAILED: $Message"
    }
    Write-Host "PASS: $Message"
}

$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$templatePath = Join-Path $scriptDir "nstu-installer.nsi.in"

Assert-Condition (Test-Path -LiteralPath $templatePath) `
    "Installer template exists at $templatePath"

$content = Get-Content -LiteralPath $templatePath -Raw

foreach ($name in @(
    'uninstall-client-service.ps1', 'uninstall-server.ps1',
    'stage-uninstall.ps1', 'finalize-uninstall.ps1',
    'test-installer-firewall-provisioning.ps1'
)) {
    $tokens = $null
    $parseErrors = $null
    [void][System.Management.Automation.Language.Parser]::ParseFile(
        (Join-Path $scriptDir $name), [ref]$tokens, [ref]$parseErrors)
    Assert-Condition ($parseErrors.Count -eq 0) `
        "PowerShell syntax is valid: $name ($parseErrors)"
}

# 1. TCP Inbound Rule Verification
Assert-Condition ($content -match 'netsh\.exe advfirewall firewall add rule name="NSTU Server \(TCP-In\)"') `
    "Installer provisions 'NSTU Server (TCP-In)' rule"

Assert-Condition ($content -match 'name="NSTU Server \(TCP-In\)" dir=in action=allow program="\$INSTDIR\\server\\nstu-server\.exe" protocol=TCP localport=47001 profile=private,domain enable=yes') `
    "TCP rule matches exact least-privilege specification (port 47001, private/domain profiles, scoped to nstu-server.exe)"

# 2. UDP Discovery Inbound Rule Verification
Assert-Condition ($content -match 'netsh\.exe advfirewall firewall add rule name="NSTU Server Discovery \(UDP-In\)"') `
    "Installer provisions 'NSTU Server Discovery (UDP-In)' rule"

Assert-Condition ($content -match 'name="NSTU Server Discovery \(UDP-In\)" dir=in action=allow program="\$INSTDIR\\server\\nstu-server\.exe" protocol=UDP localport=47001 profile=private,domain enable=yes') `
    "UDP rule matches exact least-privilege specification (port 47001, private/domain profiles, scoped to nstu-server.exe)"

# 3. Least-Privilege Profile Check: 'public' profile must NEVER be granted
Assert-Condition ($content -notmatch 'name="NSTU Server.*profile=.*public') `
    "Public profile is never permitted for inbound firewall rules"

# 4. Follow the abort branch without executing any installer commands.
Assert-Condition ($content -match 'nstu_server_abort:[\s\S]*?delete rule name="NSTU Server \(TCP-In\)"[\s\S]*?delete rule name="NSTU Server Discovery \(UDP-In\)"') `
    "Fresh server install abort has TCP and UDP firewall cleanup"

function Get-AbortFirewallDeletes {
    param([string]$IsUpdate)

    $abortBlock = [regex]::Match($content,
        '(?s)nstu_server_abort:(.*?)nstu_server_done:').Groups[1].Value
    $lines = @($abortBlock -split '\r?\n' | ForEach-Object { $_.Trim() })
    $deleted = @()
    for ($pc = 0; $pc -lt $lines.Count; $pc++) {
        $line = $lines[$pc]
        if ($line -match '^StrCmp \$IsUpdate "1" (\w+)(?: (\w+|0))?$') {
            $target = if ($IsUpdate -eq '1') { $matches[1] } else { $matches[2] }
            if ($target -and $target -ne '0') {
                $index = [Array]::IndexOf($lines, $target + ':')
                if ($index -lt 0) { throw "Unknown abort label: $target" }
                $pc = $index
            }
        } elseif ($line -match '^nsExec::ExecToStack .*delete rule name="([^"]+)"') {
            $deleted += $matches[1]
        } elseif ($line -eq 'Abort') {
            break
        } elseif ($line -and $line -notmatch '^(;|Pop |RMDir |\w+:$)') {
            throw "Unsupported abort instruction: $line"
        }
    }
    return $deleted
}
Assert-Condition (@(Get-AbortFirewallDeletes -IsUpdate '1').Count -eq 0) `
    "Aborted server updates preserve both existing firewall rules"
Assert-Condition ((@(Get-AbortFirewallDeletes -IsUpdate '0') -join '|') -eq
    'NSTU Server (TCP-In)|NSTU Server Discovery (UDP-In)') `
    "Aborted fresh server installs delete both firewall rules"

# 5. Uninstall Cleanup Verification
Assert-Condition ($content -match 'nstu_uninstall_server:[\s\S]*?delete rule name="NSTU Server \(TCP-In\)"[\s\S]*?delete rule name="NSTU Server Discovery \(UDP-In\)"') `
    "Server uninstaller deletes TCP and UDP firewall rules"

# Interpret just the path-comparison instructions; never run the installer.
function Test-DataRootOverlap {
    param([string]$DataRoot, [string]$InstallRoot)

    $block = [regex]::Match($content,
        '(?s)nstu_data_root_known:(.*?)\s+Return').Groups[1].Value
    $lines = @($block -split '\r?\n' | ForEach-Object { $_.Trim() })
    $registers = @{ '0' = $DataRoot; '1' = $InstallRoot; 'NSIS_MAX_STRLEN' = '1024' }
    for ($pc = 0; $pc -lt $lines.Count; $pc++) {
        $line = $lines[$pc]
        $target = $null
        if (-not $line -or $line -match '^(;|\w+:$)') { continue }
        $args = @([regex]::Matches($line, '"([^"]*)"|([^ ]+)') | ForEach-Object {
            $value = if ($_.Groups[1].Success) { $_.Groups[1].Value } else { $_.Value }
            [regex]::Replace($value, '\$(\w+)|\$\{(\w+)\}', {
                param($match)
                $key = $match.Groups[1].Value + $match.Groups[2].Value
                [string]$registers[$key]
            })
        })
        if ($line -match '^System::Call .*GetFullPathNameW') {
            $registers['2'] = '1'
        } elseif ($line -match '^System::Call .*lstrcmpiW\(w r(\d), w r(\d)\) i \.r(\d)') {
            $registers[$matches[3]] = [string][string]::Compare(
                $registers[$matches[1]], $registers[$matches[2]],
                [StringComparison]::OrdinalIgnoreCase)
        } elseif ($line -match '^StrCpy \$(\w+)') {
            $destination = $matches[1]
            $value = $args[2]
            $offset = if ($args.Count -gt 4) { [int]$args[4] } else { 0 }
            if ($offset -lt 0) { $offset += $value.Length }
            $value = $value.Substring($offset)
            if ($args.Count -gt 3) {
                $length = [int]$args[3]
                if ($length -lt 0) { $length += $value.Length }
                $value = $value.Substring(0, [Math]::Min($length, $value.Length))
            }
            $registers[$destination] = $value
        } elseif ($line -match '^StrLen \$(\w+)') {
            $registers[$matches[1]] = [string]$args[2].Length
        } elseif ($args[0] -eq 'StrCmp') {
            $target = if ($args[1] -eq $args[2]) { $args[3] } elseif ($args.Count -gt 4) { $args[4] }
        } elseif ($args[0] -eq 'Goto') {
            $target = $args[1]
        } else {
            throw "Unsupported path instruction: $line"
        }
        if ($target -eq 'nstu_data_root_overlap') { return $true }
        if ($target -and $target -ne '0') {
            $index = [Array]::IndexOf($lines, $target + ':')
            if ($index -lt 0) { throw "Unknown path label: $target" }
            $pc = $index
        }
    }
    return $false
}
foreach ($case in @(
    @('C:\ProgramData\NSTU', 'C:\ProgramData\NSTU-backup', $false),
    @('C:\ProgramData\NSTU-backup', 'C:\ProgramData\NSTU', $false),
    @('C:\NSTU\\', 'c:\nstu', $true),
    @('C:\NSTU\data', 'c:\nstu\', $true),
    @('C:\NSTU\', 'c:\nstu\client', $true),
    @('C:\', 'C:\NSTU', $true),
    @('D:\NSTU', 'C:\NSTU', $false)
)) {
    Assert-Condition ((Test-DataRootOverlap $case[0] $case[1]) -eq $case[2]) `
        "DataRoot overlap: '$($case[0])' vs '$($case[1])' is $($case[2])"
}

Assert-Condition ($content -match 'finalize-uninstall\.ps1"[^\r\n]* -Complete') `
    "Canonical uninstaller invokes checked finalization with -Complete"
Assert-Condition ($content -match 'stage-uninstall\.ps1' -and
    $content -match '/AFTERRESTART=') `
    "Canonical uninstaller supports conditional staged removal"
foreach ($name in @('nstu-agent', 'nstu-server')) {
    Assert-Condition ($content.Contains('taskkill.exe /F /IM ' + $name + '.exe /T')) `
        "Canonical uninstaller terminates $name before file cleanup"
}
Assert-Condition ($content -match 'NSTUClientService' -and $content -match '1060') `
    "Missing service binary has an idempotent legacy service fallback"
foreach ($name in @('uninstall-client-service.ps1', 'uninstall-server.ps1')) {
    $entryPoint = Get-Content -LiteralPath (Join-Path $scriptDir $name) -Raw
    Assert-Condition ($entryPoint -match 'Start-Process' -and
        $entryPoint -match 'Uninstall\.exe' -and $entryPoint -match '-Wait' -and
        $entryPoint -notmatch 'must be staged by the unified uninstaller') `
        "$name waits for the canonical uninstaller without requiring a reboot"
}

# Load only these production functions into a scope with harmless OS substitutes.
# The entry points themselves must never run on the developer machine.
& {
    $tokens = $null
    $errors = $null
    foreach ($pair in @(
        @('finalize-uninstall.ps1', 'Assert-NstuCleanup'),
        @('stage-uninstall.ps1', 'Test-NstuRestartRequired')
    )) {
        $ast = [System.Management.Automation.Language.Parser]::ParseFile(
            (Join-Path $scriptDir $pair[0]), [ref]$tokens, [ref]$errors)
        $function = $ast.Find({ param($node)
            $node -is [System.Management.Automation.Language.FunctionDefinitionAst] -and
            $node.Name -eq $pair[1]
        }, $true)
        Assert-Condition ($null -ne $function) "Production cleanup/reboot check exists: $($pair[1])"
        . ([scriptblock]::Create($function.Extent.Text))
    }
    function Test-Path { param($LiteralPath) return $LiteralPath -eq $remainingPath }
    function sc.exe { param($Operation, $Name) $global:LASTEXITCODE = $serviceResults[$Name] }
    function Get-Process { return $testProcesses }
    function Get-CimInstance {
        if ($null -ne $queryException) { throw $queryException }
        if ($queryFailure) { throw "simulated UWF query failure" }
        return $filterResult
    }
    function Test-CleanupRejected {
        try { Assert-NstuCleanup -Root 'C:\NSTU' -InstallRole Client; return $false }
        catch { return $true }
    }
    $remainingPath = ''
    $testProcesses = @()
    $serviceResults = @{ 'nstu-service' = 1060; 'NSTUClientService' = 1060 }
    $queryException = $null
    $queryFailure = $false
    $filterResult = $null
    $savedLastExitCode = $global:LASTEXITCODE
    try {
        foreach ($name in @('client', 'server', 'diagnostics')) {
            $remainingPath = 'C:\NSTU\' + $name
            Assert-Condition (Test-CleanupRejected) "Finalizer refuses remaining $name files"
        }
        $remainingPath = ''
        foreach ($name in @('nstu-service', 'NSTUClientService')) {
            foreach ($status in @(0, 1072, 5)) {
                $serviceResults[$name] = $status
                Assert-Condition (Test-CleanupRejected) "Finalizer refuses $name query status $status"
            }
            $serviceResults[$name] = 1060
        }
        Assert-Condition (-not (Test-CleanupRejected)) 'Finalizer accepts verified payload and service absence'
        foreach ($case in @(
            @('C:\NSTU\client\nstu-agent.exe', $true),
            @('C:\NSTU-backup\server\nstu-server.exe', $false),
            @('', $true)
        )) {
            $testProcess = [pscustomobject]@{ Id = 123; Path = $case[0] }
            $testProcess | Add-Member -MemberType ScriptMethod -Name Dispose -Value {}
            $testProcesses = @($testProcess)
            Assert-Condition ((Test-CleanupRejected) -eq $case[1]) `
                "Finalizer process check: '$($case[0])' rejected=$($case[1])"
        }
    } finally {
        $global:LASTEXITCODE = if ($null -eq $savedLastExitCode) { 0 } else { $savedLastExitCode }
    }
    foreach ($case in @(
        @($false, $false, $false, $false),
        @($false, $false, $true, $true),
        @($true, $false, $false, $true)
    )) {
        $filterResult = [pscustomobject]@{ CurrentEnabled = $case[0]; NextEnabled = $case[1] }
        Assert-Condition ((Test-NstuRestartRequired -PendingReboot:$case[2]) -eq $case[3]) `
            "Deferred decision: current=$($case[0]), next=$($case[1]), pending=$($case[2]) -> $($case[3])"
    }
    foreach ($filterResult in @(
        [pscustomobject]@{ CurrentEnabled = $false; NextEnabled = $true },
        [pscustomobject]@{ CurrentEnabled = $true; NextEnabled = $true },
        [pscustomobject]@{ CurrentEnabled = $null; NextEnabled = $false }
    )) {
        $rejected = $false
        try { [void](Test-NstuRestartRequired) } catch { $rejected = $true }
        Assert-Condition $rejected 'Unknown or next-enabled UWF state prevents removal'
    }
    $queryFailure = $true
    $rejected = $false
    try { [void](Test-NstuRestartRequired) } catch { $rejected = $true }
    Assert-Condition $rejected 'UWF query failures prevent removal'
    $queryFailure = $false
    foreach ($case in @(
        @([Microsoft.Management.Infrastructure.NativeErrorCode]::InvalidNamespace, $false),
        @([Microsoft.Management.Infrastructure.NativeErrorCode]::InvalidClass, $false),
        @([Microsoft.Management.Infrastructure.NativeErrorCode]::AccessDenied, $true)
    )) {
        $queryException = [Microsoft.Management.Infrastructure.CimException]::new('simulated CIM failure')
        # The public constructor cannot set the native result; set only that property in this fixture.
        [Microsoft.Management.Infrastructure.CimException].GetProperty('NativeErrorCode').SetValue(
            $queryException, $case[0])
        $rejected = $false
        $requiresReboot = $null
        try { $requiresReboot = Test-NstuRestartRequired } catch { $rejected = $true }
        Assert-Condition ($rejected -eq $case[1] -and ($rejected -or $requiresReboot -eq $false)) `
            "UWF native query error $($case[0]) rejected=$($case[1])"
    }
}
$finalizer = Get-Content -LiteralPath (Join-Path $scriptDir 'finalize-uninstall.ps1') -Raw
$cleanupCheck = $finalizer.IndexOf('Assert-NstuCleanup -Root')
Assert-Condition ($cleanupCheck -gt $finalizer.IndexOf('if (-not $Complete) { return }') -and
    $finalizer.IndexOf('.DeleteSubKeyTree(') -gt $cleanupCheck -and
    $finalizer.IndexOf('Remove-Item -LiteralPath $statePath') -gt $cleanupCheck) `
    'Registry and staged identity deletion follow checked completion'
Assert-Condition ($content -notmatch 'DeleteRegKey HKLM "Software\\NSTU"' -and
    $content -notmatch 'RMDir /r /REBOOTOK') `
    'NSIS retains identity and retries locked payloads through checked staging'
Write-Host "All installer firewall and uninstall contract assertions passed successfully."

