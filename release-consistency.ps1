[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$ReleaseDir,
    [string]$Root = $PSScriptRoot,
    [switch]$Create
)

# Default to a read-only check of the archived release, independent of HEAD.
# Only -Create may bind a new directory to a verified firmware build.
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem
$Root = (Resolve-Path -LiteralPath $Root).Path
$ReleaseDir = (Resolve-Path -LiteralPath $ReleaseDir).Path

function Get-C3Sha256([string]$Path) {
    if (!(Test-Path -LiteralPath $Path -PathType Leaf)) { throw "Missing release input: $Path" }
    return (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash.ToLowerInvariant()
}

function Get-C3ZipEntrySha256([string]$ZipPath, [string]$EntryName) {
    if (!(Test-Path -LiteralPath $ZipPath -PathType Leaf)) { throw "Missing ZIP file: $ZipPath" }
    $zip = [IO.Compression.ZipFile]::OpenRead($ZipPath)
    try {
        $entry = $zip.GetEntry($EntryName)
        if (!$entry) { throw "Missing ZIP entry $EntryName in $(Split-Path -Leaf $ZipPath)" }
        $stream = $entry.Open()
        try {
            return (Get-FileHash -InputStream $stream -Algorithm SHA256).Hash.ToLowerInvariant()
        } finally { $stream.Dispose() }
    } finally { $zip.Dispose() }
}

function Get-C3RecordText([byte[]]$Bytes, [int]$Offset, [int]$Length) {
    return [Text.Encoding]::ASCII.GetString($Bytes, $Offset, $Length).Split([char]0)[0]
}

function Write-C3Utf8File([string]$Path, [string]$Text) {
    $stream = [IO.File]::Open($Path, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write)
    try {
        $bytes = [Text.Encoding]::UTF8.GetBytes($Text)
        $stream.Write($bytes, 0, $bytes.Length)
    } finally { $stream.Dispose() }
}

function Assert-C3ZipFirmware($FirmwareZip, $CombinedZip, $AppHash, $BootHash, $TableHash) {
    $hashes = [ordered]@{
        'bootloader.bin' = $BootHash
        'partition-table.bin' = $TableHash
        'c3link.bin' = $AppHash
    }
    foreach ($entry in $hashes.Keys) {
        if ((Get-C3ZipEntrySha256 $FirmwareZip $entry) -ne $hashes[$entry]) {
            throw "Firmware ZIP $entry differs from dist/firmware or recorded image"
        }
        if ((Get-C3ZipEntrySha256 $CombinedZip "firmware/$entry") -ne $hashes[$entry]) {
            throw "Combined ZIP firmware/$entry differs from dist/firmware or recorded image"
        }
    }
}

$jsonPath = Join-Path $ReleaseDir '构建一致性.json'
$mdPath = Join-Path $ReleaseDir '构建一致性.md'
if (!$Create) {
    $archive = Get-Content -LiteralPath $jsonPath -Raw -Encoding utf8 | ConvertFrom-Json
    $version = $archive.version
    $fw = $archive.firmware
    if ($archive.schema -notin 1, 2 -or $archive.product -cne 'C3Link' -or
        $version -notmatch '^\d+\.\d+\.\d+$' -or $archive.desktop.version -cne $version -or
        $fw.gitDirty -isnot [bool] -or $fw.gitDirty -or
        $fw.gitCommit -cnotmatch '^(?:[0-9a-f]{40}|[0-9a-f]{64})$') {
        throw 'Invalid archived release identity'
    }
    $md = Get-Content -LiteralPath $mdPath -Raw -Encoding utf8
    if (!$md.Contains($fw.gitCommit) -or !$md.Contains($fw.appSha256) -or
        ($archive.schema -eq 2 -and (Get-C3Sha256 $mdPath) -ne $archive.markdownSha256)) {
        throw 'Archived Markdown differs from the release record'
    }
    $base = "C3Link_$($version)_x64"
    $fwName = "C3Link_Firmware_$version.zip"
    $combinedName = "C3Link_$version.zip"
    $names = @($fwName, $combinedName, "$base-offline-setup.exe", "$base-WebView2.zip", "$base-Portable-WebView2/C3Link.exe")
    if ($archive.packages.Count -ne $names.Count) { throw 'Unexpected release package count' }
    foreach ($name in $names) {
        $items = @($archive.packages | Where-Object { $_.name -ceq $name })
        $path = Join-Path $ReleaseDir $name
        if ($items.Count -ne 1 -or (Get-C3Sha256 $path) -ne $items[0].sha256 -or
            (Get-Item -LiteralPath $path).Length -ne $items[0].sizeBytes) {
            throw "Archived package mismatch: $name"
        }
    }
    Assert-C3ZipFirmware "$ReleaseDir/$fwName" "$ReleaseDir/$combinedName" $fw.appSha256 $fw.bootloaderSha256 $fw.partitionTableSha256
    Write-Host "Verified archived C3Link v$version, recorded commit $($fw.gitCommit) (read only)"
    return
}
if ((Test-Path -LiteralPath $jsonPath) -or (Test-Path -LiteralPath $mdPath)) {
    throw 'Release record already exists; use a new directory or omit -Create for read-only verification'
}

$package = Get-Content -Raw -Encoding UTF8 -LiteralPath (Join-Path $Root 'desktop/package.json') | ConvertFrom-Json
$version = [string]$package.version
if ($version -notmatch '^\d+\.\d+\.\d+$') { throw "Invalid desktop package version: $version" }

$project = Get-Content -Raw -Encoding UTF8 -LiteralPath (Join-Path $Root 'device/CMakeLists.txt')
if ($project -notmatch '(?m)^\s*set\(PROJECT_VER\s+"([^"]+)"\)') { throw 'Missing firmware version in device/CMakeLists.txt' }
$fwVersion = $Matches[1]
if ($fwVersion -cne $version) { throw "Firmware CMake version $fwVersion differs from desktop package version $version" }

$tauri = Get-Content -Raw -Encoding UTF8 -LiteralPath (Join-Path $Root 'desktop/src-tauri/tauri.conf.json') | ConvertFrom-Json
$desktopVersion = [string]$tauri.version
if ($desktopVersion -cne $version) { throw "Desktop tauri.conf version $desktopVersion differs from package version $version" }
$cargo = Get-Content -Raw -Encoding UTF8 -LiteralPath (Join-Path $Root 'desktop/src-tauri/Cargo.toml')
if ($cargo -notmatch '(?m)^version\s*=\s*"([^"]+)"') { throw 'Missing desktop Cargo version' }
$cargoVersion = $Matches[1]
if ($cargoVersion -cne $version) { throw "Desktop Cargo version $cargoVersion differs from package version $version" }

. "$PSScriptRoot/build-source.ps1"
$stampPath = Join-Path $Root 'device/build/c3link-source.json'
if (!(Test-Path -LiteralPath $stampPath -PathType Leaf)) { throw 'Missing firmware build source record' }
$stamp = Get-Content -LiteralPath $stampPath -Raw -Encoding utf8 | ConvertFrom-Json
Assert-C3ReleaseSource $Root $stamp
$commit = $stamp.gitCommit
$branch = $stamp.gitBranch

$flashArgs = Get-Content -Raw -Encoding UTF8 -LiteralPath (Join-Path $Root 'device/build/flasher_args.json') | ConvertFrom-Json
if ($flashArgs.extra_esptool_args.chip -cne 'esp32c3' -or
    $flashArgs.flash_settings.flash_size -cne '4MB' -or
    $flashArgs.flash_settings.flash_mode -cne 'dio' -or
    $flashArgs.flash_settings.flash_freq -cne '80m') {
    throw 'Flash target or flash settings differ from ESP32-C3 / 4MB / dio / 80m'
}
$expectedFiles = [ordered]@{
    '0x0' = 'bootloader/bootloader.bin'
    '0x8000' = 'partition_table/partition-table.bin'
    '0x10000' = 'c3link.bin'
}
foreach ($offset in $expectedFiles.Keys) {
    if ($flashArgs.flash_files.$offset -cne $expectedFiles[$offset]) {
        throw "Unexpected firmware file at flash offset $offset"
    }
}

$buildApp = Join-Path $Root 'device/build/c3link.bin'
$buildBoot = Join-Path $Root 'device/build/bootloader/bootloader.bin'
$buildTable = Join-Path $Root 'device/build/partition_table/partition-table.bin'
$distApp = Join-Path $Root 'dist/firmware/c3link.bin'
$distBoot = Join-Path $Root 'dist/firmware/bootloader.bin'
$distTable = Join-Path $Root 'dist/firmware/partition-table.bin'
$buildAppHash = Get-C3Sha256 $buildApp
$distAppHash = Get-C3Sha256 $distApp
$distBootHash = Get-C3Sha256 $distBoot
$distTableHash = Get-C3Sha256 $distTable
if ($buildAppHash -ne $distAppHash) { throw "c3link.bin differs between build and dist: build $buildAppHash, dist $distAppHash" }
if ((Get-C3Sha256 $buildBoot) -ne $distBootHash) { throw 'bootloader.bin differs between build and dist' }
if ((Get-C3Sha256 $buildTable) -ne $distTableHash) { throw 'partition-table.bin differs between build and dist' }

$app = [IO.File]::ReadAllBytes($distApp)
if ($app.Length -lt 176 -or $app[0] -ne 0xe9 -or
    [BitConverter]::ToUInt16($app, 12) -ne 5 -or
    [BitConverter]::ToUInt32($app, 32) -ne [Convert]::ToUInt32('ABCD5432', 16)) {
    throw 'Invalid ESP32-C3 application image or descriptor'
}
$appVersion = Get-C3RecordText $app 48 32
$appProduct = Get-C3RecordText $app 80 32
$compiledTime = Get-C3RecordText $app 112 16
$compiledDate = Get-C3RecordText $app 128 16
$idfVersion = Get-C3RecordText $app 144 32
if ($appProduct -cne 'c3link') { throw "Firmware descriptor product is $appProduct, expected c3link" }
if ($appVersion -cne $version) { throw "Firmware descriptor version $appVersion differs from package version $version" }
if ($idfVersion -notmatch '^v?6\.1(\.|$)') { throw "Firmware descriptor ESP-IDF version is $idfVersion, expected 6.1.x" }
if ($app.Length -gt 0x200000) { throw "Firmware application exceeds the 2 MiB factory slot: $($app.Length) bytes" }
if ($stamp.schema -ne 1 -or $stamp.espIdfVersion -cne $idfVersion -or !$stamp.compiler -or
    $stamp.compilerSha256 -cnotmatch '^[0-9a-f]{64}$' -or $stamp.appSha256 -cne $buildAppHash -or
    $stamp.bootloaderSha256 -cne $distBootHash -or $stamp.partitionTableSha256 -cne $distTableHash) {
    throw 'Firmware does not match the compile-time source record'
}

$fwName = "C3Link_Firmware_$version.zip"
$combinedName = "C3Link_$version.zip"
$base = "C3Link_$($version)_x64"
$fwZip = Join-Path $ReleaseDir $fwName
$releaseZip = Join-Path $ReleaseDir $combinedName
$distZip = Join-Path $Root "dist/$combinedName"
$installerRel = "$base-offline-setup.exe"
$webviewRel = "$base-WebView2.zip"
$portableRel = "$base-Portable-WebView2/C3Link.exe"
if ((Get-C3Sha256 $distZip) -ne (Get-C3Sha256 $releaseZip)) {
    throw "Release directory $combinedName differs from dist/$combinedName"
}

Assert-C3ZipFirmware $fwZip $releaseZip $distAppHash $distBootHash $distTableHash

$packages = [Collections.Generic.List[object]]::new()
foreach ($name in @($fwName, $combinedName, $installerRel, $webviewRel, $portableRel)) {
    $path = Join-Path $ReleaseDir $name
    $packages.Add([ordered]@{
        name = $name
        sha256 = Get-C3Sha256 $path
        sizeBytes = (Get-Item -LiteralPath $path).Length
    })
}

$packagedAt = [DateTimeOffset]::Now.ToString('yyyy-MM-ddTHH:mm:sszzz')
$record = [ordered]@{
    schema = 2
    product = 'C3Link'
    version = $version
    firmware = [ordered]@{
        gitCommit = $commit
        gitBranch = $branch
        gitDirty = $false
        espIdfVersion = $idfVersion
        compiler = $stamp.compiler
        compilerSha256 = $stamp.compilerSha256
        target = 'esp32c3'
        targetChip = 'ESP32-C3'
        flashSize = '4MB'
        flashSizeBytes = 4194304
        flashMode = 'dio'
        flashFreq = '80m'
        appOffset = '0x10000'
        partitionTableOffset = '0x8000'
        bootloaderOffset = '0x0'
        appSize = $app.Length
        appSha256 = $distAppHash
        bootloaderSha256 = $distBootHash
        partitionTableSha256 = $distTableHash
        compiledTime = $compiledTime
        compiledDate = $compiledDate
    }
    desktop = [ordered]@{
        packageName = [string]$package.name
        version = $desktopVersion
    }
    packages = $packages
    packagedAt = $packagedAt
    imageLocations = [ordered]@{
        deviceBuild = 'device/build/c3link.bin'
        distFirmware = 'dist/firmware/c3link.bin'
        firmwareZipEntry = 'c3link.bin'
        combinedZipEntry = 'firmware/c3link.bin'
    }
    boardReadback = 'not_checked'
}

$lines = [Collections.Generic.List[string]]::new()
$lines.Add("# C3Link v$version 构建一致性记录")
$lines.Add('')
$lines.Add("生成时间：$packagedAt（本机时区）  ")
$lines.Add('范围：离线构建、打包与校验；不访问串口，不含实板回读结果。')
$lines.Add('')
$lines.Add('| 项目 | 值 |')
$lines.Add('| --- | --- |')
$lines.Add("| 产品版本 | $version |")
$lines.Add("| 固件 Git 提交 | ``$commit``（分支 ``$branch``，工作区干净） |")
$lines.Add("| 固件编译时间 | $compiledDate $compiledTime（取自应用描述符） |")
$lines.Add("| 打包时间 | $packagedAt |")
$lines.Add("| ESP-IDF 版本 | $idfVersion |")
$lines.Add("| 编译器及 SHA-256 | $($stamp.compiler) / $($stamp.compilerSha256) |")
$lines.Add('| 芯片目标 | esp32c3（ESP32-C3） |')
$lines.Add('| Flash 容量 | 4 MiB（4MB，dio，80m） |')
$lines.Add("| 应用分区偏移 / 大小 | 0x10000 / $($app.Length) 字节 |")
$lines.Add("| 应用 SHA-256 | ``$distAppHash`` |")
$lines.Add("| 分区表偏移 / SHA-256 | 0x8000 / ``$distTableHash`` |")
$lines.Add("| Bootloader 偏移 / SHA-256 | 0x0 / ``$distBootHash`` |")
$lines.Add("| 上位机版本 | $desktopVersion |")
$lines.Add('| 实板分区回读 | 未在本脚本中执行（见实机验证记录） |')
$lines.Add('')
$lines.Add('应用镜像四处一致：`device/build/c3link.bin`、`dist/firmware/c3link.bin`、固件 ZIP 根目录 `c3link.bin`、组合 ZIP 内 `firmware/c3link.bin`，SHA-256 均为上表值；Bootloader 与分区表也已逐项核对。')
$lines.Add('')
$lines.Add('## 发布包 SHA-256')
$lines.Add('')
$lines.Add('| 文件 | 大小（字节） | SHA-256 |')
$lines.Add('| --- | ---: | --- |')
foreach ($pkg in $packages) {
    $lines.Add("| ``$($pkg.name)`` | $($pkg.sizeBytes) | ``$($pkg.sha256)`` |")
}
$lines.Add('')
$lines.Add('本记录由 `release-consistency.ps1` 在发布打包末尾生成；同目录的 `构建一致性.json` 是机器可读版本。')
$lines.Add('')

# Write only after every assertion has passed.
Assert-C3ReleaseSource $Root $stamp
Write-C3Utf8File $mdPath (($lines -join "`n") + "`n")
$record.markdownSha256 = Get-C3Sha256 $mdPath
Write-C3Utf8File $jsonPath ($record | ConvertTo-Json -Depth 8)
Write-Host "Verified release consistency for C3Link v$version"
Write-Host "  firmware commit: $commit"
Write-Host "  app SHA-256:     $distAppHash"
Write-Host "  record:          $jsonPath"
