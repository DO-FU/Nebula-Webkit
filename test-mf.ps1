$ErrorActionPreference='Stop'
New-Item -ItemType Directory -Force "$PSScriptRoot\out" | Out-Null
Push-Location "$PSScriptRoot\out"
try {
    & cl.exe /nologo /std:c++20 /EHsc /W4 /Fe:mf-probe.exe "$PSScriptRoot\tests\mf-probe.cpp" ole32.lib oleaut32.lib mfplat.lib mfuuid.lib
    if($LASTEXITCODE){throw "C++ probe failed to compile"}
    & .\mf-probe.exe
    if($LASTEXITCODE){throw "Media Foundation probe failed ($LASTEXITCODE)"}
} finally {Pop-Location}
