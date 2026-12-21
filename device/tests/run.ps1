$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '../..')).Path
$build = Join-Path $root '.build'
New-Item -ItemType Directory -Force -Path $build | Out-Null
$bin = Join-Path $build 'nodes.exe'
$core = Join-Path $root 'device/main/core'
$files = (Get-ChildItem -LiteralPath $core -Filter '*.c').FullName
$peerBin = Join-Path $build 'radio-peer-test.exe'
$main = Join-Path $root 'device/main'
$stubs = Join-Path $PSScriptRoot 'stubs'
gcc -std=c11 -O2 -Wall -Wextra -Werror "-I$stubs" "-I$main" (Join-Path $PSScriptRoot 'radio_peer.c') (Join-Path $main 'radio_peer.c') -o $peerBin
if ($LASTEXITCODE) { throw 'ESP-NOW adapter test build failed' }
& $peerBin
if ($LASTEXITCODE) { throw 'ESP-NOW adapter tests failed' }
gcc -std=c11 -O2 -Wall -Wextra -Werror "-I$core" (Join-Path $PSScriptRoot 'nodes.c') $files -o $bin
if ($LASTEXITCODE) { throw 'C test build failed' }
& $bin
if ($LASTEXITCODE) { throw 'Device tests failed' }
foreach ($test in 'journal_test','history_test','transaction','history_faults') {
    $testBin = Join-Path $build "$test.exe"
    gcc -std=c11 -O2 -Wall -Wextra -Werror "-I$core" (Join-Path $PSScriptRoot "$test.c") $files -o $testBin
    if ($LASTEXITCODE) { throw "$test build failed" }
    & $testBin
    if ($LASTEXITCODE) { throw "$test failed" }
}
$boardBin = Join-Path $build 'board-test.exe'
gcc -std=c11 -O2 -Wall -Wextra -Werror "-I$core" (Join-Path $PSScriptRoot 'board_test.c') $files -o $boardBin
if ($LASTEXITCODE) { throw 'Board ADC test build failed' }
& $boardBin
if ($LASTEXITCODE) { throw 'Board ADC tests failed' }
$recoveryBin = Join-Path $build 'recovery-test.exe'
gcc -std=c11 -O2 -Wall -Wextra -Werror "-I$core" (Join-Path $PSScriptRoot 'recovery.c') $files -o $recoveryBin
if ($LASTEXITCODE) { throw 'Recovery test build failed' }
& $recoveryBin
if ($LASTEXITCODE) { throw 'Transaction or radio fault tests failed' }
$wiredBin = Join-Path $build 'wired-test.exe'
gcc -std=c11 -O2 -Wall -Wextra -Werror "-I$core" (Join-Path $PSScriptRoot 'wired_test.c') $files -o $wiredBin
if ($LASTEXITCODE) { throw 'TWAI host test build failed' }
& $wiredBin
if ($LASTEXITCODE) { throw 'TWAI host tests failed' }
node --experimental-strip-types (Join-Path $PSScriptRoot 'interop.mjs') $bin
if ($LASTEXITCODE) { throw 'Protocol tests failed' }
