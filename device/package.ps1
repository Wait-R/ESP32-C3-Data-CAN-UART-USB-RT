[CmdletBinding()]
param([pscustomobject]$ReleaseSource)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
if (-not $env:IDF_PATH) { throw 'Activate the ESP-IDF 6.1 environment first.' }

Push-Location $PSScriptRoot
try {
    if ($ReleaseSource) {
        $root = Split-Path -Parent $PSScriptRoot
        . "$root/build-source.ps1"
        Assert-C3ReleaseSource $root $ReleaseSource
    }
    $idf = Join-Path $env:IDF_PATH 'tools/idf.py'
    & python $idf build
    if ($LASTEXITCODE -ne 0) { throw 'Build failed.' }
    if ($ReleaseSource) { Write-C3FirmwareSource $root $ReleaseSource }

    $settings = Get-Content -Raw -LiteralPath 'build/flasher_args.json' | ConvertFrom-Json
    $layout = [ordered]@{
        '0x0' = 'bootloader/bootloader.bin'
        '0x8000' = 'partition_table/partition-table.bin'
        '0x10000' = 'c3link.bin'
    }
    if ($settings.extra_esptool_args.chip -ne 'esp32c3' -or
        $settings.flash_settings.flash_size -ne '4MB' -or
        $settings.flash_settings.flash_mode -ne 'dio' -or
        $settings.flash_settings.flash_freq -ne '80m') {
        throw 'Flash settings do not match FLASH.md.'
    }
    foreach ($offset in $layout.Keys) {
        if ($settings.flash_files.$offset -ne $layout[$offset]) {
            throw "Unexpected file at $offset."
        }
    }
    foreach ($image in @('build/bootloader/bootloader.bin', 'build/c3link.bin')) {
        & python -m esptool --chip esp32c3 image-info $image
        if ($LASTEXITCODE -ne 0) { throw "Cannot read $image." }
    }

    $output = Join-Path (Split-Path -Parent $PSScriptRoot) 'dist/firmware'
    New-Item -ItemType Directory -Force -Path $output | Out-Null
    $sums = foreach ($file in $layout.Values) {
        $name = Split-Path -Leaf $file
        $dest = Join-Path $output $name
        Copy-Item -LiteralPath (Join-Path 'build' $file) -Destination $dest
        $digest = (Get-FileHash -LiteralPath $dest -Algorithm SHA256).Hash
        "$digest  $name"
    }
    Set-Content -LiteralPath (Join-Path $output 'SHA256SUMS.txt') -Encoding ascii -Value $sums
    Copy-Item -LiteralPath 'FLASH.md' -Destination $output
    Write-Output "Packaged $output"
} finally {
    Pop-Location
}
