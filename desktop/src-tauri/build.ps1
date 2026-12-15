[CmdletBinding()]
param(
    [switch] $LocalTools,
    [switch] $Offline
)

# Windows PowerShell 5.1 / PowerShell 7. The frontend dependencies must already
# be present (npm ci in desktop). Only the child process environment is changed.
$ErrorActionPreference = 'Stop'
$desktop = Split-Path -Parent $PSScriptRoot
$root = Split-Path -Parent $desktop
$cache = Join-Path $root '.build\native'
$dest = Join-Path $root 'dist\desktop'
$previous = @{}
foreach ($key in 'Path','CARGO_HOME','CARGO_TARGET_DIR','CARGO_NET_OFFLINE','npm_config_offline') {
    $previous[$key] = [Environment]::GetEnvironmentVariable($key, 'Process')
}

function Assert-C3BuildStep([string]$Step) {
    if ($LASTEXITCODE -ne 0) { throw "$Step failed with code $LASTEXITCODE" }
}

Push-Location $desktop
try {
    if ($LocalTools) {
        $bin = Join-Path $cache 'tools\bin'
        if (-not (Test-Path -LiteralPath (Join-Path $bin 'cargo.exe'))) {
            throw 'Local Rust toolchain unavailable. Omit -LocalTools to use a Rust installation on PATH.'
        }
        $env:Path = "$bin;$env:Path"
        $env:CARGO_HOME = Join-Path $cache 'cargo'
    }
    $env:CARGO_TARGET_DIR = Join-Path $cache 'target'
    if ($Offline) {
        $env:CARGO_NET_OFFLINE = 'true'
        $env:npm_config_offline = 'true'
        if (-not (Test-Path -LiteralPath (Join-Path $env:CARGO_TARGET_DIR '.tauri'))) {
            throw 'Cache the NSIS tools once before building offline.'
        }
    }
    $target = (rustc.exe -vV | Select-String '^host: ').Line.Substring(6).Trim()
    if ($target -notin 'x86_64-pc-windows-msvc','x86_64-pc-windows-gnu') {
        throw "Windows x64 Rust host required, found $target"
    }

    npm.cmd run build
    Assert-C3BuildStep 'Vue build'
    Set-Location -LiteralPath $PSScriptRoot
    cargo.exe test --release --locked
    Assert-C3BuildStep 'Native tests'

    if ($target -eq 'x86_64-pc-windows-gnu') {
        # Use Rust's bundled linker for the final EXE so the MinGW CRT does
        # not inject a second default manifest in addition to Tauri's.
        cargo.exe rustc --release --locked --features custom-protocol -- -Clink-self-contained=yes
    } else {
        cargo.exe build --release --locked --features custom-protocol
    }
    Assert-C3BuildStep 'Tauri native release'

    Set-Location -LiteralPath $desktop
    npm.cmd run tauri -- bundle --ci --bundles nsis --no-binary-patching --features custom-protocol
    Assert-C3BuildStep 'NSIS installer'
    $version = (Get-Content -LiteralPath '.\src-tauri\tauri.conf.json' -Raw | ConvertFrom-Json).version
    $release = Join-Path $env:CARGO_TARGET_DIR 'release'
    $app = Join-Path $release 'c3link.exe'
    $portable = @($app)
    if ($target -eq 'x86_64-pc-windows-gnu') {
        $portable += Join-Path $release 'WebView2Loader.dll'
        $script = Join-Path $release 'nsis\x64\installer.nsi'
        if (-not (Select-String -LiteralPath $script -Quiet -SimpleMatch '/oname=WebView2Loader.dll')) {
            throw 'WebView2Loader.dll was not included in the NSIS installer.'
        }
    }
    $installer = "C3Link_" + $version + "_x64-setup.exe"
    $zip = "C3Link_" + $version + "_x64-portable.zip"
    New-Item -ItemType Directory -Path $dest -Force | Out-Null
    Copy-Item -LiteralPath (Join-Path $release "bundle\nsis\$installer") -Destination $dest -Force
    Compress-Archive -LiteralPath $portable -DestinationPath (Join-Path $dest $zip) -CompressionLevel Optimal -Force
    $sums = foreach ($name in $installer,$zip) {
        $digest = Get-FileHash -LiteralPath (Join-Path $dest $name) -Algorithm SHA256
        "$($digest.Hash.ToLowerInvariant())  $name"
    }
    Set-Content -LiteralPath (Join-Path $dest 'SHA256SUMS.txt') -Encoding ASCII -Value $sums
    Write-Host "C3Link Windows x64 packages in $dest"
    $sums
} finally {
    Pop-Location
    foreach ($key in $previous.Keys) {
        [Environment]::SetEnvironmentVariable($key, $previous[$key], 'Process')
    }
}
