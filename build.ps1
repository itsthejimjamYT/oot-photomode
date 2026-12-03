# Builds Photomode. Usage:  .\build.ps1 [core|core32|logic]   (core32 = the 32-bit build for old games, staged in dist\x86)
#
# Needs: Visual Studio 2022 (C++ desktop workload), CMake 3.25+, Ninja and vcpkg.
# Either set VCPKG_ROOT and have cmake + ninja on PATH, or set PM_TOOLCHAIN to a folder holding
# vcpkg\, cmake\bin\cmake.exe and ninja\ninja.exe (then vcpkg's caches and temp files go there too).
# An optional build.local.ps1 next to this file runs first: a place to set those variables on your own PC.
param([ValidateSet('core', 'core32', 'logic')][string]$Preset = 'core')
$ErrorActionPreference = 'Stop'

$root = $PSScriptRoot
if (Test-Path "$root\build.local.ps1") { . "$root\build.local.ps1" }
$tools = $env:PM_TOOLCHAIN
$cmake = 'cmake'
if ($tools) {
    $env:VCPKG_ROOT                 = "$tools\vcpkg"
    $env:VCPKG_DEFAULT_BINARY_CACHE = "$tools\vcpkg-cache\archives"
    $env:VCPKG_DOWNLOADS            = "$tools\vcpkg-cache\downloads"
    $env:TEMP = $env:TMP            = "$tools\tmp"
    New-Item -ItemType Directory -Force $env:TEMP, $env:VCPKG_DEFAULT_BINARY_CACHE, $env:VCPKG_DOWNLOADS | Out-Null
    $cmake = "$tools\cmake\bin\cmake.exe"
}
if ($Preset -ne 'logic' -and -not $env:VCPKG_ROOT) { throw "set VCPKG_ROOT (or PM_TOOLCHAIN) first" }
$env:VCPKG_DISABLE_METRICS = '1'

# Load the MSVC environment.
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -all -version "[17.0,18.0)" -products * -property installationPath |
    Where-Object { Test-Path "$_\VC\Auxiliary\Build\vcvars64.bat" } | Select-Object -First 1
$env:PATH = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer;$env:PATH"
$vcvars = if ($Preset -eq 'core32') { 'vcvars32.bat' } else { 'vcvars64.bat' }  # core32: the 32-bit compiler
& "$env:SystemRoot\System32\cmd.exe" /c "`"$vs\VC\Auxiliary\Build\$vcvars`" 10.0.19041.0 >nul 2>&1 & set" | ForEach-Object {
    if ($_ -match '^([^=]+)=(.*)$') { Set-Item "env:$($Matches[1])" $Matches[2] }
}
if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) { throw "vcvars64 did not put cl.exe on PATH" }
if ($tools) {
    $env:TEMP = $env:TMP = "$tools\tmp"
    $env:PATH = "$tools\ninja;$env:PATH"
}

$ErrorActionPreference = 'Continue'   # CMake writes status to stderr
Push-Location $root
try {
    & $cmake --preset $Preset
    if ($LASTEXITCODE) { throw "configure failed" }
    & $cmake --build "build\$Preset"
    if ($LASTEXITCODE) { throw "build failed" }
    & "build\$Preset\pm_logic_tests.exe"
    if ($LASTEXITCODE) { throw "logic tests failed" }
} finally { Pop-Location }
