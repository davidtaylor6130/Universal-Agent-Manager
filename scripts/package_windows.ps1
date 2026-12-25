# Zips a finished Windows build into the package users download, without the build's own by-products.
param(
    [Parameter(Mandatory = $true)] [string] $BuildOutput,
    [Parameter(Mandatory = $true)] [string] $ArchivePath
)

$ErrorActionPreference = 'Stop'
# The output folder also holds the test programs, the linker's files and the SSH helper's build output, whose shipped
# copy is remote/. Everything else there is the app. smoke_packaged_windows.ps1 rejects a program or library that slips in.
$items = @(Get-ChildItem -LiteralPath $BuildOutput -Force | Where-Object {
    $_.PSIsContainer -or -not (
        ($_.Extension -eq '.exe' -and $_.Name -ne 'universal_agent_manager.exe') -or
        $_.Extension -in '.lib', '.exp', '.pdb', '.ilk' -or
        $_.Name -like 'uam_core_tests*' -or
        $_.Name -like 'uam-runner.*')
})
if ($items.Name -notcontains 'universal_agent_manager.exe') { throw "No universal_agent_manager.exe in $BuildOutput." }
Compress-Archive -LiteralPath $items.FullName -DestinationPath $ArchivePath
