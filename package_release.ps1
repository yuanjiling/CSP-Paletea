$ErrorActionPreference = 'Stop'

$root = $PSScriptRoot
$dist = Join-Path $root 'dist'
$release = Join-Path $dist 'release'
$staging = Join-Path $dist ('.release-' + [guid]::NewGuid().ToString('N'))
$backup = Join-Path $staging 'previous'
$package = Join-Path $staging 'release'
$linux = Join-Path $package 'server-linux'
$windows = Join-Path $package 'server-windows'
$plugin = Join-Path $package 'PlugIn/PAINT'
$bin = Join-Path $root 'build/bin'

& (Join-Path $root 'build.bat')
if ($LASTEXITCODE -ne 0) { throw 'Windows build failed.' }

try {
    New-Item -ItemType Directory -Path $linux, $windows, $plugin -Force | Out-Null
    Copy-Item -LiteralPath (Join-Path $bin 'csp-paletea-drawpile-server.exe'),
        (Join-Path $bin 'start-csp-paletea-drawpile-server.cmd') -Destination $windows
    Copy-Item -LiteralPath (Join-Path $bin 'CSPPaleteaPlugin.dll') -Destination $plugin

    $archive = Join-Path $staging 'server-source.tar.gz'
    tar.exe -czf $archive -C $root install-csp-paletea-drawpile-server.sh CMakeLists.txt include/csp_paletea src/core/protocol.cpp src/core/canvas_engine.cpp src/core/room_server.cpp src/core/multi_room_server.cpp src/server/main_server.cpp
    if ($LASTEXITCODE -ne 0) { throw 'Linux server source archive failed.' }

    $setup = @'
#!/usr/bin/env bash
set -euo pipefail

if [[ $(uname -s) != Linux || ! -d /run/systemd/system ]]; then
    printf '%s\n' 'This installer requires Linux with systemd.' >&2
    exit 1
fi

setup_dir=$(mktemp -d)
trap 'rm -rf -- "$setup_dir"' EXIT
sed '1,/^__CSP_PALETEA_ARCHIVE__$/d' "${BASH_SOURCE[0]}" | base64 -d | tar -xz -C "$setup_dir"

if ! command -v cmake >/dev/null || ! command -v g++ >/dev/null || ! command -v make >/dev/null; then
    if ! command -v apt-get >/dev/null; then
        printf '%s\n' 'Install CMake, g++ and make, then run this installer again.' >&2
        exit 1
    fi
    read -r -p 'Install cmake and build-essential now? [y/N] ' answer
    [[ $answer == [yY] ]] || exit 0
    admin=()
    if (( EUID != 0 )); then
        admin=(sudo)
    fi
    "${admin[@]}" apt-get update
    "${admin[@]}" apt-get install -y cmake build-essential
fi

bash "$setup_dir/install-csp-paletea-drawpile-server.sh"
exit 0
__CSP_PALETEA_ARCHIVE__
'@
    $payload = [Convert]::ToBase64String([IO.File]::ReadAllBytes($archive), 'InsertLineBreaks')
    $setupPath = Join-Path $linux 'csp-paletea-drawpile-ubuntu-setup.sh'
    [IO.File]::WriteAllText($setupPath, (($setup + "`n" + $payload + "`n") -replace "`r`n", "`n"), [Text.UTF8Encoding]::new($false))

    Copy-Item -LiteralPath (Join-Path $root 'release_readme.txt') -Destination (Join-Path $package '安装说明.txt')

    if (Test-Path -LiteralPath $release) {
        Move-Item -LiteralPath $release -Destination $backup
    }
    try {
        Move-Item -LiteralPath $package -Destination $release
    } catch {
        if (Test-Path -LiteralPath $backup) {
            Move-Item -LiteralPath $backup -Destination $release
        }
        throw
    }
    Write-Host "Release ready: $release"
} finally {
    if ((Test-Path -LiteralPath $staging) -and
        ((Test-Path -LiteralPath $release) -or !(Test-Path -LiteralPath $backup))) {
        $resolvedStage = (Resolve-Path -LiteralPath $staging).Path
        if ($resolvedStage -eq [IO.Path]::GetFullPath($staging)) {
            Remove-Item -LiteralPath $resolvedStage -Recurse -Force
        }
    }
}
