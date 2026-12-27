# Builds the 32-bit proxy DLL (dinput8.dll). See BUILDING.md.
#   .\build.ps1                         build into .\build
#   .\build.ps1 -BuildDir D:\tmp\bsmp   build into another folder
#   .\build.ps1 -Install -GameDir "<BioShock Remastered>\Build\Final"
#                                       also copy dinput8.dll, arena_maps.ini and coop.ini (if absent) there
param([switch]$Install, [string]$Config = "Release", [string]$BuildDir = "", [string]$GameDir = "")
$ErrorActionPreference = "Stop"
$root = $PSScriptRoot
if (-not $BuildDir) { $BuildDir = Join-Path $root "build" }

# Find Visual Studio (or the Build Tools) with the C++ x86/x64 compilers.
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path $vswhere)) { throw "Visual Studio Installer not found (vswhere.exe). Install Visual Studio Build Tools with C++." }
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw "No Visual Studio with the C++ build tools found." }

# Import the x86 MSVC environment into this PowerShell session.
cmd /c "`"$vs\VC\Auxiliary\Build\vcvars32.bat`" >nul 2>nul && set" | ForEach-Object {
  if ($_ -match '^([^=]+)=(.*)$') { Set-Item -Path "env:$($Matches[1])" -Value $Matches[2] }
}

# CMake and Ninja: the copies bundled with Visual Studio, else whatever is on PATH.
$bundled = "$vs\Common7\IDE\CommonExtensions\Microsoft\CMake"
$cmake = if (Test-Path "$bundled\CMake\bin\cmake.exe") { "$bundled\CMake\bin\cmake.exe" } else { "cmake" }
$ninja = if (Test-Path "$bundled\Ninja\ninja.exe") { "$bundled\Ninja\ninja.exe" } else { "ninja" }

& $cmake -S $root -B $BuildDir -G Ninja "-DCMAKE_MAKE_PROGRAM=$ninja" "-DCMAKE_BUILD_TYPE=$Config"
if ($LASTEXITCODE) { throw "cmake configure failed" }
& $cmake --build $BuildDir
if ($LASTEXITCODE) { throw "build failed" }
"Built $BuildDir\dinput8.dll"

if ($Install) {
  if (-not $GameDir) { $GameDir = Join-Path $root "..\Build\Final" }
  if (-not (Test-Path (Join-Path $GameDir "BioshockHD.exe"))) {
    throw "BioshockHD.exe not found in '$GameDir'. Pass -GameDir with the game's Build\Final folder."
  }
  $game = Resolve-Path $GameDir
  Copy-Item "$BuildDir\dinput8.dll" "$game\dinput8.dll" -Force
  if (-not (Test-Path "$game\coop.ini")) { Copy-Item "$root\coop.ini" "$game\coop.ini" }
  Copy-Item "$root\arena_maps.ini" "$game\arena_maps.ini" -Force  # per-map arena overrides (shipped data)
  "Installed to $game"
}
