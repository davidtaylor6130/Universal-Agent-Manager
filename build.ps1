<#
.SYNOPSIS
Builds Universal Agent Manager for Windows. Run .\build.ps1 -Help for the options.
#>
# Windows PowerShell 5.1 runs this too, so keep to what it supports and to ASCII text.
param(
    [string]$RemoteRunnerArchiveDirectory = '',
    [switch]$Offline,
    [switch]$Yes,
    [string[]]$Without = @(),
    [switch]$SkipSshHelpers,
    [switch]$Help
)
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot

$providers = @(
    [ordered]@{ Id = 'gemini'; Name = 'Gemini CLI'; Flag = 'UAM_ENABLE_RUNTIME_GEMINI_CLI'; Enabled = $true }
    [ordered]@{ Id = 'codex'; Name = 'Codex CLI'; Flag = 'UAM_ENABLE_RUNTIME_CODEX_CLI'; Enabled = $true }
    [ordered]@{ Id = 'claude'; Name = 'Claude Code CLI'; Flag = 'UAM_ENABLE_RUNTIME_CLAUDE_CLI'; Enabled = $true }
    [ordered]@{ Id = 'opencode'; Name = 'OpenCode CLI'; Flag = 'UAM_ENABLE_RUNTIME_OPENCODE_CLI'; Enabled = $true }
    [ordered]@{ Id = 'copilot'; Name = 'GitHub Copilot CLI'; Flag = 'UAM_ENABLE_RUNTIME_COPILOT_CLI'; Enabled = $true }
    [ordered]@{ Id = 'antigravity'; Name = 'Antigravity CLI'; Flag = 'UAM_ENABLE_RUNTIME_ANTIGRAVITY_CLI'; Enabled = $true }
)

function Show-Help {
    Write-Host @'
Usage: .\build.ps1 [options]
If Windows blocks scripts: powershell -ExecutionPolicy Bypass -File build.ps1 [options]

Builds Universal Agent Manager for this computer into Builds\Release.
Without options it shows a menu first. It checks every tool it needs before it changes anything.

Options:
  -Yes                 Build straight away, with no menu and no questions.
  -Without NAME        Leave an AI provider out of the app and its SSH helpers. NAME is gemini,
                       codex, claude, opencode, copilot or antigravity. Separate several with commas.
  -SkipSshHelpers      Leave out the helpers UAM installs on Linux and Windows SSH hosts. UAM then
                       cannot set up or update an SSH host.
  -RemoteRunnerArchiveDirectory FOLDER
                       Take the SSH helpers from the three UAM-runner ZIP files in this folder
                       instead of downloading them.
  -Offline             Do not download SSH helpers. ZIP files you supply are then not checked
                       against the GitHub release, so use only ones you built or got from CI.
  -Help                Show this help.

Downloaded SSH helpers contain every provider. A build that leaves a provider out therefore has no
SSH helpers unless you supply ones built without it: -RemoteRunnerArchiveDirectory FOLDER -Offline
'@
}

function Stop-Build([string]$Message) {
    Write-Host ''
    Write-Host $Message
    exit 1
}

if ($Help -or $RemoteRunnerArchiveDirectory -in @('--help', '-h', '/?')) { Show-Help; exit 0 }

$known = ($providers | ForEach-Object { $_.Id }) -join ', '
foreach ($name in ($Without -split ',')) {
    $name = $name.Trim()
    if (-not $name) { continue }
    $match = $providers | Where-Object { $_.Id -eq $name }
    if (-not $match) { Stop-Build "Unknown provider '$name'. Choose from: $known." }
    $match.Enabled = $false
}
if (@($providers | Where-Object { $_.Enabled }).Count -eq 0) { Stop-Build 'At least one provider must stay in the build.' }

function Get-CacheValue([string]$Name) {
    if (Test-Path -LiteralPath 'Builds/CMakeCache.txt') {
        foreach ($line in Get-Content -LiteralPath 'Builds/CMakeCache.txt') {
            if ($line -match "^${Name}:[A-Z]+=(.*)$") { return $matches[1] }
        }
    }
    return ''
}

# Without -Offline only published helpers pass the check, and those contain every provider.
$ownHelpers = $RemoteRunnerArchiveDirectory -and $Offline

# A build folder set up without SSH has no use for helpers.
$sshHelpers = -not $SkipSshHelpers -and (Get-CacheValue 'UAM_ENABLE_SSH') -notin @('OFF', '0', 'NO', 'FALSE')

while (-not $Yes) {
    Write-Host ''
    Write-Host 'Universal Agent Manager build (Windows)'
    Write-Host 'AI providers. ON includes one, OFF leaves it out of the app and its SSH helpers:'
    for ($i = 0; $i -lt $providers.Count; $i++) {
        $state = if ($providers[$i].Enabled) { 'ON' } else { 'OFF' }
        Write-Host ('  {0}) [{1}] {2}' -f ($i + 1), $state, $providers[$i].Name)
    }
    $restricted = @($providers | Where-Object { -not $_.Enabled }).Count -gt 0
    Write-Host 'SSH helpers. ON lets UAM set up Linux and Windows SSH hosts; they are downloaded from the UAM release:'
    if (-not $sshHelpers) { Write-Host '  S) [OFF] SSH helpers' }
    elseif ($restricted -and -not $ownHelpers) { Write-Host '  S) [OFF] SSH helpers - left out, because the downloaded ones contain every provider (see -Help)' }
    else { Write-Host '  S) [ON] SSH helpers' }
    Write-Host '  B) Build - check the tools, then build the app with the choices above'
    Write-Host '  Q) Quit  - stop without changing anything'
    $choice = Read-Host 'Switch an option or build'
    # Redirected input that has ended keeps answering with nothing.
    if ($null -eq $choice -or ($choice -eq '' -and [Console]::IsInputRedirected)) { Stop-Build 'The menu got no answer. Use .\build.ps1 -Yes to build without it; -Help lists the options.' }
    $choice = $choice.Trim()

    if ($choice -match '^[1-6]$') {
        $index = [int]$choice - 1
        if ($providers[$index].Enabled -and @($providers | Where-Object { $_.Enabled }).Count -eq 1) {
            Write-Host 'At least one provider must stay ON.'
        } else {
            $providers[$index].Enabled = -not $providers[$index].Enabled
        }
        continue
    }
    if ($choice -eq 'S') { $sshHelpers = -not $sshHelpers; continue }
    if ($choice -eq 'B') { break }
    if ($choice -eq 'Q') { exit 0 }
    Write-Host 'Choose 1-6, S, B or Q.'
}

$restricted = @($providers | Where-Object { -not $_.Enabled }).Count -gt 0
if ($sshHelpers -and $restricted -and -not $ownHelpers) {
    $sshHelpers = $false
    Write-Host ''
    Write-Host 'This build leaves out the SSH helpers for Linux and Windows hosts: the downloaded ones contain every provider.'
    Write-Host 'To include helpers, build them without the same providers and pass -RemoteRunnerArchiveDirectory FOLDER -Offline.'
}
$version = (Get-Content -LiteralPath 'UI-V2/package.json' -Raw | ConvertFrom-Json).version
# Supplied helpers for a restricted build stay apart from the full ones, so neither kind is ever reused for the other.
$artifactRoot = [IO.Path]::Combine($PSScriptRoot, 'Builds', $(if ($restricted) { 'remote-artifacts-restricted' } else { 'remote-artifacts' }))

# Every missing tool is reported at once, before anything is changed.
$missing = New-Object System.Collections.ArrayList
$vcvars = ''

function Add-Missing([string]$What, [string[]]$Winget, [string]$Command) {
    if ($Winget) { $Command = 'winget install --exact --id ' + (($Winget | ForEach-Object { if ($_ -match ' ') { '"' + $_ + '"' } else { $_ } }) -join ' ') }
    [void]$missing.Add(@{ What = $What; Winget = $Winget; Command = $Command })
}

function Find-Command([string]$Name) {
    return Get-Command $Name -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
}

function Get-ToolVersion([string]$Name, [string]$Pattern) {
    $tool = Find-Command $Name
    if (-not $tool) { return $null }
    if ((& $tool.Source --version | Out-String) -match $Pattern) { return [version]$matches[1] }
    return [version]'0.0'
}

# Build Tools and Preview editions need -products and -prerelease. SQL Server Management Studio is also listed by *, but
# cannot take the C++ tools. A stable edition wins over a Preview one.
function Find-VisualStudio([string[]]$Requires) {
    if (-not ${env:ProgramFiles(x86)}) { return $null }
    $vswhere = [IO.Path]::Combine(${env:ProgramFiles(x86)}, 'Microsoft Visual Studio', 'Installer', 'vswhere.exe')
    if (-not (Test-Path -LiteralPath $vswhere)) { return $null }
    $editions = 'Community', 'Professional', 'Enterprise', 'BuildTools' | ForEach-Object { "Microsoft.VisualStudio.Product.$_" }
    foreach ($preview in @($false, $true)) {
        $filter = $Requires
        if ($preview) { $filter += '-prerelease' }
        $answer = (& $vswhere -latest -version '[17.0,' -products $editions -format json $filter | Out-String).Trim()
        if (-not $answer) { continue }
        $instances = ConvertFrom-Json $answer
        $found = $instances | Where-Object { $_.installationPath } | Select-Object -First 1
        if ($found) { return $found }
    }
    return $null
}

function Find-Compiler {
    $script:vcvars = ''
    if (Find-Command 'cl.exe') { return }
    if ($env:UAM_VCVARS64) {
        if (Test-Path -LiteralPath $env:UAM_VCVARS64) { $script:vcvars = $env:UAM_VCVARS64 }
        else { Add-Missing "Visual Studio: UAM_VCVARS64 names a file that does not exist, $env:UAM_VCVARS64" $null 'Remove-Item Env:UAM_VCVARS64   (or set it to the right vcvars64.bat)' }
        return
    }
    $studio = Find-VisualStudio @('-requires', 'Microsoft.VisualStudio.Component.VC.Tools.x86.x64')
    if ($studio) {
        $candidate = [IO.Path]::Combine($studio.installationPath, 'VC', 'Auxiliary', 'Build', 'vcvars64.bat')
        if (Test-Path -LiteralPath $candidate) { $script:vcvars = $candidate; return }
    }
    $studio = Find-VisualStudio @()
    if ($studio) {
        $workload = if ($studio.productId -like '*.BuildTools') { 'Microsoft.VisualStudio.Workload.VCTools' } else { 'Microsoft.VisualStudio.Workload.NativeDesktop' }
        $setup = [IO.Path]::Combine(${env:ProgramFiles(x86)}, 'Microsoft Visual Studio', 'Installer', 'setup.exe')
        Add-Missing "'Desktop development with C++' for $($studio.displayName) in $($studio.installationPath) (run this as administrator)" $null "& `"$setup`" modify --installPath `"$($studio.installationPath)`" --add $workload --includeRecommended --passive --norestart"
    } else {
        Add-Missing "Visual Studio Build Tools with 'Desktop development with C++'" @('Microsoft.VisualStudio.BuildTools', '--override', '--wait --passive --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended') ''
    }
}

# Loads the compiler's environment, which can also bring Visual Studio's own CMake and Ninja.
function Import-Compiler {
    if (-not $vcvars) { return }
    & $env:COMSPEC /s /c "`"$vcvars`" >nul && set" | ForEach-Object {
        if ($_ -match '^([^=]+)=(.*)$') {
            [Environment]::SetEnvironmentVariable($matches[1], $matches[2], 'Process')
        }
    }
    if ($LASTEXITCODE -ne 0 -or -not (Find-Command 'cl.exe')) { Stop-Build "The Visual Studio compiler could not be started from $vcvars. Repair the C++ workload in the Visual Studio Installer, or set UAM_VCVARS64 to another vcvars64.bat." }
}

# CMake before 4.2 does not know Visual Studio 2026 and would quietly use NMake. Ninja builds the same Release folder.
function Get-GeneratorArguments {
    if ($env:CMAKE_GENERATOR -or (Get-CacheValue 'CMAKE_GENERATOR')) { return @() }
    if ($env:VisualStudioVersion -notmatch '^(\d+)\.' -or -not (Find-Command 'cmake')) { return @() }
    if ((& cmake --help | Out-String) -match "Visual Studio $($matches[1]) ") { return @() }
    return @('-G', 'Ninja Multi-Config')
}

function Test-HelperDownloadNeeded {
    if (-not $sshHelpers -or $Offline) { return $false }
    # Archives supplied for a restricted build are always unpacked again.
    if ($restricted) { return $true }
    try { & "$PSScriptRoot/scripts/acquire_remote_runners.ps1" -Version $version -ArtifactRoot $artifactRoot -ValidateOnly | Out-Null; return $false } catch { return $true }
}

function Test-Tools {
    $missing.Clear()
    Find-Compiler
    Import-Compiler

    $cmake = Get-ToolVersion 'cmake' 'version (\d+\.\d+)'
    if (-not $cmake) { Add-Missing 'CMake 3.24 or newer' @('Kitware.CMake') '' }
    elseif ($cmake -lt [version]'3.24') { Add-Missing "CMake 3.24 or newer ($((Find-Command 'cmake').Source) is $cmake)" @('Kitware.CMake') '' }

    $node = Get-ToolVersion 'node' 'v(\d+\.\d+)'
    if (-not $node -or -not (Find-Command 'npm.cmd')) { Add-Missing 'Node.js 20.19+, 22.12+ or newer, with npm' @('OpenJS.NodeJS.LTS') '' }
    elseif ($node -lt [version]'20.19' -or $node.Major -eq 21 -or ($node.Major -eq 22 -and $node.Minor -lt 12)) { Add-Missing "Node.js 20.19+, 22.12+ or newer ($((Find-Command 'node').Source) is $node)" @('OpenJS.NodeJS.LTS') '' }

    $generator = "$env:CMAKE_GENERATOR $(Get-CacheValue 'CMAKE_GENERATOR') $(Get-GeneratorArguments)"
    # A build folder remembers its own Ninja, such as CLion's.
    $program = Get-CacheValue 'CMAKE_MAKE_PROGRAM'
    if ($generator -match 'Ninja' -and -not (Find-Command 'ninja') -and -not ($program -and (Find-Command $program))) { Add-Missing 'Ninja, because this CMake does not know the installed Visual Studio or the build folder already uses Ninja' @('Ninja-build.Ninja') '' }

    if (Test-HelperDownloadNeeded) {
        if (-not (Find-Command 'gh')) { Add-Missing 'GitHub CLI, which checks that the SSH helpers are genuine (or use -SkipSshHelpers)' @('GitHub.cli') '' }
        else {
            # Windows PowerShell turns redirected error output into a stop.
            & { $ErrorActionPreference = 'Continue'; & gh auth status 2>&1 | Out-Null }
            if ($LASTEXITCODE -ne 0) { Add-Missing 'A GitHub sign-in, to check that the SSH helpers are genuine (or use -SkipSshHelpers)' $null 'gh auth login' }
        }
    }
    return $missing.Count -eq 0
}

function Show-Missing {
    foreach ($item in $missing) {
        Write-Host "  - $($item.What)"
        Write-Host "      $($item.Command)"
    }
}

if (-not (Test-Tools)) {
    Write-Host ''
    Write-Host 'Missing tools, each with the command that installs it:'
    Show-Missing
    $installable = @($missing | Where-Object { $_.Winget })
    if (-not $Yes -and -not [Console]::IsInputRedirected -and $installable.Count -gt 0 -and (Find-Command 'winget') -and (Read-Host 'Run the winget commands above now? [y/N]') -match '^\s*[Yy]') {
        foreach ($item in $installable) { $arguments = $item.Winget; & winget install --exact --id @arguments }
        # New programs are on the saved PATH, not on this window's.
        $env:PATH = @($env:PATH, [Environment]::GetEnvironmentVariable('PATH', 'Machine'), [Environment]::GetEnvironmentVariable('PATH', 'User')) -join ';'
        if (-not (Test-Tools)) {
            Write-Host ''
            Write-Host 'Still missing:'
            Show-Missing
        }
    }
    if ($missing.Count -gt 0) { Stop-Build 'Nothing was built. Install the missing tools, open a new terminal and run .\build.ps1 again.' }
}

if ($sshHelpers) {
    # Only supplied archives are ever unpacked here, and they may have been built with other choices.
    if ($restricted -and (Test-Path -LiteralPath $artifactRoot)) { Remove-Item -LiteralPath $artifactRoot -Recurse -Force }
    try {
        & "$PSScriptRoot/scripts/acquire_remote_runners.ps1" -Version $version -ArtifactRoot $artifactRoot -ArchiveDirectory $RemoteRunnerArchiveDirectory -Offline:$Offline
    } catch {
        Write-Host ''
        Write-Host "The SSH helpers for this source could not be prepared: $($_.Exception.Message)"
        Write-Host 'A release only has helpers for its own source. For other source, either:'
        Write-Host '  - build without them: .\build.ps1 -SkipSshHelpers'
        Write-Host '  - or download the three UAM-runner artifacts of this commit''s CI run from'
        Write-Host '    https://github.com/davidtaylor6130/Universal-Agent-Manager/actions into one folder and run'
        Write-Host '    .\build.ps1 -RemoteRunnerArchiveDirectory FOLDER -Offline'
        if ($Yes -or [Console]::IsInputRedirected -or (Read-Host 'Build without the SSH helpers now? [y/N]') -notmatch '^\s*[Yy]') { Stop-Build 'Nothing was built.' }
        $sshHelpers = $false
    }
}

& npm.cmd --prefix UI-V2 ci
if ($LASTEXITCODE -ne 0) { Stop-Build 'Installing the interface packages failed; the npm error above says why. Check the internet connection and run .\build.ps1 again.' }

$localBuildVersion = & cmake "-DUAM_SOURCE_DIR=$PSScriptRoot" -P cmake/local_build_version.cmake
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

$cmakeArgs = @('-S', '.', '-B', 'Builds') + @(Get-GeneratorArguments) + @('-DUAM_BUILD_TESTS=OFF', "-DUAM_LOCAL_BUILD_VERSION=$localBuildVersion",
    "-DUAM_PACKAGE_REMOTE_RUNNERS=$(if ($sshHelpers) { 'ON' } else { 'OFF' })", "-DUAM_REMOTE_RUNNER_ARTIFACT_DIR=$($artifactRoot.Replace('\', '/'))")
# Choosing helpers also turns SSH back on in a folder that was set up without it.
if ($sshHelpers) { $cmakeArgs += '-DUAM_ENABLE_SSH=ON' }
foreach ($provider in $providers) {
    $state = if ($provider.Enabled) { 'ON' } else { 'OFF' }
    $cmakeArgs += "-D$($provider.Flag)=$state"
}

# A first configure that fails or is stopped leaves cached answers, such as the wrong generator, that would break the
# next run, so they are removed. Downloads and the results of finished builds stay.
$firstConfigure = -not (Test-Path -LiteralPath 'Builds/CMakeCache.txt')
$configured = $false
try {
    & cmake @cmakeArgs
    $configured = $LASTEXITCODE -eq 0
} finally {
    if ($firstConfigure -and -not $configured) {
        foreach ($folder in @('Builds') + @(Get-ChildItem -Path 'Builds/_deps/*-subbuild' -Directory -ErrorAction SilentlyContinue | ForEach-Object { $_.FullName })) {
            foreach ($name in @('CMakeCache.txt', 'CMakeFiles')) {
                $path = Join-Path $folder $name
                if (Test-Path -LiteralPath $path) { Remove-Item -LiteralPath $path -Recurse -Force }
            }
        }
    }
}
if (-not $configured) {
    if ($firstConfigure) { Stop-Build 'Preparing the app failed; the CMake error above says why. Nothing needs deleting: fix the cause and run .\build.ps1 again.' }
    Stop-Build 'Preparing the app failed; the CMake error above says why. If this folder was last built from another place or computer, delete Builds\CMakeCache.txt and Builds\CMakeFiles first.'
}
& cmake --build Builds --config Release
if ($LASTEXITCODE -ne 0) { Stop-Build 'Building the app failed; the error above says why. Run .\build.ps1 again to continue from here.' }

$app = @('Builds\Release\universal_agent_manager.exe', 'Builds\universal_agent_manager.exe') | Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1
Write-Host ''
Write-Host "Built UAM ${localBuildVersion}: $app"
if (-not $sshHelpers) { Write-Host 'It has no SSH helpers for Linux and Windows hosts.' }
Write-Host "Open it with: .\$app"
exit 0
