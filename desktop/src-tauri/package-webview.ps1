[CmdletBinding()]
param(
    [switch]$LocalTools,
    [switch]$Offline,
    [switch]$NoZip,
    [string]$Destination
)

# Build an isolated fixed-runtime variant. Never replace the standard EXE or its configuration.
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$desktop = Split-Path -Parent $PSScriptRoot
$root = Split-Path -Parent $desktop
$work = Join-Path $root '.build/webview'
$cache = Join-Path $root '.build/native'
$dest = if ($Destination) { [IO.Path]::GetFullPath($Destination) } else { Join-Path $root 'dist/desktop' }
$runtimeVersion = '159.0.4402.55'
$runtimeName = "Microsoft.WebView2.FixedVersionRuntime.$runtimeVersion.x64"
$expected = '959CD7B6A485455E48C4434C8A91D41D35D2F46412AB4C9A75DEF82320BE3FE4'
$url = "https://msedge.sf.dl.delivery.mp.microsoft.com/filestreamingservice/files/23187849-6448-4ddb-a795-f73e2e5381e5/$runtimeName.cab"
$archive = Join-Path $work "$runtimeName.cab"
$utf8 = [Text.UTF8Encoding]::new($false)
New-Item -ItemType Directory -Path $work,$dest -Force | Out-Null

function Assert-C3WebViewResult([string]$step) {
    if ($LASTEXITCODE -ne 0) { throw "$step failed ($LASTEXITCODE)" }
}
function Assert-C3MicrosoftSignature([string]$file) {
    $sig = Get-AuthenticodeSignature -LiteralPath $file
    if ($sig.Status -ne 'Valid' -or $sig.SignerCertificate.Subject -notmatch '^CN=Microsoft Corporation,') {
        throw "Microsoft signature check failed for $file"
    }
}
function New-C3PortableZip([string]$folder, [string]$zip) {
    Add-Type -AssemblyName System.IO.Compression
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $name = Split-Path -Leaf $folder
    # Launching the EXE creates UserData. Never include profiles or crash dumps.
    $files = @(
        Get-Item -LiteralPath (Join-Path $folder 'C3Link.exe')
        if (Test-Path -LiteralPath (Join-Path $folder 'WebView2Loader.dll')) {
            Get-Item -LiteralPath (Join-Path $folder 'WebView2Loader.dll')
        }
        Get-Item -LiteralPath (Join-Path $folder 'WebView2-README.txt')
        Get-ChildItem -LiteralPath (Join-Path $folder 'WebView2') -File -Recurse -Force
    )
    $output = [IO.Compression.ZipFile]::Open($zip, [IO.Compression.ZipArchiveMode]::Create)
    try {
        foreach ($file in $files) {
            $relative = $file.FullName.Substring($folder.Length + 1).Replace('\', '/')
            [IO.Compression.ZipFileExtensions]::CreateEntryFromFile(
                $output, $file.FullName, "$name/$relative", [IO.Compression.CompressionLevel]::Optimal
            ) | Out-Null
        }
    } finally {
        $output.Dispose()
    }
}
if (-not (Test-Path -LiteralPath $archive)) {
    if ($Offline) { throw "Missing Microsoft runtime cabinet $archive" }
    curl.exe --fail --location --retry 2 --silent --show-error -o $archive $url
    Assert-C3WebViewResult 'WebView2 download'
}
if ((Get-FileHash -LiteralPath $archive -Algorithm SHA256).Hash -ne $expected) {
    throw "Unexpected WebView2 archive hash: $archive"
}
Assert-C3MicrosoftSignature $archive

$previous = @{}
foreach ($key in 'Path','CARGO_HOME','CARGO_TARGET_DIR','CARGO_NET_OFFLINE','npm_config_offline','TAURI_CONFIG','TEMP','TMP') {
    $previous[$key] = [Environment]::GetEnvironmentVariable($key, 'Process')
}
Push-Location $desktop
try {
    if ($LocalTools) {
        $env:Path = (Join-Path $cache 'tools/bin') + ';' + $env:Path
        $env:CARGO_HOME = Join-Path $cache 'cargo'
    }
    if ($Offline) {
        $env:CARGO_NET_OFFLINE = 'true'
        $env:npm_config_offline = 'true'
    }
    $env:TAURI_CONFIG = $null
    $scratch = New-Item -ItemType Directory -Force -Path (Join-Path $work 'tmp')
    $env:TEMP = $scratch.FullName
    $env:TMP = $scratch.FullName
    $env:CARGO_TARGET_DIR = Join-Path $work 'target'
    $target = (rustc.exe -vV | Select-String '^host: ').Line.Substring(6).Trim()
    if ($target -notin 'x86_64-pc-windows-msvc','x86_64-pc-windows-gnu') { throw "Unexpected host $target" }
    npm.cmd run build
    Assert-C3WebViewResult 'Frontend build'
    $project = Join-Path $work ("stage-" + [guid]::NewGuid().ToString('N').Substring(0,8))
    $src = Join-Path $project 'src-tauri'
    New-Item -ItemType Directory -Path $src | Out-Null
    Copy-Item -LiteralPath (Join-Path $desktop 'dist') -Destination $project -Recurse
    foreach ($entry in 'src','icons','capabilities','Cargo.toml','Cargo.lock','build.rs') {
        Copy-Item -LiteralPath (Join-Path $PSScriptRoot $entry) -Destination $src -Recurse
    }
    $config = Get-Content -LiteralPath (Join-Path $PSScriptRoot 'tauri.conf.json') -Raw -Encoding UTF8 | ConvertFrom-Json
    $config.bundle.windows.webviewInstallMode = @{type='fixedRuntime';path='WebView2'}
    [IO.File]::WriteAllText((Join-Path $src 'tauri.conf.json'), ($config | ConvertTo-Json -Depth 64), $utf8)
    expand.exe '-F:*' $archive $src | Out-File -FilePath (Join-Path $project 'expand.log')
    Assert-C3WebViewResult 'WebView2 extraction'
    Rename-Item -LiteralPath (Join-Path $src $runtimeName) -NewName 'WebView2'
    $browser = Join-Path $src 'WebView2/msedgewebview2.exe'
    Assert-C3MicrosoftSignature $browser
    if ((Get-Item -LiteralPath $browser).VersionInfo.ProductVersion -ne $runtimeVersion) {
        throw 'Runtime version mismatch'
    }
    Set-Location -LiteralPath $src
    if ($target -eq 'x86_64-pc-windows-gnu') {
        cargo.exe rustc --release --locked --features custom-protocol -- -Clink-self-contained=yes
    } else {
        cargo.exe build --release --locked --features custom-protocol
    }
    Assert-C3WebViewResult 'Fixed WebView2 application build'
    $name = "C3Link_$($config.version)_x64-WebView2"
    $release = Join-Path $env:CARGO_TARGET_DIR 'release'
    $portable = Join-Path $dest "C3Link_$($config.version)_x64-Portable-WebView2"
    if (Test-Path -LiteralPath $portable) {
        throw "Output folder already exists, keep it or move it before rebuilding: $portable"
    }
    New-Item -ItemType Directory -Path $portable | Out-Null
    Copy-Item -LiteralPath (Join-Path $release 'c3link.exe') -Destination (Join-Path $portable 'C3Link.exe')
    if ($target -eq 'x86_64-pc-windows-gnu') {
        Copy-Item -LiteralPath (Join-Path $release 'WebView2Loader.dll') -Destination $portable
    }
    # Only ship files from this verified cabinet, even if the build cache contains older versions.
    Copy-Item -LiteralPath (Join-Path $src 'WebView2') -Destination $portable -Recurse
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'WebView2-README.txt') -Destination $portable
    Get-ChildItem -LiteralPath $portable -File -Recurse | Measure-Object Length -Sum | Format-List Count,Sum
    Write-Host "Launch: $portable\C3Link.exe"
    if (-not $NoZip) {
        $zip = Join-Path $dest "$name.zip"
        New-C3PortableZip $portable $zip
        $sum = (Get-FileHash -LiteralPath $zip -Algorithm SHA256).Hash.ToLowerInvariant()
        "$sum  $name.zip" | Set-Content -LiteralPath "$zip.sha256" -Encoding Ascii
        Write-Host "Portable ZIP: $zip"
    }
} finally {
    Pop-Location
    foreach ($key in $previous.Keys) {
        [Environment]::SetEnvironmentVariable($key, $previous[$key], 'Process')
    }
}
