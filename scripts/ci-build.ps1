param([switch]$PrepareOnly)
$ErrorActionPreference = 'Stop'
$tools = if ($env:ROUTE_PILOT_TOOLS) { $env:ROUTE_PILOT_TOOLS } else { 'C:/route-pilot-tools' }
$sdkCommit = 'fcbf84c15a18924df29c01636d46450f935c220c'
$bindingsCommit = '78d5bb4eb0732dd636ae16d4dcf6e5ce84ec1221'

function Check-Exit([string]$step) {
    if ($LASTEXITCODE -ne 0) { throw "$step failed with exit code $LASTEXITCODE" }
}
function Native([scriptblock]$cmd, [string]$step) {
    $ErrorActionPreference = 'Continue'
    & $cmd
    Check-Exit $step
}
function Fetch([string]$url, [string]$path) {
    if (!(Test-Path $path)) {
        Write-Host "Downloading $([IO.Path]::GetFileName($path))"
        Invoke-WebRequest -Uri $url -OutFile $path -UseBasicParsing
    }
}
function Checkout-Pinned([string]$url, [string]$path, [string]$commit) {
    $ErrorActionPreference = 'Continue'
    if (!(Test-Path "$path/.git")) {
        New-Item -ItemType Directory -Force $path | Out-Null
        & git -C $path init
        Check-Exit 'git init'
        & git -C $path remote add origin $url
        Check-Exit 'git remote'
    }
    & git -C $path fetch --depth 1 origin $commit
    Check-Exit 'git fetch pinned SDK'
    & git -C $path checkout --detach $commit
    Check-Exit 'git checkout pinned SDK'
    & git -C $path submodule update --init --recursive --depth 1
    Check-Exit 'SDK submodules'
}

New-Item -ItemType Directory -Force $tools | Out-Null
$env:CPM_SOURCE_CACHE = "$tools/cpm"
$sdk = "$tools/geode-sdk-6.0.0"
$bindings = "$tools/bindings-78d5bb4"
if ($PrepareOnly) {
    Checkout-Pinned 'https://github.com/geode-sdk/geode.git' $sdk $sdkCommit
    Checkout-Pinned 'https://github.com/geode-sdk/bindings.git' $bindings $bindingsCommit
    $cliZip = "$tools/geode-cli-4.0.2-download/geode.zip"
    New-Item -ItemType Directory -Force (Split-Path $cliZip) | Out-Null
    Fetch 'https://github.com/geode-sdk/cli/releases/download/v4.0.2/geode-cli-v4.0.2-win.zip' $cliZip
    if (!(Test-Path "$tools/geode-cli-4.0.2/geode.exe")) {
        Expand-Archive $cliZip "$tools/geode-cli-4.0.2" -Force
    }
    $releaseZip = "$tools/geode-release-6.0.0-download/geode.zip"
    New-Item -ItemType Directory -Force (Split-Path $releaseZip) | Out-Null
    Fetch 'https://github.com/geode-sdk/geode/releases/download/v6.0.0/geode-v6.0.0-win.zip' $releaseZip
    $release = "$tools/geode-release-6.0.0"
    if (!(Test-Path $release)) { Expand-Archive $releaseZip $release }
    $importLibrary = Get-ChildItem $release -Recurse -Filter Geode.lib | Select-Object -First 1
    if (!$importLibrary) { throw 'The official release did not contain Geode.lib' }
    New-Item -ItemType Directory -Force "$sdk/bin/6.0.0" | Out-Null
    Copy-Item $importLibrary.FullName "$sdk/bin/6.0.0/Geode.lib" -Force

    $llvm = "$tools/llvm-21.1.8"
    if (!(Test-Path "$llvm/bin/clang-cl.exe")) {
        $installer = "$tools/llvm21-download/LLVM-21.1.8-win64.exe"
        New-Item -ItemType Directory -Force (Split-Path $installer) | Out-Null
        Fetch 'https://github.com/llvm/llvm-project/releases/download/llvmorg-21.1.8/LLVM-21.1.8-win64.exe' $installer
        $install = Start-Process -FilePath $installer -ArgumentList @('/S', "/D=$llvm") -Wait -PassThru
        if ($install.ExitCode -ne 0) { throw "LLVM installer failed: $($install.ExitCode)" }
    }
    $cmakeZip = "$tools/cmake-download/cmake.zip"
    New-Item -ItemType Directory -Force (Split-Path $cmakeZip) | Out-Null
    Fetch 'https://github.com/Kitware/CMake/releases/download/v3.31.6/cmake-3.31.6-windows-x86_64.zip' $cmakeZip
    if (!(Test-Path "$tools/cmake-3.31.6-windows-x86_64/bin/cmake.exe")) {
        Expand-Archive $cmakeZip $tools -Force
    }
    $ninjaZip = "$tools/ninja-download/ninja.zip"
    New-Item -ItemType Directory -Force (Split-Path $ninjaZip) | Out-Null
    Fetch 'https://github.com/ninja-build/ninja/releases/download/v1.12.1/ninja-win.zip' $ninjaZip
    if (!(Test-Path "$tools/ninja/ninja.exe")) { Expand-Archive $ninjaZip "$tools/ninja" }
    Write-Host 'Pinned SDK, bindings, Geode CLI 4.0.2 and LLVM 21.1.8 are ready.'
    exit 0
}

$env:GEODE_SDK = $sdk
$env:GEODE_BINDINGS_REPO_PATH = $bindings
$env:PATH = "$tools/llvm-21.1.8/bin;$tools/geode-cli-4.0.2;$tools/cmake-3.31.6-windows-x86_64/bin;$tools/ninja;$env:PATH"
$vswhere = "${env:ProgramFiles(x86)}/Microsoft Visual Studio/Installer/vswhere.exe"
if (!(Test-Path $vswhere)) { throw 'The Windows executor has no Visual Studio Build Tools.' }
$vs = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
$devshell = Join-Path $vs 'Common7/Tools/Launch-VsDevShell.ps1'
& $devshell -Arch amd64 -HostArch amd64 -SkipAutomaticLocation
$env:PATH = "$tools/llvm-21.1.8/bin;$tools/geode-cli-4.0.2;$tools/cmake-3.31.6-windows-x86_64/bin;$tools/ninja;$env:PATH"
Native { cmake --version } 'cmake version'
Native { clang-cl --version } 'clang-cl version'
Native { geode --version } 'geode version'

$repo = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
Native { cmake -S $repo -B "$repo/build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl -DGEODE_DISABLE_PRECOMPILED_HEADERS=ON -DBUILD_TESTING=ON -DSKIP_BUILDING_CODEGEN=OFF } 'CMake configure'
Native { cmake --build "$repo/build" --config Release --parallel 4 } 'Windows x64 compilation'
New-Item -ItemType Directory -Force "$repo/build/test-results" | Out-Null
Native { ctest --test-dir "$repo/build" --output-on-failure --output-junit "$repo/build/test-results/proxy.xml" } 'Proxy configuration tests'

New-Item -ItemType Directory -Force "$repo/artifacts" | Out-Null
Copy-Item "$repo/build/artem.geode_proxy.geode" "$repo/artifacts/" -Force
Copy-Item "$repo/README.md" "$repo/artifacts/README-ru.md" -Force
Native { python -I "$repo/scripts/verify-package.py" "$repo/artifacts/artem.geode_proxy.geode" } 'Geode package verification'
$hash = (Get-FileHash "$repo/artifacts/artem.geode_proxy.geode" -Algorithm SHA256).Hash.ToLowerInvariant()
[IO.File]::WriteAllText("$repo/artifacts/SHA256SUMS.txt", "$hash  artem.geode_proxy.geode`n")
Write-Host 'Geode Proxy package and test report are ready.'
