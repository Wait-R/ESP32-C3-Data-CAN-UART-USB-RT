# Shared by the Release entry point, the firmware build and final packaging.
# Capture Git before compiling. Recheck it after compiling and before publication.
function Get-C3ReleaseSource([string]$Root) {
    $commit = & git -C $Root rev-parse --verify HEAD
    if ($LASTEXITCODE -or $commit -cnotmatch '^(?:[0-9a-f]{40}|[0-9a-f]{64})$') {
        throw 'Cannot read firmware Git commit'
    }
    $branch = & git -C $Root rev-parse --abbrev-ref HEAD
    if ($LASTEXITCODE -or !$branch) { throw 'Cannot read Git branch' }
    $dirty = & git -C $Root status --porcelain --untracked-files=all
    if ($LASTEXITCODE) { throw 'Cannot read Git working tree status' }
    if ($dirty) { throw "Working tree is not clean: $($dirty -join ', ')" }
    # CMake's core/*.c glob also includes files hidden by local/global Git ignores.
    $other = & git -C $Root ls-files --others -- device/main desktop/src desktop/src-tauri/src
    if ($LASTEXITCODE) { throw 'Cannot enumerate untracked build inputs' }
    if ($other) { throw "Untracked build inputs: $($other -join ', ')" }
    return [pscustomobject]@{ gitCommit = $commit; gitBranch = $branch; gitDirty = $false }
}

function Assert-C3ReleaseSource([string]$Root, $Expected) {
    $current = Get-C3ReleaseSource $Root
    if ($Expected.gitDirty -isnot [bool] -or $Expected.gitDirty -or
        $Expected.gitCommit -cne $current.gitCommit -or $Expected.gitBranch -cne $current.gitBranch) {
        throw 'Git source changed since the build started; rebuild from the intended commit'
    }
}

function Write-C3FirmwareSource([string]$Root, $Before) {
    $build = Join-Path $Root 'device/build'
    $project = Get-Content -Raw -LiteralPath "$build/project_description.json" | ConvertFrom-Json
    $stamp = [ordered]@{
        schema = 1
        gitCommit = $Before.gitCommit
        gitBranch = $Before.gitBranch
        gitDirty = $Before.gitDirty
        espIdfVersion = $project.git_revision
        compiler = Split-Path -Leaf $project.c_compiler
        compilerSha256 = (Get-FileHash -LiteralPath $project.c_compiler -Algorithm SHA256).Hash.ToLowerInvariant()
        appSha256 = (Get-FileHash -LiteralPath "$build/c3link.bin" -Algorithm SHA256).Hash.ToLowerInvariant()
        bootloaderSha256 = (Get-FileHash -LiteralPath "$build/bootloader/bootloader.bin" -Algorithm SHA256).Hash.ToLowerInvariant()
        partitionTableSha256 = (Get-FileHash -LiteralPath "$build/partition_table/partition-table.bin" -Algorithm SHA256).Hash.ToLowerInvariant()
    }
    Assert-C3ReleaseSource $Root $Before
    $stamp | ConvertTo-Json | Set-Content -LiteralPath "$build/c3link-source.json" -Encoding utf8
}
