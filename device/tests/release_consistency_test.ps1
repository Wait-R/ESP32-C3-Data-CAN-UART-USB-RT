# Invoke from a source checkout. Fixtures live under ignored .build and never
# touch the real build, dist directory or release record.
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem
$source = (Resolve-Path "$PSScriptRoot/../..").Path
$script = Join-Path $source 'release-consistency.ps1'
. "$source/build-source.ps1"
$case = Join-Path $source ('.build/release-consistency-test-' + [Guid]::NewGuid().ToString('N'))
$release = Join-Path $case 'dist/C3Link-4.5.6-20990101-000000'
$version = '4.5.6'
$ok = $false

function Write-TestUtf8([string]$Path, [string]$Text) {
    [IO.File]::WriteAllText($Path, $Text, [Text.UTF8Encoding]::new($false))
}

function Write-TestImage([string]$Path, [string]$Version = '4.5.6', [string]$Product = 'c3link',
    [string]$Idf = 'v6.1', [uint16]$Chip = 5) {
    $image = [byte[]]::new(512)
    $image[0] = 0xe9
    [BitConverter]::GetBytes($Chip).CopyTo($image, 12)
    [byte[]]$magic = 0x32, 0x54, 0xcd, 0xab
    $magic.CopyTo($image, 32)
    [Text.Encoding]::ASCII.GetBytes($Version).CopyTo($image, 48)
    [Text.Encoding]::ASCII.GetBytes($Product).CopyTo($image, 80)
    [Text.Encoding]::ASCII.GetBytes('12:34:56').CopyTo($image, 112)
    [Text.Encoding]::ASCII.GetBytes('Dec 22 2026').CopyTo($image, 128)
    [Text.Encoding]::ASCII.GetBytes($Idf).CopyTo($image, 144)
    [IO.File]::WriteAllBytes($Path, $image)
}

function New-TestZip([string]$Path, [Collections.IDictionary]$Entries) {
    if (Test-Path -LiteralPath $Path) { Remove-Item -LiteralPath $Path -Force }
    $zip = [IO.Compression.ZipArchive]::new([IO.File]::Create($Path), [IO.Compression.ZipArchiveMode]::Create,
        $false, [Text.Encoding]::UTF8)
    try {
        foreach ($name in $Entries.Keys) {
            [void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile($zip, $Entries[$name], $name)
        }
    } finally { $zip.Dispose() }
}

function Assert-TestEqual($Actual, $Expected, [string]$What) {
    if ($Actual -ne $Expected) { throw "$What`: expected <$Expected>, got <$Actual>" }
}

function Get-TestHash([string]$Path) {
    (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash.ToLowerInvariant()
}

try {
    foreach ($dir in 'desktop/src-tauri', 'device/main/core', 'device/build/bootloader', 'device/build/partition_table',
        'dist/firmware', 'dist/desktop') {
        New-Item -ItemType Directory -Path (Join-Path $case $dir) -Force | Out-Null
    }
    New-Item -ItemType Directory -Path $release -Force | Out-Null
    Write-TestUtf8 "$case/.gitignore" "dist/`ndevice/build/`n.fixture-backup/`n.fixture-tamper*`n"
    Write-TestUtf8 "$case/desktop/package.json" '{"name":"c3link-desktop","version":"4.5.6"}'
    Write-TestUtf8 "$case/desktop/src-tauri/tauri.conf.json" '{"productName":"C3Link","version":"4.5.6"}'
    Write-TestUtf8 "$case/desktop/src-tauri/Cargo.toml" "[package]`nname = `"c3link`"`nversion = `"4.5.6`"`n"
    Write-TestUtf8 "$case/device/CMakeLists.txt" "cmake_minimum_required(VERSION 3.16)`nset(PROJECT_VER `"4.5.6`")`n"
    $flash = [ordered]@{
        write_flash_args = @('--flash-mode', 'dio', '--flash-size', '4MB', '--flash-freq', '80m')
        flash_settings = [ordered]@{ flash_mode = 'dio'; flash_size = '4MB'; flash_freq = '80m' }
        flash_files = [ordered]@{
            '0x0' = 'bootloader/bootloader.bin'
            '0x8000' = 'partition_table/partition-table.bin'
            '0x10000' = 'c3link.bin'
        }
        extra_esptool_args = [ordered]@{ chip = 'esp32c3' }
    }
    Write-TestUtf8 "$case/device/build/flasher_args.json" ($flash | ConvertTo-Json -Depth 5)
    Write-TestUtf8 "$case/device/build/compiler.exe" 'fixture compiler'
    Write-TestUtf8 "$case/device/build/project_description.json" (@{
        git_revision = 'v6.1'; c_compiler = "$case/device/build/compiler.exe"
    } | ConvertTo-Json)

    # Git must be clean before a release record is written. The image/build
    # outputs are ignored so tampering with them does not dirty the tree.
    # Match the production checkout's SHA-256 object format so a 64-character
    # commit ID is exercised instead of only the 40-character SHA-1 form.
    & git -C $case init --quiet --object-format=sha256
    if ($LASTEXITCODE -ne 0) { throw 'git init failed' }
    & git -C $case config user.name 'C3Link Fixture'
    & git -C $case config user.email 'fixture@example.invalid'
    & git -C $case add -A
    if ($LASTEXITCODE -ne 0) { throw 'git add failed' }
    & git -C $case commit --quiet -m 'fixture'
    if ($LASTEXITCODE -ne 0) { throw 'git commit failed' }
    $commit = ((& git -C $case rev-parse HEAD) | Select-Object -First 1).Trim()
    Assert-TestEqual $commit.Length 64 'SHA-256 fixture commit length'

    function Write-FixtureFirmware {
        Write-TestImage "$case/device/build/c3link.bin"
        Write-TestImage "$case/dist/firmware/c3link.bin"
        $boot = [byte[]]::new(512)
        for ($i = 0; $i -lt $boot.Length; $i++) { $boot[$i] = 0xa5 }
        [IO.File]::WriteAllBytes("$case/device/build/bootloader/bootloader.bin", $boot)
        [IO.File]::WriteAllBytes("$case/dist/firmware/bootloader.bin", $boot)
        $table = [byte[]]::new(512)
        for ($i = 0; $i -lt $table.Length; $i++) { $table[$i] = 0x5a }
        [IO.File]::WriteAllBytes("$case/device/build/partition_table/partition-table.bin", $table)
        [IO.File]::WriteAllBytes("$case/dist/firmware/partition-table.bin", $table)
        $fwZip = Join-Path $release "C3Link_Firmware_$version.zip"
        New-TestZip $fwZip ([ordered]@{
                'bootloader.bin' = "$case/dist/firmware/bootloader.bin"
                'partition-table.bin' = "$case/dist/firmware/partition-table.bin"
                'c3link.bin' = "$case/dist/firmware/c3link.bin"
            })
        $combined = Join-Path $case "dist/C3Link_$version.zip"
        New-TestZip $combined ([ordered]@{
                'firmware/bootloader.bin' = "$case/dist/firmware/bootloader.bin"
                'firmware/partition-table.bin' = "$case/dist/firmware/partition-table.bin"
                'firmware/c3link.bin' = "$case/dist/firmware/c3link.bin"
            })
        Copy-Item -LiteralPath $combined -Destination $release -Force
        foreach ($name in "C3Link_$($version)_x64-offline-setup.exe", "C3Link_$($version)_x64-WebView2.zip") {
            [IO.File]::WriteAllBytes((Join-Path $release $name), [Text.Encoding]::ASCII.GetBytes("fixture $name"))
        }
        $portableDir = Join-Path $release "C3Link_$($version)_x64-Portable-WebView2"
        New-Item -ItemType Directory -Path $portableDir -Force | Out-Null
        [IO.File]::WriteAllBytes((Join-Path $portableDir 'C3Link.exe'), [Text.Encoding]::ASCII.GetBytes('fixture portable exe'))
    }
    $initial = Get-C3ReleaseSource $case
    Write-FixtureFirmware
    Write-C3FirmwareSource $case $initial

    $trackedFiles = @(
        "dist/C3Link_$version.zip",
        "dist/firmware/c3link.bin",
        'device/build/c3link.bin',
        'device/build/c3link-source.json',
        'desktop/src-tauri/tauri.conf.json',
        'desktop/src-tauri/Cargo.toml'
    )
    $backup = Join-Path $case '.fixture-backup'
    foreach ($rel in $trackedFiles) {
        $dst = Join-Path $backup $rel
        New-Item -ItemType Directory -Path (Split-Path -Parent $dst) -Force | Out-Null
        Copy-Item -LiteralPath (Join-Path $case $rel) -Destination $dst -Force
    }
    Copy-Item -LiteralPath (Join-Path $release "C3Link_Firmware_$version.zip") -Destination "$backup/fw.zip" -Force
    Copy-Item -LiteralPath (Join-Path $release "C3Link_$version.zip") -Destination "$backup/combined.zip" -Force
    function Restore-Fixture {
        foreach ($rel in $trackedFiles) {
            Copy-Item -LiteralPath (Join-Path $backup $rel) -Destination (Join-Path $case $rel) -Force
        }
        Copy-Item -LiteralPath "$backup/fw.zip" -Destination (Join-Path $release "C3Link_Firmware_$version.zip") -Force
        Copy-Item -LiteralPath "$backup/combined.zip" -Destination (Join-Path $release "C3Link_$version.zip") -Force
        $portableDir = Join-Path $release "C3Link_$($version)_x64-Portable-WebView2"
        New-Item -ItemType Directory -Path $portableDir -Force | Out-Null
        foreach ($name in "C3Link_$($version)_x64-offline-setup.exe", "C3Link_$($version)_x64-WebView2.zip") {
            $path = Join-Path $release $name
            if (!(Test-Path -LiteralPath $path)) {
                [IO.File]::WriteAllBytes($path, [Text.Encoding]::ASCII.GetBytes("fixture $name"))
            }
        }
        $portable = Join-Path $portableDir 'C3Link.exe'
        if (!(Test-Path -LiteralPath $portable)) {
            [IO.File]::WriteAllBytes($portable, [Text.Encoding]::ASCII.GetBytes('fixture portable exe'))
        }
    }
    function Remove-Records {
        foreach ($name in '构建一致性.json', '构建一致性.md') {
            $path = Join-Path $release $name
            if (Test-Path -LiteralPath $path) { Remove-Item -LiteralPath $path -Force }
        }
    }
    function Test-Reject([string]$Label, [string]$Expected, [scriptblock]$Tamper) {
        Restore-Fixture
        Remove-Records
        & $Tamper
        $succeeded = $false
        try {
            & $script -Root $case -ReleaseDir $release -Create | Out-Null
            $succeeded = $true
        } catch {
            if (!$_.Exception.Message.Contains($Expected)) {
                throw "Unexpected failure for ${Label}: $($_.Exception.Message)"
            }
        }
        if ($succeeded) { throw "Expected rejection did not happen: $Label" }
        if ((Test-Path -LiteralPath (Join-Path $release '构建一致性.json')) -or
            (Test-Path -LiteralPath (Join-Path $release '构建一致性.md'))) {
            throw "Rejected release wrote a record: $Label"
        }
    }

    # Success path.
    & $script -Root $case -ReleaseDir $release -Create | Out-Null
    $json = Join-Path $release '构建一致性.json'
    $md = Join-Path $release '构建一致性.md'
    if (!(Test-Path -LiteralPath $json) -or !(Test-Path -LiteralPath $md)) { throw 'Record was not written' }
    $record = Get-Content -Raw -Encoding UTF8 -LiteralPath $json | ConvertFrom-Json
    $appHash = Get-TestHash "$case/dist/firmware/c3link.bin"
    Assert-TestEqual $record.version $version 'version'
    Assert-TestEqual $record.firmware.gitCommit $commit 'gitCommit'
    Assert-TestEqual $record.firmware.gitDirty $false 'gitDirty'
    Assert-TestEqual $record.firmware.espIdfVersion 'v6.1' 'espIdfVersion'
    Assert-TestEqual $record.firmware.compiler 'compiler.exe' 'compiler'
    Assert-TestEqual $record.firmware.compilerSha256 (Get-TestHash "$case/device/build/compiler.exe") 'compiler hash'
    Assert-TestEqual $record.markdownSha256 (Get-TestHash $md) 'markdown digest'
    Assert-TestEqual $record.firmware.target 'esp32c3' 'target'
    Assert-TestEqual $record.firmware.flashSize '4MB' 'flashSize'
    Assert-TestEqual $record.firmware.appSize 512 'appSize'
    Assert-TestEqual $record.firmware.appSha256 $appHash 'appSha256'
    Assert-TestEqual $record.firmware.bootloaderSha256 (Get-TestHash "$case/dist/firmware/bootloader.bin") 'bootloaderSha256'
    Assert-TestEqual $record.firmware.partitionTableSha256 (Get-TestHash "$case/dist/firmware/partition-table.bin") 'partitionTableSha256'
    Assert-TestEqual $record.desktop.version $version 'desktop version'
    Assert-TestEqual $record.packages.Count 5 'package count'
    $fwPackage = @($record.packages | Where-Object { $_.name -eq "C3Link_Firmware_$version.zip" })[0]
    Assert-TestEqual $fwPackage.sha256 (Get-TestHash (Join-Path $release "C3Link_Firmware_$version.zip")) 'firmware package hash'
    Assert-TestEqual $record.boardReadback 'not_checked' 'boardReadback'
    $mdText = Get-Content -Raw -Encoding UTF8 -LiteralPath $md
    if (!$mdText.Contains($commit) -or !$mdText.Contains($appHash) -or !$mdText.Contains('未在本脚本中执行')) {
        throw 'Markdown record is missing commit, app hash or the readback qualifier'
    }

    $originalJson = Get-TestHash $json
    $originalMd = Get-TestHash $md
    & $script -Root $case -ReleaseDir $release
    # Older archived records lack compiler and Markdown digests. Verification
    # must still work without writing those fields back into the old archive.
    $savedJson = [IO.File]::ReadAllBytes($json)
    $record.schema = 1
    $record.PSObject.Properties.Remove('markdownSha256')
    $record.firmware.PSObject.Properties.Remove('compiler')
    $record.firmware.PSObject.Properties.Remove('compilerSha256')
    Write-TestUtf8 $json ($record | ConvertTo-Json -Depth 8)
    $legacyHash = Get-TestHash $json
    & $script -Root $case -ReleaseDir $release
    Assert-TestEqual (Get-TestHash $json) $legacyHash 'legacy archive is read-only'
    [IO.File]::WriteAllBytes($json, $savedJson)
    try {
        & $script -Root $case -ReleaseDir $release -Create
        throw 'Overwriting a previous record succeeded'
    } catch { if (!$_.Exception.Message.Contains('Release record already exists')) { throw } }
    [IO.File]::AppendAllText("$release/C3Link_$version.zip", 'tamper')
    try {
        & $script -Root $case -ReleaseDir $release
        throw 'Archived tamper went undetected'
    } catch { if (!$_.Exception.Message.Contains('Archived package mismatch')) { throw } }
    Assert-TestEqual (Get-TestHash $json) $originalJson 'read-only JSON'
    Assert-TestEqual (Get-TestHash $md) $originalMd 'read-only Markdown'

    Test-Reject 'missing compile record' 'Missing firmware build source record' {
        Remove-Item -LiteralPath "$case/device/build/c3link-source.json"
    }
    Test-Reject 'changed build and dist' 'compile-time source record' {
        foreach ($path in "$case/device/build/c3link.bin", "$case/dist/firmware/c3link.bin") {
            [IO.File]::AppendAllText($path, 'same version, different bytes')
        }
    }
    Test-Reject 'dist firmware tamper' 'c3link.bin differs between build and dist' {
        $path = "$case/dist/firmware/c3link.bin"
        $bytes = [IO.File]::ReadAllBytes($path)
        $bytes[$bytes.Length - 1] = $bytes[$bytes.Length - 1] -bxor 1
        [IO.File]::WriteAllBytes($path, $bytes)
    }
    Test-Reject 'descriptor version tamper' 'Firmware descriptor version 9.9.9 differs' {
        Write-TestImage "$case/device/build/c3link.bin" -Version '9.9.9'
        Write-TestImage "$case/dist/firmware/c3link.bin" -Version '9.9.9'
    }
    Test-Reject 'wrong chip target' 'Invalid ESP32-C3 application image or descriptor' {
        Write-TestImage "$case/device/build/c3link.bin" -Chip 0
        Write-TestImage "$case/dist/firmware/c3link.bin" -Chip 0
    }
    Test-Reject 'wrong ESP-IDF version' 'Firmware descriptor ESP-IDF version is v5.5' {
        Write-TestImage "$case/device/build/c3link.bin" -Idf 'v5.5'
        Write-TestImage "$case/dist/firmware/c3link.bin" -Idf 'v5.5'
    }
    Test-Reject 'firmware ZIP entry tamper' 'Firmware ZIP c3link.bin differs from dist/firmware' {
        $tampered = "$case/.fixture-tamper-c3link.bin"
        $bytes = [IO.File]::ReadAllBytes("$case/dist/firmware/c3link.bin")
        $bytes[$bytes.Length - 1] = $bytes[$bytes.Length - 1] -bxor 2
        [IO.File]::WriteAllBytes($tampered, $bytes)
        New-TestZip (Join-Path $release "C3Link_Firmware_$version.zip") ([ordered]@{
                'bootloader.bin' = "$case/dist/firmware/bootloader.bin"
                'partition-table.bin' = "$case/dist/firmware/partition-table.bin"
                'c3link.bin' = $tampered
            })
    }
    Test-Reject 'combined ZIP entry tamper' 'Combined ZIP firmware/c3link.bin differs from dist/firmware' {
        $tampered = "$case/.fixture-tamper-c3link.bin"
        $bytes = [IO.File]::ReadAllBytes("$case/dist/firmware/c3link.bin")
        $bytes[$bytes.Length - 1] = $bytes[$bytes.Length - 1] -bxor 4
        [IO.File]::WriteAllBytes($tampered, $bytes)
        $entries = [ordered]@{
            'firmware/bootloader.bin' = "$case/dist/firmware/bootloader.bin"
            'firmware/partition-table.bin' = "$case/dist/firmware/partition-table.bin"
            'firmware/c3link.bin' = $tampered
        }
        $combined = "$case/dist/C3Link_$version.zip"
        New-TestZip $combined $entries
        Copy-Item -LiteralPath $combined -Destination $release -Force
    }
    Test-Reject 'combined ZIP differs from dist' 'Release directory C3Link_4.5.6.zip differs from dist/C3Link_4.5.6.zip' {
        $path = Join-Path $release "C3Link_$version.zip"
        [IO.File]::AppendAllText($path, 'tamper')
    }
    Test-Reject 'desktop version mismatch' 'Desktop tauri.conf version 4.5.7 differs' {
        Write-TestUtf8 "$case/desktop/src-tauri/tauri.conf.json" '{"productName":"C3Link","version":"4.5.7"}'
    }
    Test-Reject 'dirty working tree' 'Working tree is not clean' {
        Add-Content -LiteralPath "$case/desktop/src-tauri/Cargo.toml" -Value '# uncommitted change' -Encoding UTF8
    }
    Test-Reject 'missing package' 'Missing release input' {
        Remove-Item -LiteralPath (Join-Path $release "C3Link_$($version)_x64-WebView2.zip") -Force
    }
    $extra = Join-Path $case 'device/main/core/local_extra.c'
    Test-Reject 'untracked CMake glob source' 'Working tree is not clean' {
        Write-TestUtf8 $extra 'int local_only(void) { return 42; }'
    }
    Add-Content -LiteralPath "$case/.git/info/exclude" -Value '/device/main/core/local_extra.c' -Encoding ascii
    Test-Reject 'ignored CMake glob source' 'Untracked build inputs' {}
    Remove-Item -LiteralPath $extra
    Restore-Fixture
    & $script -Root $case -ReleaseDir $release -Create
    $originalJson = Get-TestHash $json
    $originalMd = Get-TestHash $md
    Add-Content -LiteralPath "$case/device/CMakeLists.txt" -Value '# commit B without a rebuild' -Encoding utf8
    & git -C $case commit --quiet -am 'change source without rebuilding'
    if ($LASTEXITCODE) { throw 'fixture commit B failed' }
    & $script -Root $case -ReleaseDir $release
    Assert-TestEqual (Get-TestHash $json) $originalJson 'must keep commit A'
    Assert-TestEqual (Get-TestHash $md) $originalMd 'must keep commit A Markdown'
    try {
        Write-C3FirmwareSource $case $initial
        throw 'Commit change during build went undetected'
    } catch { if (!$_.Exception.Message.Contains('Git source changed')) { throw } }
    Test-Reject 'old build on new HEAD' 'Git source changed' {}
    $ok = $true
    Write-Output 'PASS release source, untracked/ignored inputs, commit change, archive verification, firmware/desktop versions, image and package digests'
} finally {
    if ($ok -and (Test-Path -LiteralPath $case)) {
        $resolvedCase = (Resolve-Path -LiteralPath $case).Path
        $expectedPrefix = (Join-Path (Resolve-Path -LiteralPath (Join-Path $source '.build')).Path 'release-consistency-test-')
        if ($resolvedCase.StartsWith($expectedPrefix, [StringComparison]::OrdinalIgnoreCase)) {
            Remove-Item -LiteralPath $resolvedCase -Recurse -Force
        }
    } elseif (!$ok) {
        Write-Host "Fixture kept for inspection: $case"
    }
}
