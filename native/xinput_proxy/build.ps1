[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$ZigPath
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$out = Join-Path $root 'out'
$zig = (Resolve-Path -LiteralPath $ZigPath).Path
$source = Join-Path $root 'proxy.c'
$hudSource = Join-Path $root 'battle_turn_hud.c'
$hudFrame = Join-Path $root 'hud_frame.c'
$settingsSource = Join-Path $root 'local_settings.c'
$battleRandom = Join-Path $root 'battle_random.c'
$atUiSource = Join-Path $root 'battle_at_ui.c'
$testSource = Join-Path $root 'tests\proxy_smoke.c'
$controlSource = Join-Path $root 'tests\test_input_ctl.c'
$fieldTestSource = Join-Path $root 'tests\field_input_smoke.c'
$dll = Join-Path $out 'XINPUT9_1_0.dll'
$testExe = Join-Path $out 'proxy_smoke.exe'
$controlExe = Join-Path $out 'test_input_ctl.exe'
$fieldTestExe = Join-Path $out 'field_input_smoke.exe'

New-Item -ItemType Directory -Force -Path $out | Out-Null

& $zig cc -target x86_64-windows-gnu -std=c11 -O2 -shared -Wall -Wextra -Werror `
    -o $dll $source $hudSource $hudFrame $settingsSource $battleRandom $atUiSource -lbcrypt -lgdi32 -lshell32 -ldxguid
if ($LASTEXITCODE -ne 0) {
    throw "Zig failed to build $dll"
}

& $zig cc -target x86_64-windows-gnu -std=c11 -O2 `
    -municode -o $testExe $testSource
if ($LASTEXITCODE -ne 0) {
    throw "Zig failed to build $testExe"
}

& $zig cc -target x86_64-windows-gnu -std=c11 -O2 `
    -municode -o $controlExe $controlSource
if ($LASTEXITCODE -ne 0) {
    throw "Zig failed to build $controlExe"
}

& $testExe $dll
if ($LASTEXITCODE -ne 0) {
    throw 'XInput proxy smoke test failed'
}

& $zig cc -target x86_64-windows-gnu -std=c11 -O2 -UNDEBUG `
    -o $fieldTestExe $fieldTestSource $hudSource $hudFrame $settingsSource $battleRandom $atUiSource -lbcrypt -lgdi32 -lshell32 -ldxguid
if ($LASTEXITCODE -ne 0) {
    throw "Zig failed to build $fieldTestExe"
}
& $fieldTestExe
if ($LASTEXITCODE -ne 0) {
    throw 'Field input smoke test failed'
}
$randomTestExe = Join-Path $out 'battle_random_smoke.exe'
& $zig cc -target x86_64-windows-gnu -std=c11 -O2 -Wall -Wextra -Werror -UNDEBUG `
    -o $randomTestExe (Join-Path $root 'tests/battle_random_smoke.c') $battleRandom
if ($LASTEXITCODE -ne 0) { throw 'Battle RNG smoke test could not compile' }
& $randomTestExe
if ($LASTEXITCODE -ne 0) { throw 'Battle RNG smoke test failed' }

$hudTest = Join-Path $out 'hud_frame_smoke.exe'
    & $zig cc -target x86_64-windows-gnu -std=c11 -O2 -UNDEBUG -o $hudTest (Join-Path $root 'tests/hud_frame_smoke.c') -ld3d11 -ldxguid
    if ($LASTEXITCODE -ne 0) { throw 'D3D11 HUD test could not compile' }
    & $hudTest
    if ($LASTEXITCODE -ne 0) { throw 'D3D11 HUD smoke test failed' }

Get-FileHash -LiteralPath $dll -Algorithm SHA256
Get-FileHash -LiteralPath $testExe -Algorithm SHA256
Get-FileHash -LiteralPath $controlExe -Algorithm SHA256
