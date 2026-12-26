[CmdletBinding()]
param(
    [ValidateSet('Check','Release')][string]$Task = 'Check'
)

# Use the local, ignored tool caches. Do not open a serial port, install anything,
# or change the environment of the invoking shell.
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
if ($Task -eq 'Release') {
    . "$root/build-source.ps1"
    $releaseSource = Get-C3ReleaseSource $root
}
$cache = Join-Path $root '.build/native'
$dist = Join-Path $root 'dist'
$version = (Get-Content "$root/desktop/package.json" -Raw -Encoding UTF8 | ConvertFrom-Json).version
if ($version -notmatch '^\d+\.\d+\.\d+$') { throw 'Invalid version' }
$project = Get-Content "$root/device/CMakeLists.txt" -Raw -Encoding UTF8
if (!$project.Contains('set(PROJECT_VER "' + $version + '")')) { throw 'Firmware and UI versions differ' }
function Assert-C3LocalExit([string]$step) {
    if ($LASTEXITCODE -ne 0) { throw "$step failed with exit code $LASTEXITCODE" }
}
function Initialize-C3NativeEnvironment {
    # Keep native linker temporary files inside the ignored local cache. On some
    # hosts the default user TEMP directory cannot be used by the MinGW linker.
    $nativeTmp = "$cache/tmp"
    New-Item -ItemType Directory -Path $nativeTmp -Force | Out-Null
    $env:TEMP = $nativeTmp
    $env:TMP = $nativeTmp
    $env:PATH = "$cache/tools/bin;$env:PATH"
    $env:CARGO_HOME = "$cache/cargo"
    $env:CARGO_TARGET_DIR = "$cache/target"
    $env:CARGO_NET_OFFLINE = 'true'
    $env:npm_config_offline = 'true'
    if (!(Test-Path "$cache/tools/bin/cargo.exe")) { throw "Missing local toolchain: $cache/tools" }
}
function New-C3LocalRelease([string]$dir) {
    $fw = "C3Link_Firmware_$version.zip"
    $base = "C3Link_$($version)_x64"
    $list = @('bootloader.bin','partition-table.bin','c3link.bin','FLASH.md','SHA256SUMS.txt')
    $paths = @($list | ForEach-Object { Join-Path "$dist/firmware" $_ })
    Compress-Archive -LiteralPath $paths -DestinationPath "$dir/$fw"
    $zip = [IO.Compression.ZipFile]::OpenRead("$dir/$fw")
    try {
        foreach ($entry in $list) {
            $stream = $zip.GetEntry($entry).Open()
            try { $hash = (Get-FileHash -InputStream $stream).Hash } finally { $stream.Dispose() }
            if ($hash -ne (Get-FileHash "$dist/firmware/$entry").Hash) { throw "Bad ZIP entry: $entry" }
        }
    } finally { $zip.Dispose() }
    Copy-Item -LiteralPath "$dist/C3Link_$version.zip" -Destination $dir
    Push-Location "$root/desktop"
    try {
        npm.cmd run tauri -- bundle --ci --bundles nsis --no-binary-patching --features custom-protocol --config src-tauri/tauri.offline.conf.json
        Assert-C3LocalExit 'NSIS with offline runtime'
    } finally { Pop-Location }
    $nsis = "$cache/target/release/bundle/nsis/$base-setup.exe"
    if ((Get-Item $nsis).Length -lt 100MB) { throw 'Offline installer too small' }
    Copy-Item -LiteralPath $nsis -Destination "$dir/$base-offline-setup.exe"
    & "$root/desktop/src-tauri/package-webview.ps1" -LocalTools -Offline -Destination $dir
    $names = @($fw,"C3Link_$version.zip","$base-offline-setup.exe","$base-WebView2.zip")
    $sums = foreach ($name in $names) {
        $hash = (Get-FileHash -LiteralPath "$dir/$name").Hash.ToLowerInvariant()
        "$hash  $name" | Set-Content -LiteralPath "$dir/$name.sha256" -Encoding ascii
        "$hash  $name"
    }
    $sums | Set-Content -LiteralPath "$dir/SHA256SUMS.txt" -Encoding ascii
    $exe = "$dir/$base-Portable-WebView2/C3Link.exe"
    if ((Get-Item $exe).VersionInfo.ProductVersion -ne $version) { throw 'Portable EXE version mismatch' }
    # Check the firmware bytes in build/dist/ZIPs, then write the offline release
    # record before publishing the pointer to this directory.
    & "$root/release-consistency.ps1" -ReleaseDir $dir -Create
    & "$root/release-consistency.ps1" -ReleaseDir $dir
    # Publish the pointer only after all jobs and hash checks have succeeded.
    [ordered]@{
        version = $version
        folder = (Split-Path -Leaf $dir)
        firmware = $fw
        portable = "$base-Portable-WebView2/C3Link.exe"
        installer = "$base-offline-setup.exe"
    } | ConvertTo-Json | Set-Content -LiteralPath "$dist/latest.json" -Encoding utf8
    Write-Host "Verified $dir"
}
$old = @{}
foreach ($k in 'PATH','IDF_PATH','IDF_TOOLS_PATH','IDF_PYTHON_ENV_PATH','ESP_IDF_VERSION',
    'PYTHONUTF8','IDF_PYTHON_CHECK_CONSTRAINTS','ESP_ROM_ELF_DIR','CARGO_HOME','CARGO_TARGET_DIR','CARGO_NET_OFFLINE',
    'npm_config_offline','C3_EXPECT_FW','C3_NODES','TEMP','TMP') {
    $old[$k] = [Environment]::GetEnvironmentVariable($k, 'Process')
}
Push-Location $root
try {
    $env:PYTHONUTF8 = '1'
    & ./device/tests/run.ps1
    & ./device/tests/bundle_test.ps1
    & ./device/tests/release_consistency_test.ps1
    python -B -m unittest discover -s bench
    Assert-C3LocalExit 'Python'
    python -B bench/interop.py .build/nodes.exe
    Assert-C3LocalExit 'Wire integration'
    $env:C3_NODES = "$root/.build/nodes.exe"
    $env:C3_EXPECT_FW = $version
    Push-Location desktop
    try {
        foreach ($job in 'build','test:data','test:ui','test:firmware') {
            npm.cmd run $job
            Assert-C3LocalExit $job
        }
    } finally { Pop-Location }
    Initialize-C3NativeEnvironment
    if ($Task -eq 'Check') {
        cargo.exe test --manifest-path desktop/src-tauri/Cargo.toml --release --locked --offline
        Assert-C3LocalExit 'Rust'
        return
    }
    & ./desktop/src-tauri/build.ps1 -LocalTools -Offline
    $private = "$root/.build/idf-env.ps1"
    if (Test-Path -LiteralPath $private) { . $private }
    if (!$env:IDF_PATH -or !$env:IDF_PYTHON_ENV_PATH) { throw 'Activate ESP-IDF 6.1 first' }
    $env:PATH = "$env:IDF_PYTHON_ENV_PATH/Scripts;$env:PATH"
    & ./device/package.ps1 -ReleaseSource $releaseSource
    & ./bundle.ps1
    $out = Join-Path $dist ("C3Link-$version-" + (Get-Date -Format 'yyyyMMdd-HHmmss'))
    New-Item -ItemType Directory -Path $out | Out-Null
    New-C3LocalRelease $out
} finally {
    Pop-Location
    foreach ($k in $old.Keys) { [Environment]::SetEnvironmentVariable($k, $old[$k], 'Process') }
}
