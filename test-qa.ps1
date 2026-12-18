#requires -Version 5.1
param([Parameter(Mandatory)][string]$SDK)
$ErrorActionPreference='Stop'
$SDK=(Resolve-Path $SDK).Path
$manifest=Get-Content "$SDK\engine.json" -Raw | ConvertFrom-Json
$test=(New-Item -ItemType Directory -Force "$PSScriptRoot\out\qa-$([guid]::NewGuid())").FullName
Copy-Item "$SDK\Release\bin\*" -Destination $test -Recurse
Push-Location $test
try {
    New-Item -ItemType Directory qa-rules | Out-Null
    & cl.exe /nologo /std:c++20 /EHsc /W4 "/I$SDK\include" "$PSScriptRoot\tests\nebula-qa.cpp" "$SDK\lib\WebKit2.lib" user32.lib ole32.lib
    if($LASTEXITCODE){throw 'Could not build nebula-qa'}
    & .\nebula-qa.exe $manifest.version
    if($LASTEXITCODE){throw "nebula-qa failed ($LASTEXITCODE)"}
} finally {
    Pop-Location
    if (Test-Path -LiteralPath $test) {
        Remove-Item -LiteralPath $test -Recurse -Force -ErrorAction SilentlyContinue
    }
}
