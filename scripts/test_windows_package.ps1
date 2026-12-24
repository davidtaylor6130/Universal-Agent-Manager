# Packages a stand-in Windows build folder and checks what ends up in the ZIP and what the smoke test refuses.
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.IO.Compression.FileSystem
$root = Join-Path ([IO.Path]::GetTempPath()) ('uam-package-test-' + [guid]::NewGuid().ToString('N'))
$previousRunnerTemp = $env:RUNNER_TEMP
$count = 0
function New-Files([string] $Folder, [string[]] $Names) {
    foreach ($name in $Names) {
        $path = Join-Path $Folder $name
        New-Item -ItemType Directory -Path (Split-Path -Parent $path) -Force | Out-Null
        [IO.File]::WriteAllText($path, $name)
    }
}
function Get-SmokeError([string] $Archive) {
    try { & (Join-Path $PSScriptRoot 'smoke_packaged_windows.ps1') $Archive $root } catch { return $_.Exception.Message }
    throw 'The smoke test accepted a package of placeholder files.'
}
try {
    $env:RUNNER_TEMP = Join-Path $root 'temp'
    New-Item -ItemType Directory -Path $env:RUNNER_TEMP -Force | Out-Null
    $shipped = @('universal_agent_manager.exe', 'universal_agent_manager.dll', 'chrome_elf.dll', 'libcef.dll', 'vulkan-1.dll', 'icudtl.dat',
        'resources.pak', 'vk_swiftshader_icd.json', 'v8_context_snapshot.bin', 'app_icon.png', 'gemini-plan-ceiling.toml', 'gemini-policy.toml',
        'locales/en-US.pak', 'third-party/LICENSE-MbedTLS', 'markdown-store/bundled/Coding/bug-fix.uam', 'UI-V2/dist/index.html',
        'remote/uam-runner.exe', 'remote/uam-runner.sha256', 'remote/linux-x86_64/uam-runner', 'remote/windows-x86_64/uam-runner.exe')
    # The nine files published by mistake in v5.2.3, then the other build output beside the app.
    $internal = @('uam_build_flag_profile_tests.exe', 'uam_companion_connection_tests.exe', 'uam_companion_protocol_tests.exe',
        'uam_crash_supervisor_tests.exe', 'uam_management_discovery_tests.exe', 'uam_opencode_progressive_mcp_checks.exe',
        'uam_ui_asset_snapshot_tests.exe', 'uam_sqlite.lib', 'uam_antigravity_history_crypto.lib',
        'uam_core_tests.exe', 'uam_core_tests.exe.manifest', 'universal_agent_manager.pdb', 'universal_agent_manager.exp', 'universal_agent_manager.ilk',
        'uam-runner.exe', 'uam-runner.sha256', 'uam-runner.version', 'uam-runner.manifest.json')
    $build = Join-Path $root 'Release'
    New-Files $build ($shipped + $internal)
    $archive = Join-Path $root 'package.zip'
    & (Join-Path $PSScriptRoot 'package_windows.ps1') $build $archive
    $zip = [IO.Compression.ZipFile]::OpenRead($archive)
    try { $packaged = @($zip.Entries | Where-Object Name | ForEach-Object { $_.FullName.Replace('\', '/') }) } finally { $zip.Dispose() }
    $difference = Compare-Object $shipped $packaged
    if ($difference) { throw "Unexpected package contents: $(($difference | ForEach-Object { "$($_.SideIndicator) $($_.InputObject)" }) -join ', ')" }
    # The shard jobs and later steps still use the build folder.
    foreach ($name in $internal) { if (-not (Test-Path -LiteralPath (Join-Path $build $name))) { throw "Packaging removed $name from the build folder." } }
    $count++

    # A clean package gets past the contents check and stops at the first file this stand-in lacks.
    $message = Get-SmokeError $archive
    if ($message -notlike '*is missing*') { throw "Unexpected smoke test error for a clean package: $message" }
    $count++

    foreach ($extra in 'uam_new_tests.exe', 'uam_sqlite.lib', 'uam-runner.exe', 'remote/extra.exe', 'locales/universal_agent_manager.exe', 'universal_agent_manager.pdb') {
        $folder = Join-Path $root 'extra'
        New-Files $folder ($shipped + $extra)
        $bad = Join-Path $root 'extra.zip'
        [IO.Compression.ZipFile]::CreateFromDirectory($folder, $bad)
        $message = Get-SmokeError $bad
        if ($message -ne "Packaged Windows artifact contains files the app does not need: $extra.") { throw "Unexpected smoke test error for ${extra}: $message" }
        Remove-Item -LiteralPath $folder, $bad -Recurse -Force
        $count++
    }

    $failed = $false
    Remove-Item -LiteralPath (Join-Path $build 'universal_agent_manager.exe')
    try { & (Join-Path $PSScriptRoot 'package_windows.ps1') $build (Join-Path $root 'empty.zip') } catch { $failed = $_.Exception.Message -like 'No universal_agent_manager.exe*' }
    if (-not $failed) { throw 'Packaging accepted a build folder without the app.' }
    $count++
} finally {
    $env:RUNNER_TEMP = $previousRunnerTemp
    Remove-Item -LiteralPath $root -Recurse -Force -ErrorAction SilentlyContinue
}
Write-Host "Windows package checks passed: $count."
