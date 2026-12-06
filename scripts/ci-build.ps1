param(
    [string]$Target = '',
    [switch]$PrepareOnly
)
$ErrorActionPreference = 'Stop'

# AppVeyor picks the target through the GEODE_TARGET matrix variable; on a
# workstation the target can be passed with -Target.
if (!$Target) { $Target = $env:GEODE_TARGET }
if ($Target -notin @('win', 'android64', 'android32')) {
    throw "Unknown target '$Target': expected win, android64 or android32"
}

# Everything downloaded here goes to one folder. AppVeyor's free plan has a 1 GB
# cache quota, so these downloads are NOT cached: the Android NDK alone is far
# larger than that.
$tools = if ($env:GEODE_TOOLS) { $env:GEODE_TOOLS } else { 'C:/geode-tools' }

# Artifacts are picked up from this directory, which is created right away so
# AppVeyor always finds it, even when the build fails early.
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$artifactDir = "$repo/artifacts"
New-Item -ItemType Directory -Force $artifactDir | Out-Null

$geodeVersion = '6.0.0'
$cliVersion   = '4.0.2'
$cmakeVersion = '3.31.6'
# Geode 6 needs Clang 19+, so the NDK must be r28 or newer (r27 ships Clang 18).
# r29 is what Geode's own CI uses.
$ndkVersion   = 'r29'
$ndkDirName   = "android-ndk-$ndkVersion"

# Python is only used to verify the produced package.
$python = (Get-Command python -ErrorAction SilentlyContinue).Source
if (!$python) { $python = (Get-Command py -ErrorAction SilentlyContinue).Source }
if (!$python) { throw 'Python was not found, but the package verification needs it' }

$targets = @{
    'win' = @{
        Abi          = $null
        ReleaseUrl   = "https://github.com/geode-sdk/geode/releases/download/v$geodeVersion/geode-v$geodeVersion-win.zip"
        LinkBinary   = 'Geode.lib'
    }
    'android64' = @{
        Abi          = 'arm64-v8a'
        ReleaseUrl   = "https://github.com/geode-sdk/geode/releases/download/v$geodeVersion/geode-v$geodeVersion-android64.zip"
        LinkBinary   = 'Geode.android64.so'
    }
    'android32' = @{
        Abi          = 'armeabi-v7a'
        ReleaseUrl   = "https://github.com/geode-sdk/geode/releases/download/v$geodeVersion/geode-v$geodeVersion-android32.zip"
        LinkBinary   = 'Geode.android32.so'
    }
}

$cfg = $targets[$Target]

function Check-Exit([string]$step) {
    if ($LASTEXITCODE -ne 0) { throw "$step failed with exit code $LASTEXITCODE" }
}

function Native([scriptblock]$cmd, [string]$step) {
    $ErrorActionPreference = 'Continue'
    & $cmd
    Check-Exit $step
}

function Fetch([string]$url, [string]$path) {
    if (Test-Path $path) { return }
    Write-Host "Downloading $([IO.Path]::GetFileName($path))"
    $tmp = "$path.part"
    Native { curl.exe -L --fail --silent --show-error --retry 3 --retry-delay 2 -o $tmp $url } "download $url"
    Move-Item $tmp $path -Force
}

function Expand-ZipTo([string]$zip, [string]$dir) {
    New-Item -ItemType Directory -Force $dir | Out-Null
    $tar = Get-Command tar.exe -ErrorAction SilentlyContinue
    if ($tar) {
        # bsdtar ships with Windows and handles .zip archives.
        $ErrorActionPreference = 'Continue'
        & $tar.Source -xf $zip -C $dir
        if ($LASTEXITCODE -eq 0) { return }
        Write-Host "tar could not extract $zip, falling back to .NET"
    }
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    [IO.Compression.ZipFile]::ExtractToDirectory($zip, $dir)
}

New-Item -ItemType Directory -Force $tools | Out-Null
New-Item -ItemType Directory -Force "$tools/downloads" | Out-Null
$env:CPM_SOURCE_CACHE = "$tools/cpm"
$sdk = "$tools/geode-sdk-$geodeVersion"
$bindings = "$tools/geode-bindings"
$cmakeBin = "$tools/cmake-$cmakeVersion-windows-x86_64/bin"
$cliDir = "$tools/geode-cli-$cliVersion"

# --- Things every target needs -------------------------------------------

$sdkZip = "$tools/downloads/geode-sdk.zip"
Fetch "https://github.com/geode-sdk/geode/archive/refs/tags/v$geodeVersion.zip" $sdkZip
if (!(Test-Path "$sdk/CMakeLists.txt")) {
    Expand-ZipTo $sdkZip "$tools/sdk-extract"
    Move-Item "$tools/sdk-extract/geode-$geodeVersion" $sdk -Force
    Remove-Item "$tools/sdk-extract" -Recurse -Force
}

# The bindings repository is cloned shallow at the commit Geode pins; a full
# clone would be slower and the SDK only reads the generated headers.
if (!(Test-Path "$bindings/bindings/2.2091")) {
    Native { git clone --depth 1 https://github.com/geode-sdk/bindings.git $bindings } 'bindings clone'
}

$cliZip = "$tools/downloads/geode-cli.zip"
Fetch "https://github.com/geode-sdk/cli/releases/download/v$cliVersion/geode-cli-v$cliVersion-win.zip" $cliZip
if (!(Test-Path "$cliDir/geode.exe")) { Expand-ZipTo $cliZip $cliDir }

# The release archives ship the platform import library that mods link against:
# Geode.lib on Windows, Geode.android*.so for the Android targets.
$releaseZip = "$tools/downloads/geode-$geodeVersion-$Target.zip"
Fetch $cfg.ReleaseUrl $releaseZip
$releaseDir = "$tools/geode-release-$geodeVersion-$Target"
if (!(Test-Path "$releaseDir/$($cfg.LinkBinary)")) { Expand-ZipTo $releaseZip $releaseDir }
if (!(Test-Path "$releaseDir/$($cfg.LinkBinary)")) {
    throw "$($cfg.ReleaseUrl) did not contain $($cfg.LinkBinary)"
}
New-Item -ItemType Directory -Force "$sdk/bin/$geodeVersion" | Out-Null
Copy-Item "$releaseDir/$($cfg.LinkBinary)" "$sdk/bin/$geodeVersion/$($cfg.LinkBinary)" -Force

# CMake 3.31 is used instead of whatever the image ships: CMake 4 removes
# compatibility with older cmake_minimum_required calls that some of Geode's
# dependencies still use.
$cmakeZip = "$tools/downloads/cmake.zip"
Fetch "https://github.com/Kitware/CMake/releases/download/v$cmakeVersion/cmake-$cmakeVersion-windows-x86_64.zip" $cmakeZip
if (!(Test-Path "$cmakeBin/cmake.exe")) { Expand-ZipTo $cmakeZip $tools }

$ndk = "$tools/$ndkDirName"
if ($Target -ne 'win' -and !(Test-Path "$ndk/build/cmake/android.toolchain.cmake")) {
    $ndkZip = "$tools/downloads/android-ndk-$ndkVersion.zip"
    Fetch "https://dl.google.com/android/repository/android-ndk-$ndkVersion-windows.zip" $ndkZip
    Write-Host 'Extracting the Android NDK'
    Expand-ZipTo $ndkZip $tools
    if (!(Test-Path "$ndk/build/cmake/android.toolchain.cmake")) {
        throw "The Android NDK was not extracted to $ndk"
    }
}

if ($PrepareOnly) {
    Write-Host "Geode $geodeVersion SDK, CLI $cliVersion and the $Target toolchain are ready."
    exit 0
}

# --- Environment ---------------------------------------------------------

$env:GEODE_SDK = $sdk
$env:GEODE_BINDINGS_REPO_PATH = $bindings
$toolPaths = @($cmakeBin, $cliDir)
$env:PATH = ($toolPaths -join ';') + ';' + $env:PATH

if ($Target -eq 'win') {
    $vswhere = "${env:ProgramFiles(x86)}/Microsoft Visual Studio/Installer/vswhere.exe"
    if (!(Test-Path $vswhere)) { throw 'The Windows image has no Visual Studio Build Tools.' }
    # A native tool writing to stderr must not abort the script; the exit code
    # and the output are checked explicitly instead.
    $ErrorActionPreference = 'Continue'
    $vs = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    $ErrorActionPreference = 'Stop'
    if (!$vs) { throw 'Visual Studio with the C++ workload was not found.' }
    $devShell = Join-Path $vs 'Common7/Tools/Launch-VsDevShell.ps1'
    Native { & $devShell -Arch amd64 -HostArch amd64 -SkipAutomaticLocation } 'Visual Studio dev shell'
    $env:PATH = ($toolPaths -join ';') + ';' + $env:PATH

    # clang-cl is preinstalled on the image (LLVM 21 in C:\Program Files\LLVM\bin).
    Native { clang-cl --version } 'clang-cl version'
}

Native { cmake --version } 'cmake version'
Native { geode --version } 'geode version'
Native { ninja --version } 'ninja version'

$build = "$repo/build-$Target"

# The generator and the make program are passed explicitly: on the image Ninja
# comes from Visual Studio and is only on PATH after the dev shell is entered,
# which the Android jobs do not use.
$ninja = (Get-Command ninja -ErrorAction SilentlyContinue).Source
if (!$ninja) { throw 'Ninja was not found on PATH' }

$cmakeArgs = @(
    '-S', $repo,
    '-B', $build,
    '-G', 'Ninja',
    "-DCMAKE_MAKE_PROGRAM=$ninja",
    '-DCMAKE_BUILD_TYPE=Release',
    '-DGEODE_DISABLE_PRECOMPILED_HEADERS=ON'
)

if ($Target -eq 'win') {
    $cmakeArgs += @(
        '-DCMAKE_C_COMPILER=clang-cl',
        '-DCMAKE_CXX_COMPILER=clang-cl',
        '-DBUILD_TESTING=ON'
    )
} else {
    $abi = $targets[$Target].Abi
    $cmakeArgs += @(
        "-DCMAKE_TOOLCHAIN_FILE=$ndk/build/cmake/android.toolchain.cmake",
        "-DANDROID_ABI=$abi",
        '-DANDROID_PLATFORM=android-23',
        '-DANDROID_STL=c++_shared',
        '-DCMAKE_CXX_SCAN_FOR_MODULES=OFF',
        '-DBUILD_TESTING=OFF'
    )
}

Native { & cmake @cmakeArgs } 'CMake configure'
Native { & cmake --build $build --config Release --parallel 2 } "$Target compilation"

$package = Get-ChildItem $build -Recurse -Filter 'artem.geode_proxy.geode' | Select-Object -First 1
if (!$package) { throw 'The mod package was not produced by the build' }

$artifact = "$artifactDir/artem.geode_proxy.geode"
Copy-Item $package.FullName $artifact -Force

Native { & $python -I "$repo/scripts/verify-package.py" $artifact --platform $Target } 'Geode package verification'

if ($Target -eq 'win') {
    New-Item -ItemType Directory -Force "$artifactDir/test-results" | Out-Null
    Native { ctest --test-dir $build --output-on-failure --output-junit "$artifactDir/test-results/proxy.xml" } 'Proxy configuration tests'
}

$hash = (Get-FileHash $artifact -Algorithm SHA256).Hash.ToLowerInvariant()
[IO.File]::WriteAllText("$artifactDir/SHA256SUMS.txt", "$hash  artem.geode_proxy.geode`n")
Write-Host "Geode Proxy package for $Target is ready."
