#requires -Version 5.1
param([string]$Build="$PSScriptRoot\out\Release",[string]$Source="$PSScriptRoot\upstream")
$ErrorActionPreference='Stop'
$pin=Get-Content "$PSScriptRoot\engine.json" -Raw | ConvertFrom-Json
if((git -C $Source rev-parse HEAD) -ne $pin.revision){throw 'Mismatched WebKit source'}
# The build may have started before a patch was applied. Recheck the Ninja
# dependency graph before fingerprinting a runtime with the patch manifest.
if (Test-Path "$Build/build.ninja") {
    & cmake --build $Build --parallel 2
    if ($LASTEXITCODE) { throw "Incremental WebKit validation failed ($LASTEXITCODE)" }
}
$bin=Join-Path $Build bin
$lib=Join-Path $Build lib/WebKit2.lib
foreach($file in @($lib,"$bin\WebKit2.dll","$bin\WebKitWebProcess.exe","$bin\WebKitNetworkProcess.exe","$bin\WebKit.resources")){
    if(!(Test-Path $file)){throw "Missing runtime component $file"}
}
$exports=& dumpbin.exe /nologo /exports "$bin\WebKit2.dll"
if($LASTEXITCODE){throw 'Cannot inspect WebKit DLL'}
foreach($symbol in 'NebulaEngineVersion','NebulaEnableBrowserHost','NebulaRunChild','WKViewCreate','WKPageLoadURL','WKUserScriptCreateWithSourceAndMatchPatterns','WKUserContentControllerAddScriptMessageHandlerInWorld','WKPageCallAsyncJavaScriptInWorld','WKPageConfigurationSetURLSchemeHandlerForURLScheme','WKContextRegisterURLSchemeAsCORSEnabled','WKURLSchemeTaskCopyRequestURL','WKURLSchemeTaskGetPage','WKURLSchemeTaskDidReceiveResponseWithHeaders','WKURLSchemeTaskDidReceiveData','WKURLSchemeTaskDidFinish'){
    if(!($exports -match "\s$symbol(\s|$)")){throw "Missing $symbol"}
}
$dest="$PSScriptRoot\sdk\NebulaWebKit-$($pin.version)-$($pin.revision.Substring(0,12))-$(Get-Date -Format yyyyMMdd-HHmmss)"
$headers="$dest\include\WebKit"
$target="$dest\Release\bin"
New-Item -ItemType Directory -Path $headers,$target,"$dest\lib" -Force | Out-Null
Copy-Item $lib "$dest\lib"
Copy-Item "$bin\*.dll","$bin\WebKit*Process.exe" $target
if (Test-Path "$bin/FFmpeg-LICENSE.txt") { Copy-Item "$bin/FFmpeg-LICENSE.txt" $target }
Copy-Item "$bin\WebKit.resources" $target -Recurse
Get-ChildItem "$Source\Source\WebKit" -Recurse -Filter '*.h' -File |
    Where-Object FullName -Match '\\API\\C\\(?:(?:win|curl)\\)?[^\\]+\.h$' |
    ForEach-Object {Copy-Item -LiteralPath $_.FullName -Destination $headers}
if(!(Test-Path "$headers\WKView.h")){throw 'Windows API headers missing'}
$manifest=[ordered]@{
    name=$pin.name
    version=$pin.version
    javascript="JavaScriptCore"
    streaming=[bool](Select-String -Quiet -LiteralPath "$Build/CMakeCache.txt" -Pattern '^ENABLE_MEDIA_SOURCE:BOOL=ON$')
    sources=@(Get-ChildItem "$PSScriptRoot/media" -File | Sort-Object Name | ForEach-Object {
        [ordered]@{file=$_.Name;sha256=(Get-FileHash $_.FullName).Hash}
    })
    upstream=$pin.revision
    patches=@(Get-ChildItem "$PSScriptRoot\patches\*.patch" | Sort-Object Name | ForEach-Object { (Get-FileHash $_.FullName).Hash })
    dll=(Get-FileHash "$target\WebKit2.dll").Hash
}
$manifest | ConvertTo-Json | Set-Content "$dest\engine.json"
& "$PSScriptRoot\test-sdk.ps1" -SDK $dest | Tee-Object -FilePath "$dest\verification.log" | Out-Host
$manifest.dll | Set-Content "$dest/verified.sha256"
$dest
