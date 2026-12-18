#requires -Version 5.1
[CmdletBinding()]
param(
    [ValidateRange(1,32)][int]$Jobs=2,
    [ValidateSet('Prepare','Dependencies','Configure','Build','SDK')][string]$Until='SDK',
    [string]$VSRoot,
    [string]$Python,
    [switch]$ReuseDependencies,
    [switch]$Streaming,
    [switch]$Resume,
    [string]$VcpkgRoot="$PSScriptRoot\tools-local\vcpkg"
)
$ErrorActionPreference='Stop'
function Invoke-Checked([string]$Program,[string[]]$Arguments) {
    & $Program @Arguments
    if ($LASTEXITCODE) { throw "$Program failed ($LASTEXITCODE)" }
}
$pin = Get-Content -Raw "$PSScriptRoot\engine.json" | ConvertFrom-Json
$source="$PSScriptRoot\upstream"
$out="$PSScriptRoot\out"
$build=if($Streaming){"$out\Streaming"}else{"$out\Release"}
New-Item -ItemType Directory -Path $out -Force | Out-Null
if (!(Test-Path "$source\.git")) {
    Invoke-Checked git @('init',$source)
    Invoke-Checked git @('-C',$source,'remote','add','origin',$pin.repository)
    Invoke-Checked git @('-C',$source,'config','core.longpaths','true')
    Invoke-Checked git @('-C',$source,'config','core.autocrlf','false')
    Invoke-Checked git @('-C',$source,'config','remote.origin.promisor','true')
    Invoke-Checked git @('-C',$source,'config','remote.origin.partialclonefilter','blob:none')
    Invoke-Checked git @('-C',$source,'sparse-checkout','set','Source','Tools/MiniBrowser','Tools/Scripts','Tools/TestWebKitAPI','Tools/WebKitTestRunner','WebKitLibraries')
}
git -C $source rev-parse --verify --quiet HEAD | Out-Null
if ($LASTEXITCODE) {
    Invoke-Checked git @('-C',$source,'fetch','--depth=1','--filter=blob:none','origin',$pin.revision)
    Invoke-Checked git @('-C',$source,'checkout','--detach',$pin.revision)
}
if ((git -C $source rev-parse HEAD) -ne $pin.revision) {throw 'Unexpected WebKit revision. Preserve existing work and use a clean checkout.'}
foreach($patch in Get-ChildItem "$PSScriptRoot\patches\*.patch" | Sort-Object Name){
    git -C $source apply --reverse --check $patch.FullName 2>$null
    if ($LASTEXITCODE) {Invoke-Checked git @('-C',$source,'apply',$patch.FullName)}
}
if ($Until -eq 'Prepare'){return}
if (!(Test-Path "$VcpkgRoot\.git")) {
    Invoke-Checked git @('init',$VcpkgRoot)
    Invoke-Checked git @('-C',$VcpkgRoot,'fetch','--depth=1','https://github.com/microsoft/vcpkg.git',$pin.vcpkg)
    Invoke-Checked git @('-C',$VcpkgRoot,'checkout','--detach',$pin.vcpkg)
}
if ((git -C $VcpkgRoot rev-parse HEAD) -ne $pin.vcpkg){throw 'Use the pinned vcpkg revision'}
if (!(Test-Path "$VcpkgRoot\vcpkg.exe")){Invoke-Checked "$VcpkgRoot\bootstrap-vcpkg.bat" @('-disableMetrics')}
$env:VCPKG_ROOT=$VcpkgRoot
$env:VCPKG_MAX_CONCURRENCY="$Jobs"
$env:VCPKG_DISABLE_METRICS='1'
$features=@($pin.features | ForEach-Object {"--x-feature=$_"})
if (!$ReuseDependencies) {
    Push-Location $source
    try {
        Invoke-Checked "$VcpkgRoot\vcpkg.exe" (@('install',"--triplet=$($pin.triplet)","--x-install-root=$out\vcpkg_installed","--x-buildtrees-root=$out\buildtrees","--x-packages-root=$out\packages") + $features)
    } finally {Pop-Location}
}
if ($Until -eq 'Dependencies'){return}
if (!$VSRoot) {
    $locator=Join-Path ([Environment]::GetFolderPath('ProgramFilesX86')) 'Microsoft Visual Studio\Installer\vswhere.exe'
    $VSRoot=& $locator -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
}
if (!$VSRoot){throw 'Pass -VSRoot pointing to Visual Studio with MSVC, Clang and Windows SDK'}
& "$VSRoot\Common7\Tools\Launch-VsDevShell.ps1" -Arch amd64 -HostArch amd64 -SkipAutomaticLocation
$tools="$PSScriptRoot\tools-local"
if ($Streaming) {
    $ffmpeg = "$tools/ffmpeg/ffmpeg-master-latest-win64-lgpl-shared"
    if (!(Test-Path "$ffmpeg/include/libavutil/avconfig.h")) {
        $archive = "$out/ffmpeg-lgpl.zip"
        if (!(Test-Path $archive)) {
            Invoke-WebRequest -Headers @{Accept='application/octet-stream'} -Uri 'https://api.github.com/repos/FFmpeg-Builds/FFmpeg-Builds/releases/assets/891102897' -OutFile $archive
        }
        if ((Get-FileHash $archive).Hash -ne '4dd8bd2dea38f64be3b7ece7ff8c162d9aadfe0334d60306da68d357199e2af6') { throw 'Unexpected FFmpeg archive' }
        Expand-Archive -LiteralPath $archive -DestinationPath "$tools/ffmpeg"
    }
    $env:LIB = "$ffmpeg/lib;$env:LIB"
    $env:INCLUDE = "$ffmpeg/include;$env:INCLUDE"
}
$env:LC_ALL='C'
$ruby=Get-Item "$tools\ruby\*\bin\ruby.exe" -ErrorAction SilentlyContinue | Select-Object -First 1
if($ruby){$env:PATH="$($ruby.DirectoryName);$env:PATH"}
$env:PATH="$tools\perl\perl\bin;$tools\gperf\bin;$VSRoot\VC\Tools\Llvm\x64\bin;$env:PATH"
if($Python){$env:PATH="$(Split-Path $Python);$env:PATH"}
foreach ($cmd in 'cmake','ninja','perl','python','ruby','gperf','clang-cl','lld-link') {
    (Get-Command $cmd -CommandType Application | Select-Object -First 1).Source
}
$arguments=@('-S',$source,'-B',$build,'-G','Ninja','-DPORT=Win','-DCMAKE_BUILD_TYPE=Release',
    '-DCMAKE_C_COMPILER=clang-cl','-DCMAKE_CXX_COMPILER=clang-cl',
    "-DCMAKE_TOOLCHAIN_FILE=$VcpkgRoot/scripts/buildsystems/vcpkg.cmake",
    "-DVCPKG_TARGET_TRIPLET=$($pin.triplet)","-DVCPKG_INSTALLED_DIR=$out/vcpkg_installed",
    '-DVCPKG_MANIFEST_INSTALL=OFF','-DENABLE_CONTENT_EXTENSIONS=ON',
    '-DENABLE_API_TESTS=OFF','-DENABLE_LAYOUT_TESTS=OFF','-DENABLE_MINIBROWSER=ON',
    '-DCMAKE_NINJA_FORCE_RESPONSE_FILE=ON','-DCMAKE_EXPORT_COMPILE_COMMANDS=ON')
foreach ($feature in @{lcms='LCMS'; 'jpeg-xl'='JPEGXL'; avif='AVIF'; woff2='WOFF2'}.GetEnumerator()) {
    $enabled = if ($feature.Key -in $pin.features) {'ON'} else {'OFF'}
    $arguments += "-DUSE_$($feature.Value)=$enabled"
}
if ($Streaming) { $arguments += @('-DENABLE_MEDIA_SOURCE=ON','-DENABLE_MEDIA_SOURCE_IN_WORKERS=OFF','-DENABLE_ENCRYPTED_MEDIA=ON') }
if ($Resume) {
    if (!(Test-Path "$build/build.ninja")) { throw 'Configure this build before resuming' }
    $mse = if ($Streaming) { 'ON' } else { 'OFF' }
    if (!(Select-String -Quiet -LiteralPath "$build/CMakeCache.txt" -Pattern "^ENABLE_MEDIA_SOURCE:BOOL=$mse$")) {
        throw 'Build tree has different media options'
    }
    if ('avif' -in $pin.features -and !(Select-String -Quiet -LiteralPath "$build/CMakeCache.txt" -Pattern '^USE_AVIF:BOOL=ON$')) {
        Invoke-Checked cmake $arguments
    }
} else {
    Invoke-Checked cmake $arguments
}
if ($Until -eq 'Configure'){return}
Invoke-Checked cmake @('--build',$build,'--parallel',"$Jobs")
if ('avif' -in $pin.features) {
    foreach ($dll in 'avif','aom','libyuv','jpeg62') {
        Copy-Item "$out/vcpkg_installed/$($pin.triplet)/bin/$dll.dll" "$build/bin" -Force
    }
}
if ($Streaming) {
    foreach ($dll in "avutil-61","avcodec-63","avformat-63","swresample-7","swscale-10") {
        Copy-Item "$ffmpeg/bin/$dll.dll" "$build/bin" -Force
    }
    Copy-Item "$ffmpeg/LICENSE.txt" "$build/bin/FFmpeg-LICENSE.txt" -Force
}
if ($Until -eq 'Build'){return}
& "$PSScriptRoot\export-sdk.ps1" -Build $build -Source $source
