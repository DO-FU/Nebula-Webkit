# Run from the x64 Visual Studio developer shell.
param([string]$Build = "$PSScriptRoot\out\Streaming")
$ErrorActionPreference = 'Stop'
$oldPath = $env:Path
$Build = (Resolve-Path -LiteralPath $Build).Path
Push-Location "$PSScriptRoot\out"
try {
    $env:Path = "$Build\bin;$oldPath"
    & cl.exe /nologo /EHsc /std:c++20 "/I$PSScriptRoot\upstream\Source\ThirdParty\ANGLE\include" "$PSScriptRoot\tests\angle-texture.cpp" /link "/LIBPATH:$Build\lib" libEGL.lib libGLESv2.lib
    if ($LASTEXITCODE) { throw 'ANGLE check failed to compile' }
    & .\angle-texture.exe
    if ($LASTEXITCODE) { throw 'D3D11 texture import failed' }
} finally {
    $env:Path = $oldPath
    Pop-Location
}
