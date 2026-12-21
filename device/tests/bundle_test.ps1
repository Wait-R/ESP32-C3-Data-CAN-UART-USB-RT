# Invoke from a source checkout. Fixtures never touch the real dist directory.
$ErrorActionPreference = 'Stop'
$source = (Resolve-Path "$PSScriptRoot/../..").Path
$case = Join-Path $source ('.build/bundle-test-' + [Guid]::NewGuid().ToString('N'))
foreach ($dir in 'device','desktop/src-tauri','docs','dist/desktop','dist/firmware') {
    New-Item -ItemType Directory -Path (Join-Path $case $dir) -Force | Out-Null
}
Copy-Item -LiteralPath "$source/bundle.ps1" -Destination $case
'{"version":"4.5.6"}' | Set-Content "$case/desktop/package.json","$case/desktop/src-tauri/tauri.conf.json" -Encoding ascii
'set(PROJECT_VER "1.2.3")' | Set-Content "$case/device/CMakeLists.txt" -Encoding ascii
'**1.2.3** [4.5.6]' | Set-Content "$case/docs/快速开始.md" -Encoding UTF8
'test' | Set-Content "$case/验证记录.md" -Encoding UTF8
'# C3Link v1.2.3 guide' | Set-Content "$case/dist/firmware/FLASH.md" -Encoding UTF8
function Write-TestManifest([string]$Folder, [string[]]$Names) {
    $lines = foreach ($name in $Names) {
        $path = Join-Path "$case/dist/$Folder" $name
        if (!(Test-Path -LiteralPath $path)) { 'fixture' | Set-Content -LiteralPath $path -Encoding ascii }
        "$((Get-FileHash -LiteralPath $path).Hash)  $name"
    }
    $lines | Set-Content "$case/dist/$Folder/SHA256SUMS.txt" -Encoding ascii
}
Write-TestManifest 'desktop' @('C3Link_4.5.6_x64-setup.exe','C3Link_4.5.6_x64-portable.zip')
function Test-C3Release([string]$Version,[byte]$Chip,[string]$Product,[string]$Failure) {
    $image = [byte[]]::new(112)
    $image[0] = 0xe9
    $image[12] = $Chip
    [byte[]]$magic = 0x32,0x54,0xcd,0xab
    $magic.CopyTo($image,32)
    [Text.Encoding]::ASCII.GetBytes($Version).CopyTo($image,48)
    [Text.Encoding]::ASCII.GetBytes($Product).CopyTo($image,80)
    [IO.File]::WriteAllBytes("$case/dist/firmware/c3link.bin",$image)
    Write-TestManifest 'firmware' @('c3link.bin','partition-table.bin','bootloader.bin')
    try {
        & "$case/bundle.ps1" | Out-Null
    } catch {
        if (!$Failure -or !$_.Exception.Message.Contains($Failure)) { throw }
        if (Test-Path "$case/dist/C3Link_4.5.6.zip") { throw 'Invalid release was written' }
        return
    }
    if ($Failure -or !(Test-Path "$case/dist/C3Link_4.5.6.zip.sha256")) { throw 'Release guard failed' }
}
Test-C3Release '1.2.2' 5 'c3link' 'Firmware mismatch'
Test-C3Release '1.2.3' 5 'other' 'Firmware mismatch'
Test-C3Release '1.2.3' 0 'c3link' 'Invalid ESP32-C3'
'set(PROJECT_VER "2.1.0")' | Set-Content "$case/device/CMakeLists.txt" -Encoding ascii
Test-C3Release '2.1.0' 5 'c3link' 'Invalid diagnostic partition layout'
[IO.File]::WriteAllBytes("$case/dist/firmware/partition-table.bin",[byte[]]::new(3072))
Test-C3Release '2.1.0' 5 'c3link' 'Invalid diagnostic partition layout at nvs'
'set(PROJECT_VER "2.2.0")' | Set-Content "$case/device/CMakeLists.txt" -Encoding ascii
Test-C3Release '2.2.0' 5 'c3link' 'Invalid diagnostic partition layout at nvs'
'set(PROJECT_VER "1.2.3")' | Set-Content "$case/device/CMakeLists.txt" -Encoding ascii
Test-C3Release '1.2.3' 5 'c3link' ''
Write-Output 'PASS release rejects stale firmware with valid checksums, wrong project/chip or diagnostic table, accepts independent versions'
