param(
  [Parameter(Mandatory = $true)][string]$BuildDir,
  [Parameter(Mandatory = $true)][string]$OutputDir
)
$ErrorActionPreference = 'Stop'
$build = (Resolve-Path $BuildDir).Path
New-Item -ItemType Directory -Force $OutputDir | Out-Null
$output = (Resolve-Path $OutputDir).Path
$work = Join-Path ([IO.Path]::GetTempPath()) ("rexglue-installer-" + [guid]::NewGuid())
New-Item -ItemType Directory $work | Out-Null
try {
  $stage = Join-Path $work 'sdk'
  $env:REXGLUE_SKIP_PACKAGE_REGISTRATION = '1'
  & cmake --install $build --config Release --prefix $stage
  if ($LASTEXITCODE -ne 0) { throw 'CMake install failed' }
  if (!(Test-Path "$stage/bin/rexglue.exe") -or !(Test-Path "$stage/lib/cmake/rexglue/rexglueConfig.cmake")) { throw 'The staged SDK is incomplete' }
  $exe = [IO.File]::OpenRead("$stage/bin/rexglue.exe")
  try {
    $reader = [IO.BinaryReader]::new($exe)
    $exe.Position = 0x3c
    $peOffset = $reader.ReadInt32()
    $exe.Position = $peOffset
    if ($reader.ReadUInt32() -ne 0x4550 -or $reader.ReadUInt16() -ne 0x8664) {
      throw 'Expected a Windows AMD64 executable'
    }
  } finally { $exe.Dispose() }
  $header = Get-Content "$stage/include/rex/version.h" -Raw
  if ($header -notmatch '(?m)^#define REXGLUE_VERSION_STRING "([A-Za-z0-9._+-]+)"') { throw 'Cannot read SDK version' }
  $version = $Matches[1]
  $compiler = Get-Command makensis.exe -ErrorAction SilentlyContinue
  if ($compiler) { $makensis = $compiler.Source } else { $makensis = "${env:ProgramFiles(x86)}\NSIS\makensis.exe" }
  if (!(Test-Path $makensis)) { throw 'NSIS makensis.exe was not found' }
  $installer = Join-Path $output "rexglue-sdk-$version-win-amd64.exe"
  & $makensis "/DSTAGE=$stage" "/DOUTPUT=$installer" "/DVERSION=$version" (Join-Path $PSScriptRoot 'installer.nsi')
  if ($LASTEXITCODE -ne 0) { throw 'NSIS failed' }
  Write-Output $installer
} finally {
  Remove-Item Env:REXGLUE_SKIP_PACKAGE_REGISTRATION -ErrorAction SilentlyContinue
  Remove-Item -Recurse -Force $work -ErrorAction SilentlyContinue
}
