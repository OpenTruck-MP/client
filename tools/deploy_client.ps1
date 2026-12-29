# Builds the client and deploys it.
#   opentruck.dll      -> bin\win_x64\plugins\ of ATS and ETS2, each one installed (only while that game is NOT running)
#   opentruck_core.dll -> %LOCALAPPDATA%\opentruck\core\  (hot-reloaded by the running plugin within ~0.5 s)
# Usage: tools\deploy_client.ps1 [-CoreOnly] [-Config Release|Debug]
param([switch]$CoreOnly, [string]$Config = 'Release')
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$build = Join-Path $root 'build\client'
$steam = 'C:\Program Files (x86)\Steam\steamapps\common'
$games = @(  # shared/games.h
    @{ Name = 'ATS'; Bin = "$steam\American Truck Simulator\bin\win_x64"; Exe = 'amtrucks' },
    @{ Name = 'ETS2'; Bin = "$steam\Euro Truck Simulator 2\bin\win_x64"; Exe = 'eurotrucks2' }
)

if (-not (Test-Path (Join-Path $build 'CMakeCache.txt'))) {
    cmake -S $root -B $build -G 'Visual Studio 17 2022' -A x64
    if ($LASTEXITCODE) { throw 'cmake configure failed' }
}
$targets = if ($CoreOnly) { @('opentruck_core') } else { @('opentruck', 'opentruck_core') }
cmake --build $build --config $Config --target $targets -- /nologo /v:minimal
if ($LASTEXITCODE) { throw 'build failed' }

$out = Join-Path $build $Config
$coreDir = Join-Path $env:LOCALAPPDATA 'opentruck\core'
New-Item -ItemType Directory -Force $coreDir | Out-Null
# Dev marker: the self-updater reports new builds but doesn't install them over a dev deploy (docs/16). The installers remove it.
Set-Content (Join-Path $coreDir 'dev') 'dev deploy: the self-updater does not install updates while this file exists (docs/16)'
Copy-Item (Join-Path $out 'opentruck_core.dll') (Join-Path $coreDir 'opentruck_core.dll') -Force
Write-Host "core -> $coreDir"

if (-not $CoreOnly) {
    foreach ($game in $games) {
        if (-not (Test-Path (Join-Path $game.Bin "$($game.Exe).exe"))) { continue }
        if (Get-Process $game.Exe -ErrorAction SilentlyContinue) {
            Write-Warning "$($game.Name) is running: its plugin not replaced (core was). Close the game to update opentruck.dll."
            continue
        }
        $plugins = Join-Path $game.Bin 'plugins'
        New-Item -ItemType Directory -Force $plugins | Out-Null
        Copy-Item (Join-Path $out 'opentruck.dll') (Join-Path $plugins 'opentruck.dll') -Force
        Write-Host "plugin -> $plugins"
    }
}
