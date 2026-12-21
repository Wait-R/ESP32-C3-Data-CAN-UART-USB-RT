# Bundle verified desktop and firmware releases without accessing a device.
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$root = $PSScriptRoot
$dist = Join-Path $root 'dist'
$version = (Get-Content -Raw -Encoding utf8 -LiteralPath (Join-Path $root 'desktop/package.json') | ConvertFrom-Json).version
if ($version -notmatch '^\d+\.\d+\.\d+$') { throw 'Invalid package version' }
$expected = @(
    "desktop/C3Link_${version}_x64-setup.exe"
    "desktop/C3Link_${version}_x64-portable.zip"
    'firmware/bootloader.bin'
    'firmware/partition-table.bin'
    'firmware/c3link.bin'
)
$verified = @{}
foreach ($folder in 'desktop','firmware') {
    $manifest = Join-Path $dist "$folder/SHA256SUMS.txt"
    foreach ($line in (Get-Content -LiteralPath $manifest)) {
        if ($line -notmatch '^([A-Fa-f0-9]{64})\s+([A-Za-z0-9_.-]+)$') { throw "Invalid checksum line $line" }
        $key = "$folder/$($Matches[2])"
        if ($key -notin $expected) { throw "Unexpected artifact $key" }
        $hash = (Get-FileHash -LiteralPath (Join-Path $dist $key) -Algorithm SHA256).Hash
        if ($hash -ne $Matches[1]) { throw "Checksum mismatch $key" }
        $verified[$key]=$hash
    }
}
if ($verified.Count -ne $expected.Count) { throw 'Release files missing from manifest' }
# Check the ESP-IDF app descriptor independently of the checksum manifest.
$project = Get-Content -Raw -Encoding UTF8 -LiteralPath (Join-Path $root 'device/CMakeLists.txt')
if ($project -notmatch '(?m)^\s*set\(PROJECT_VER\s+"(\d+\.\d+\.\d+)"\)') { throw 'Missing firmware version' }
$fwVersion = $Matches[1]
$app = [IO.File]::ReadAllBytes((Join-Path $dist 'firmware/c3link.bin'))
# The 24-byte image header and 8-byte segment header precede esp_app_desc_t.
if ($app.Length -lt 112 -or $app[0] -ne 0xe9 -or
    [BitConverter]::ToUInt16($app,12) -ne 5 -or
    [BitConverter]::ToUInt32($app,32) -ne [Convert]::ToUInt32('ABCD5432',16)) { throw 'Invalid ESP32-C3 image or app descriptor' }
$actual = [Text.Encoding]::ASCII.GetString($app,48,32).Split([char]0)[0]
$product = [Text.Encoding]::ASCII.GetString($app,80,32).Split([char]0)[0]
if ($product -cne 'c3link' -or $actual -cne $fwVersion) {
    throw "Firmware mismatch: expected c3link $fwVersion, got $product $actual"
}
# 2.1 and later need both diagnostic partitions. A valid older manifest can still describe
# a 3 MiB application slot and silently disable all persistent history.
if ([version]$fwVersion -ge [version]'2.1.0') {
    $table = [IO.File]::ReadAllBytes((Join-Path $dist 'firmware/partition-table.bin'))
    $layout = @(
        @('nvs',     1, 2,    0x009000, 0x006000),
        @('phy_init',1, 1,    0x00f000, 0x001000),
        @('factory', 0, 0,    0x010000, 0x200000),
        @('trend',   1, 0x41, 0x210000, 0x100000),
        @('store',   1, 2,    0x310000, 0x010000),
        @('diag',    1, 0x40, 0x320000, 0x0e0000)
    )
    if ($app.Length -gt 0x200000 -or $table.Length -lt 32 * $layout.Count) {
        throw 'Invalid diagnostic partition layout or application size'
    }
    $offset = 0
    foreach ($part in $layout) {
        if ([BitConverter]::ToUInt16($table,$offset) -ne 0x50aa -or
            $table[$offset+2] -ne $part[1] -or $table[$offset+3] -ne $part[2] -or
            [BitConverter]::ToUInt32($table,$offset+4) -ne $part[3] -or
            [BitConverter]::ToUInt32($table,$offset+8) -ne $part[4] -or
            [Text.Encoding]::ASCII.GetString($table,$offset+12,16).TrimEnd([char]0) -cne $part[0] -or
            [BitConverter]::ToUInt32($table,$offset+28) -ne 0) {
            throw "Invalid diagnostic partition layout at $($part[0])"
        }
        $offset += 32
    }
}
$flash = Get-Content -Encoding UTF8 -LiteralPath (Join-Path $dist 'firmware/FLASH.md') -TotalCount 1
if (!$flash.StartsWith("# C3Link v$fwVersion ")) { throw 'Firmware guide version mismatch' }
$desktop = Get-Content -Raw -Encoding UTF8 -LiteralPath (Join-Path $root 'desktop/src-tauri/tauri.conf.json') | ConvertFrom-Json
if ($desktop.version -cne $version) { throw 'Desktop version mismatch' }
Write-Output "Confirmed firmware $fwVersion and desktop $version"
$bundle = Join-Path $dist "C3Link_$version.zip"
$guide = Get-Content -LiteralPath (Join-Path $root 'docs/快速开始.md') -Raw -Encoding UTF8
$guide = $guide.Replace('](../device/FLASH.md)', '](firmware/FLASH.md)').Replace('](../验证记录.md)', '](验证记录.md)')
if (!$guide.Contains("**$fwVersion**") -or !$guide.Contains("[${version}]")) { throw 'Quick start version mismatch' }
$guide = $guide.Replace('](../', '](https://github.com/Wait-R/ESP32-C3-Data-CAN-UART-USB-RT/blob/main/')
[IO.File]::WriteAllText((Join-Path $dist '快速开始.md'), $guide, [Text.UTF8Encoding]::new($false))
Copy-Item -LiteralPath (Join-Path $root '验证记录.md') -Destination (Join-Path $dist '验证记录.md') -Force
$entries = $expected + @('firmware/FLASH.md','firmware/SHA256SUMS.txt','desktop/SHA256SUMS.txt','快速开始.md','验证记录.md')
Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem
$zip = [IO.Compression.ZipArchive]::new([IO.File]::Create($bundle),[IO.Compression.ZipArchiveMode]::Create,$false,[Text.Encoding]::UTF8)
try {
    foreach ($name in $entries) {
        $file = Join-Path $dist $name
        [void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile($zip, $file, $name)
    }
} finally { $zip.Dispose() }
$check = [IO.Compression.ZipFile]::OpenRead($bundle)
try {
    foreach ($name in $entries) {
        $entry = $check.GetEntry($name)
        if (!$entry -or $entry.Length -eq 0) { throw "Missing ZIP entry $name" }
        if ($verified.ContainsKey($name)) {
            $stream = $entry.Open()
            try {
                if ((Get-FileHash -InputStream $stream -Algorithm SHA256).Hash -ne $verified[$name]) {
                    throw "ZIP digest mismatch $name"
                }
            } finally { $stream.Dispose() }
        }
    }
} finally { $check.Dispose() }
$digest = (Get-FileHash -LiteralPath $bundle -Algorithm SHA256).Hash.ToLowerInvariant()
"$digest  C3Link_$version.zip" | Set-Content -LiteralPath "$bundle.sha256" -Encoding ascii
Write-Output "Verified $($entries.Count) entries in $bundle"
Write-Output $digest
