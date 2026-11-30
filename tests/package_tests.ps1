$ErrorActionPreference = 'Stop'
$repoRoot = Split-Path -Parent $PSScriptRoot
$workRoot = [IO.Path]::GetFullPath((Join-Path $repoRoot 'work'))
$fixture = Join-Path $workRoot ('package-tests-' + [guid]::NewGuid().ToString('N'))
$shellPath = (Get-Process -Id $PID).Path
function Assert-True([bool]$Condition, [string]$Message) {
    if (-not $Condition) { throw $Message }
}
function Invoke-Package([string]$Version, [switch]$Zip) {
    $arguments = @('-NoProfile', '-File', (Join-Path $fixture 'make_release_package.ps1'), '-Version', $Version)
    if (-not $Zip) { $arguments += '-NoZip' }
    # Rejected versions write to stderr. Before PowerShell 7.2, redirected native
    # stderr becomes an error record that 'Stop' turns into a terminating error,
    # so judge the child only by its exit code.
    $ErrorActionPreference = 'Continue'
    $script:packageOutput = & $shellPath @arguments 2>&1 | Out-String
    return $LASTEXITCODE
}
try {
    New-Item -ItemType Directory -Force -Path "$fixture\bin_x64", "$fixture\settings", "$fixture\libaribcaption", "$fixture\thirdparty\darkmodelib\docs" | Out-Null
    Copy-Item -LiteralPath "$repoRoot\make_release_package.ps1" -Destination $fixture
    foreach ($file in @('ARIBSplitter.ax', 'ARIBAudio.ax', 'ARIBSplitter.Dependencies.manifest',
                        'avformat-lav-63.dll', 'avcodec-lav-63.dll', 'avutil-lav-61.dll',
                        'swresample-lav-7.dll', 'libbluray.dll', 'libwinpthread-1.dll')) {
        Copy-Item -LiteralPath "$repoRoot\bin_x64\$file" -Destination "$fixture\bin_x64"
    }
    foreach ($file in @('Install_ARIBSplitter_64.cmd', 'Uninstall_ARIBSplitter_64.cmd', 'README.md', 'COPYING')) {
        Copy-Item -LiteralPath "$repoRoot\$file" -Destination $fixture
    }
    Copy-Item -LiteralPath "$repoRoot\settings\ARIBSplitter.ini" -Destination "$fixture\settings"
    Copy-Item -LiteralPath "$repoRoot\libaribcaption\LICENSE" -Destination "$fixture\libaribcaption"
    Copy-Item -Path "$repoRoot\thirdparty\darkmodelib\LICENSE*.md" -Destination "$fixture\thirdparty\darkmodelib"
    Copy-Item -LiteralPath "$repoRoot\thirdparty\darkmodelib\ARIBSplitter.md" -Destination "$fixture\thirdparty\darkmodelib"
    Copy-Item -Path "$repoRoot\thirdparty\darkmodelib\docs\LICENSE*.md" -Destination "$fixture\thirdparty\darkmodelib\docs"

    New-Item -ItemType Directory -Path "$fixture\outside-x64" | Out-Null
    Set-Content -LiteralPath "$fixture\outside-x64\sentinel" -Value 'keep'
    foreach ($version in @('probe\..\..\outside', '../outside', 'test/path', 'test path', "test`npath", 'test:stream')) {
        Assert-True ((Invoke-Package $version) -ne 0) "Invalid version accepted: $version"
        Assert-True (Test-Path -LiteralPath "$fixture\outside-x64\sentinel") 'Invalid version deleted unrelated files'
        Assert-True (-not (Test-Path -LiteralPath "$fixture\dist")) 'Invalid version created package output'
    }

    $version = 'test-1.0.0-rc.1+abc'
    Assert-True ((Invoke-Package $version -Zip) -eq 0) "Valid package failed: $script:packageOutput"
    $packageDir = "$fixture\dist\ARIBSplitter-$version-x64"
    $license = "$packageDir\licenses\libaribcaption\LICENSE"
    Assert-True ((Get-FileHash -LiteralPath $license).Hash -eq (Get-FileHash -LiteralPath "$repoRoot\libaribcaption\LICENSE").Hash) 'License text changed or is missing'
    Assert-True ((Get-Content -LiteralPath "$packageDir\PACKAGE.txt" -Raw).Contains('licenses\libaribcaption\LICENSE')) 'License missing from package manifest'
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $archive = [IO.Compression.ZipFile]::OpenRead("$packageDir.zip")
    try {
        Assert-True (@($archive.Entries | Where-Object { $_.FullName.Replace('\', '/') -eq 'licenses/libaribcaption/LICENSE' }).Count -eq 1) 'License missing from ZIP'
    } finally { $archive.Dispose() }

    Set-Content -LiteralPath "$packageDir\sentinel" -Value 'keep existing output'
    Remove-Item -LiteralPath "$fixture\libaribcaption\LICENSE"
    Assert-True ((Invoke-Package $version) -ne 0) 'Package accepted missing license'
    Assert-True (Test-Path -LiteralPath "$packageDir\sentinel") 'Missing license destroyed previous package'
    Write-Host 'PASS: invalid versions preserve files; package and ZIP include license; missing license preserves previous output'
} finally {
    # Only remove this test's generated directory under the repository work area.
    $resolved = [IO.Path]::GetFullPath($fixture)
    if ([IO.Path]::GetDirectoryName($resolved) -ne $workRoot -or
        -not [IO.Path]::GetFileName($resolved).StartsWith('package-tests-')) {
        throw "Unsafe test cleanup path: $resolved"
    }
    if (Test-Path -LiteralPath $resolved) { Remove-Item -LiteralPath $resolved -Recurse -Force }
}
