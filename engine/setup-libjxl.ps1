# 拉取并构建 libjxl（静态、/MT），供 LibRaw 解析 DNG 1.7 的 JPEG XL 原始块。
#
# 为什么需要它：DNG 1.7 用 Compression = 52546（JPEG XL）压缩原始 tile。LibRaw
# 把这个分支交给 jxl_dng_load_raw_placeholder()，函数体只有一句 throw，真正的
# 解码在 Adobe DNG SDK 里。本项目不引入 DNG SDK，而是用 libjxl 解每个 tile 的
# codestream（实现见 engine/third_party/libraw_jxl/spk_libraw_jxl_load_raw.inc）。
#
# 产物：<DependencyDirectory>/libjxl-install/{include/jxl, lib/*.lib}
# 之后 CMake 通过 SPEKTRALAB_JXL_ROOT 找到它，缺了会直接 FATAL_ERROR。
#
# 用法（本机验证过的组合）：
#   .\setup-libjxl.ps1 -DependencyDirectory ..\build\deps `
#       -CMakeExecutable D:\dev\cmake\cmake-4.4.4-windows-x86_64\bin\cmake.exe `
#       -NinjaExecutable D:\dev\x3l-work\tools\ninja.exe `
#       -MsvcRoot D:\dev\vstools\VC\Tools\MSVC\14.44.35207 `
#       -SdkRoot 'C:\Program Files (x86)\Windows Kits\10'
[CmdletBinding()]
param(
    [string]$DependencyDirectory = (Join-Path $PSScriptRoot '..\..\deps'),
    [string]$CMakeExecutable,
    [string]$NinjaExecutable,
    [string]$MsvcRoot,
    [string]$SdkRoot,
    [string]$SdkVersion = '10.0.26100.0',
    [switch]$SkipBuild
)
$ErrorActionPreference = 'Stop'
$DependencyDirectory = [IO.Path]::GetFullPath($DependencyDirectory)
New-Item -ItemType Directory -Path $DependencyDirectory -Force | Out-Null

# 版本钉子。改这三处就换依赖，记得同时确认 spk_libraw_jxl_load_raw.inc 仍然对得上。
$libjxlVersion = '0.11.1'
$highwayCommit = '457c891775a7397bdb0376bb1031e6e027af1c48'
$brotliCommit = '36533a866ed1ca4b75cf049f4521e4ec5fe24727'
$skcmsCommit = '42030a771244ba67f86b1c1c76a6493f873c5f91'

$source = Join-Path $DependencyDirectory "libjxl-$libjxlVersion"
$build = Join-Path $DependencyDirectory 'libjxl-build'
$prefix = Join-Path $DependencyDirectory 'libjxl-install'

function Expand-Zip($Archive, $Destination, $Inner) {
    if (Test-Path -LiteralPath $Destination) { Remove-Item -LiteralPath $Destination -Recurse -Force }
    New-Item -ItemType Directory -Path $Destination -Force | Out-Null
    Expand-Archive -LiteralPath $Archive -DestinationPath $Destination -Force
    $top = Join-Path $Destination $Inner
    if (Test-Path -LiteralPath $top) {
        Get-ChildItem -LiteralPath $top -Force | Move-Item -Destination $Destination -Force
        Remove-Item -LiteralPath $top -Recurse -Force
    }
}

if (-not (Test-Path -LiteralPath (Join-Path $source 'CMakeLists.txt'))) {
    $dl = Join-Path $DependencyDirectory 'dl'
    New-Item -ItemType Directory -Path $dl -Force | Out-Null
    $zip = Join-Path $dl "libjxl-$libjxlVersion.zip"
    if (-not (Test-Path -LiteralPath $zip)) {
        Invoke-WebRequest -Uri "https://codeload.github.com/libjxl/libjxl/zip/refs/tags/v$libjxlVersion" -OutFile $zip
    }
    Expand-Zip -Archive $zip -Destination $source -Inner "libjxl-$libjxlVersion"

    # 只取构建必需的三个子模块；testdata / libpng / googletest 等一律不下。
    foreach ($dep in @(
            @{ name = 'highway'; url = "https://codeload.github.com/google/highway/zip/$highwayCommit" },
            @{ name = 'brotli'; url = "https://codeload.github.com/google/brotli/zip/$brotliCommit" })) {
        $z = Join-Path $dl ($dep.name + '.zip')
        if (-not (Test-Path -LiteralPath $z)) { Invoke-WebRequest -Uri $dep.url -OutFile $z }
        Expand-Zip -Archive $z -Destination (Join-Path $source "third_party\$($dep.name)") -Inner $dep.name
    }
    $skcmsDir = Join-Path $source 'third_party\skcms'
    if (-not (Test-Path -LiteralPath (Join-Path $skcmsDir 'skcms.h'))) {
        New-Item -ItemType Directory -Path $skcmsDir -Force | Out-Null
        $tgz = Join-Path $dl 'skcms.tar.gz'
        if (-not (Test-Path -LiteralPath $tgz)) {
            Invoke-WebRequest -Uri "https://skia.googlesource.com/skcms/+archive/$skcmsCommit.tar.gz" -OutFile $tgz
        }
        tar -xzf $tgz -C $skcmsDir
    }
}

if ($SkipBuild) { Write-Output "libjxl source: $source"; return }

if (-not $CMakeExecutable) { $CMakeExecutable = (Get-Command cmake.exe).Source }
if (-not $NinjaExecutable) { $NinjaExecutable = (Get-Command ninja.exe).Source }
if (-not $MsvcRoot -or -not $SdkRoot) {
    throw 'Pass -MsvcRoot (VC\Tools\MSVC\<ver>) and -SdkRoot (Windows Kits\10); vcvars is not usable in every sandbox.'
}

$env:PATH = "$MsvcRoot\bin\Hostx64\x64;$SdkRoot\bin\$SdkVersion\x64;" + $env:PATH
$env:INCLUDE = "$MsvcRoot\include;$SdkRoot\Include\$SdkVersion\ucrt;$SdkRoot\Include\$SdkVersion\shared;$SdkRoot\Include\$SdkVersion\um;$SdkRoot\Include\$SdkVersion\winrt"
$env:LIB = "$MsvcRoot\lib\x64;$SdkRoot\Lib\$SdkVersion\ucrt\x64;$SdkRoot\Lib\$SdkVersion\um\x64"

# 只做解码器：工具、benchmark、JNI、转码、查看器全部关掉，减小产物。
# /MT 必须和 host 一致，否则 LNK2038 RuntimeLibrary mismatch。
& $CMakeExecutable -S $source -B $build -G Ninja `
    "-DCMAKE_MAKE_PROGRAM=$NinjaExecutable" `
    "-DCMAKE_C_COMPILER=$MsvcRoot\bin\Hostx64\x64\cl.exe" `
    "-DCMAKE_CXX_COMPILER=$MsvcRoot\bin\Hostx64\x64\cl.exe" `
    "-DCMAKE_RC_COMPILER=$($SdkRoot -replace '\\','/')/bin/$SdkVersion/x64/rc.exe" `
    "-DCMAKE_MT=$($SdkRoot -replace '\\','/')/bin/$SdkVersion/x64/mt.exe" `
    -DCMAKE_BUILD_TYPE=Release `
    -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded `
    -DBUILD_SHARED_LIBS=OFF `
    -DBUILD_TESTING=OFF `
    -DJPEGXL_ENABLE_TOOLS=OFF -DJPEGXL_ENABLE_DEVTOOLS=OFF -DJPEGXL_ENABLE_BENCHMARK=OFF `
    -DJPEGXL_ENABLE_EXAMPLES=OFF -DJPEGXL_ENABLE_JNI=OFF -DJPEGXL_ENABLE_SJPEG=OFF `
    -DJPEGXL_ENABLE_OPENEXR=OFF -DJPEGXL_ENABLE_SKCMS=ON -DJPEGXL_ENABLE_TRANSCODE_JPEG=OFF `
    -DJPEGXL_ENABLE_PLUGINS=OFF -DJPEGXL_ENABLE_VIEWERS=OFF -DJPEGXL_BUNDLE_LIBPNG=OFF
if ($LASTEXITCODE -ne 0) { throw 'libjxl configure failed' }

& $CMakeExecutable --build $build --target jxl jxl_threads --parallel 8
if ($LASTEXITCODE -ne 0) { throw 'libjxl build failed' }

# 上游的 cmake --install 会去装 brotli.exe（我们没构建）而中止，所以自己铺
# 一个扁平 prefix：头文件 + 六个静态库 + 许可证。
$incDst = Join-Path $prefix 'include\jxl'
$libDst = Join-Path $prefix 'lib'
New-Item -ItemType Directory -Path $incDst -Force | Out-Null
New-Item -ItemType Directory -Path $libDst -Force | Out-Null
Copy-Item -Path (Join-Path $build 'lib\include\jxl\*.h') -Destination $incDst -Force
foreach ($pair in @(
        @('jxl.lib', 'lib\jxl.lib'), @('jxl_threads.lib', 'lib\jxl_threads.lib'),
        @('jxl_cms.lib', 'lib\jxl_cms.lib'), @('hwy.lib', 'third_party\highway\hwy.lib'),
        @('brotlidec.lib', 'third_party\brotli\brotlidec.lib'),
        @('brotlicommon.lib', 'third_party\brotli\brotlicommon.lib'))) {
    $srcLib = Join-Path $build $pair[1]
    if (-not (Test-Path -LiteralPath $srcLib)) { throw "missing $srcLib" }
    Copy-Item -LiteralPath $srcLib -Destination (Join-Path $libDst $pair[0]) -Force
}
foreach ($lic in @(
        @('LICENSE.libjxl', (Join-Path $source 'LICENSE')),
        @('LICENSE.highway', (Join-Path $source 'third_party\highway\LICENSE')),
        @('LICENSE.brotli', (Join-Path $source 'third_party\brotli\LICENSE')),
        @('LICENSE.skcms', (Join-Path $source 'third_party\skcms\LICENSE')))) {
    if (Test-Path -LiteralPath $lic[1]) { Copy-Item -LiteralPath $lic[1] -Destination (Join-Path $prefix $lic[0]) -Force }
}
Write-Output "libjxl $libjxlVersion -> $prefix"
