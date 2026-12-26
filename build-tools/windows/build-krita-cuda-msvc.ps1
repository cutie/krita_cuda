<#
.SYNOPSIS
    Builds and packages Krita GPU Canvas (CUDA + Qt6 + MSVC 2022) as a portable Windows x64 binary.

.DESCRIPTION
    1. Imports the Visual Studio 2022 x64 MSVC toolchain environment via vswhere.exe.
    2. Verifies NVIDIA CUDA Toolkit (nvcc.exe) is available.
    3. Optionally bootstraps KDE Craft (MSVC 2022 x64) and installs Krita's Qt6/KF6 dependencies.
    4. Configures, builds, and installs Krita with CUDA GPU canvas enabled (kritagpu.dll + all custom plugins).
    5. Packages a standalone portable ZIP containing krita.exe, kritagpu.dll, cudart64_*.dll, Qt6/KF6 DLLs,
       and any optional custom brush bundles.

.EXAMPLE
    # First-time local Windows build (bootstraps KDE Craft MSVC deps in C:\CraftRoot):
    .\build-tools\windows\build-krita-cuda-msvc.ps1 -BootstrapCraft

.EXAMPLE
    # Subsequent fast incremental build reusing existing Craft deps:
    .\build-tools\windows\build-krita-cuda-msvc.ps1 -DepsDir C:\CraftRoot

.EXAMPLE
    # Include a custom brush bundle (e.g. exported Clip Studio brushes):
    .\build-tools\windows\build-krita-cuda-msvc.ps1 -DepsDir C:\CraftRoot -ExtraBundle C:\path\ClipStudioPaint_Brushes.bundle
#>

[CmdletBinding()]
param(
    [string]$BuildType = "RelWithDebInfo",
    [string]$CudaArchitectures = "61;75;80;86;89",
    [string]$CraftRoot = "C:\CraftRoot",
    [string]$DepsDir = "",
    [string]$BuildDir = "",
    [string]$InstallDir = "",
    [string]$PackageName = "krita-cuda-x64",
    [string[]]$ExtraBundle = @(),
    [switch]$BootstrapCraft,
    [switch]$RunTests,
    [switch]$SkipPackage,
    [switch]$DisablePython
)

$ErrorActionPreference = "Stop"

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
if (-not $BuildDir)   { $BuildDir   = Join-Path $RepoRoot "build-win-cuda" }
if (-not $InstallDir) { $InstallDir = Join-Path $RepoRoot "_install-win-cuda" }
if (-not $DepsDir)    { $DepsDir    = $CraftRoot }

Write-Host "=== Krita GPU Canvas — Windows MSVC + CUDA Builder ===" -ForegroundColor Cyan
Write-Host "RepoRoot          : $RepoRoot"
Write-Host "DepsDir           : $DepsDir"
Write-Host "BuildDir          : $BuildDir"
Write-Host "InstallDir        : $InstallDir"
Write-Host "BuildType         : $BuildType"
Write-Host "CudaArchitectures : $CudaArchitectures"

# ---------------------------------------------------------------------------
# 1. Import Visual Studio 2022 x64 MSVC Developer Environment
# ---------------------------------------------------------------------------
function Import-MsvcEnv {
    if (Get-Command "cl.exe" -ErrorAction SilentlyContinue) {
        Write-Host "MSVC cl.exe already on PATH: $((Get-Command cl.exe).Source)"
        return
    }
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (-not (Test-Path $vswhere)) {
        throw "Visual Studio Installer (vswhere.exe) not found. Install Visual Studio 2022 with C++ Desktop workload."
    }
    $vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (-not $vsPath) {
        throw "Visual Studio 2022 with C++ x64 build tools not found."
    }
    $vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"
    if (-not (Test-Path $vcvars)) {
        throw "vcvars64.bat not found at $vcvars"
    }
    Write-Host "Importing MSVC x64 environment from $vcvars ..."
    $envLines = cmd /c "`"$vcvars`" >nul && set"
    foreach ($line in $envLines) {
        if ($line -match "^([^=]+)=(.*)$") {
            [System.Environment]::SetEnvironmentVariable($matches[1], $matches[2], "Process")
        }
    }
}

Import-MsvcEnv

# ---------------------------------------------------------------------------
# 2. Verify CUDA Toolkit (nvcc.exe)
# ---------------------------------------------------------------------------
if (-not (Get-Command "nvcc.exe" -ErrorAction SilentlyContinue)) {
    if ($env:CUDA_PATH -and (Test-Path (Join-Path $env:CUDA_PATH "bin\nvcc.exe"))) {
        $env:PATH = "$(Join-Path $env:CUDA_PATH 'bin');$env:PATH"
    } else {
        $cudaCandidates = Get-ChildItem "C:\Program Files\NVIDIA GPU Computing Toolkit\CUDA\v*\bin\nvcc.exe" -ErrorAction SilentlyContinue | Sort-Object FullName -Descending
        if ($cudaCandidates) {
            $cudaBin = $cudaCandidates[0].DirectoryName
            $env:CUDA_PATH = Split-Path $cudaBin -Parent
            $env:PATH = "$cudaBin;$env:PATH"
        }
    }
}
$nvccCmd = Get-Command "nvcc.exe" -ErrorAction SilentlyContinue
if (-not $nvccCmd) {
    throw "NVIDIA CUDA Toolkit (nvcc.exe) not found. Install CUDA Toolkit 12.x for Windows or set CUDA_PATH."
}
$CudaBinDir = Split-Path $nvccCmd.Source -Parent
Write-Host "CUDA nvcc         : $($nvccCmd.Source)"
& nvcc.exe --version

# ---------------------------------------------------------------------------
# 3. Optional KDE Craft MSVC Qt6 dependency bootstrap
# ---------------------------------------------------------------------------
if ($BootstrapCraft) {
    Write-Host "`n=== Bootstrapping KDE Craft (MSVC 2022 x64, Qt6) in $CraftRoot ===" -ForegroundColor Cyan
    if (-not (Test-Path (Join-Path $CraftRoot "craft\bin\craft.py"))) {
        $setupScript = Join-Path $env:TEMP "setup_craft.py"
        Invoke-WebRequest -Uri "https://raw.githubusercontent.com/KDE/craft/master/setup/CraftBootstrap.py" -OutFile $setupScript
        # Pin Craft's Qt6 binary cache to 26.10 (the last cache with prebuilt msvc2022 x86_64 binaries;
        # 26.12 switched to msvc2026 only, which forces compiling gettext/Qt6 from source on windows-2022).
        $rawSetup = Get-Content $setupScript -Raw
        $rawSetup = $rawSetup.Replace(
            'boot.writeSettings()',
            'boot.setSettingsValue("Compile", "BuildType", "RelWithDebInfo")' + "`n    " +
            'boot.settings.insert(boot.settings.index("[Packager]") + 1, "CacheVersion = 26.10")' + "`n    " +
            'boot.writeSettings()'
        )
        Set-Content -Path $setupScript -Value $rawSetup -NoNewline
        & python $setupScript --prefix $CraftRoot --branch master --use-defaults
        if ($LASTEXITCODE -ne 0) { throw "Craft bootstrap failed." }
    }

    # Load Craft environment via CraftSetupHelper.py --setup instead of dot-sourcing craftenv.ps1:
    # craftenv.ps1 touches [Console]::CursorPosition, which throws "The handle is invalid" on headless CI runners.
    $craftPy = Join-Path $CraftRoot "craft\bin\craft.py"
    $setupHelper = Join-Path $CraftRoot "craft\bin\CraftSetupHelper.py"
    $craftPythonCandidates = @(
        (Join-Path $CraftRoot "etc\virtualenv\craft\Scripts\python.exe"),
        (Join-Path $CraftRoot "etc\virtualenv\3\Scripts\python.exe")
    )
    $craftPython = $craftPythonCandidates | Where-Object { Test-Path $_ } | Select-Object -First 1
    if (-not $craftPython) { $craftPython = "python" }
    # Strip MinGW from PATH before CraftSetupHelper runs so Craft strictly uses MSVC 2022
    $env:PATH = ($env:PATH -split ";" | Where-Object { $_ -and ($_ -notmatch "(?i)mingw") }) -join ";"
    if (Test-Path $setupHelper) {
        $craftEnvLines = & $craftPython $setupHelper --setup
        foreach ($line in $craftEnvLines) {
            if ($line -match "^([A-Za-z_][A-Za-z0-9_]*)=(.*)$") {
                [System.Environment]::SetEnvironmentVariable($matches[1], $matches[2], "Process")
            }
        }
    }
    if (-not $env:KDEROOT) { $env:KDEROOT = $CraftRoot }
    if (-not $env:CC)      { $env:CC = "cl" }
    if (-not $env:CXX)     { $env:CXX = "cl" }
    $env:PATH = "$CraftRoot\bin;$CraftRoot\dev-utils\bin;$env:PATH"

    # Pin craft-blueprints-kde to the commit matching the 26.10 msvc2022 binary cache
    # (Qt 6.12.0, KF 6.32.0, HarfBuzz 11.2.0) so all 41 packages download as prebuilt binaries.
    $bpDir = Join-Path $CraftRoot "etc\blueprints\locations\craft-blueprints-kde"
    $coreBpDir = Join-Path $CraftRoot "craft\blueprints"
    if (Test-Path (Join-Path $bpDir ".git")) {
        $bpCommit = "f53ab7d4a8f78d301648b152e3416a20b858299e"
        Write-Host "Pinning craft-blueprints-kde to $bpCommit (26.10 msvc2022 binary cache)..."
        & git -C $bpDir fetch --depth 1 origin $bpCommit 2>$null
        & git -C $bpDir checkout --force $bpCommit
        if ($LASTEXITCODE -ne 0) { Write-Warning "Could not pin craft-blueprints-kde to $bpCommit" }
        # Remove any blueprint in craft-blueprints-kde that was later moved into core craft/blueprints (e.g. libs/libzstd)
        if (Test-Path $coreBpDir) {
            Get-ChildItem -Path $coreBpDir -Recurse -Filter "*.py" | ForEach-Object {
                $relDir = Split-Path ($_.FullName.Substring($coreBpDir.Length + 1)) -Parent
                $dupDir = Join-Path $bpDir $relDir
                if ($relDir -and (Test-Path $dupDir)) {
                    Write-Host "Removing duplicate blueprint directory $relDir from craft-blueprints-kde..."
                    Remove-Item -Recurse -Force $dupDir
                }
            }
        }
    }

    # Install Krita's Qt6 / KF6 / imaging dependency stack (all verified in KDE Craft 26.10 msvc2022 binary cache)
    $craftPackages = @(
        "dev-utils/cmake-base",
        "dev-utils/7zip-base",
        "libs/qt6/qtbase",
        "libs/qt6/qt5compat",
        "libs/qt6/qtsvg",
        "libs/qt6/qttools",
        "libs/qt6/qtmultimedia",
        "libs/qt6/qtdeclarative",
        "kde/frameworks/extra-cmake-modules",
        "kde/frameworks/tier1/kconfig",
        "kde/frameworks/tier1/kcoreaddons",
        "kde/frameworks/tier1/kguiaddons",
        "kde/frameworks/tier1/ki18n",
        "kde/frameworks/tier1/kitemmodels",
        "kde/frameworks/tier1/kitemviews",
        "kde/frameworks/tier1/kwidgetsaddons",
        "kde/frameworks/tier1/kwindowsystem",
        "kde/frameworks/tier1/karchive",
        "kde/frameworks/tier2/kcompletion",
        "kde/frameworks/tier2/kcolorscheme",
        "kde/frameworks/tier2/kcrash",
        "kde/frameworks/tier3/kconfigwidgets",
        "libs/boost",
        "libs/eigen3",
        "libs/lcms2",
        "libs/libpng",
        "libs/libjpeg-turbo",
        "libs/tiff",
        "libs/webp",
        "libs/openexr",
        "libs/openjpeg",
        "libs/libfftw",
        "libs/gsl",
        "libs/zlib",
        "qt-libs/quazip",
        "libs/exiv2",
        "libs/fribidi",
        "libs/harfbuzz",
        "libs/freetype",
        "libs/libheif",
        "libs/libjxl",
        "libs/giflib"
    )
    Write-Host "Installing Craft MSVC dependencies via $craftPython $craftPy ..."
    & $craftPython $craftPy --ci-mode --options craft/craft-core.ignored=True --options craft/craft-blueprints-kde.ignored=True @craftPackages
    if ($LASTEXITCODE -ne 0) { throw "Craft dependency installation failed." }
    $DepsDir = $CraftRoot

    # Craft's libs/boost only ships a subset of Boost 1.86 headers (missing accumulators, geometry, etc.).
    # Overlay the full Boost 1.86.0 boost/ header tree into DepsDir/include/boost-1_86/boost so versions match 100%.
    $boostIncRoot = Join-Path $DepsDir "include\boost-1_86"
    if (-not (Test-Path (Join-Path $boostIncRoot "boost\accumulators\accumulators.hpp"))) {
        Write-Host "Installing full Boost 1.86.0 headers into $boostIncRoot ..."
        $boostZip = Join-Path $env:TEMP "boost_1_86_0.zip"
        $boostTmp = Join-Path $env:TEMP "boost_1_86_0_hdrs"
        if (-not (Test-Path $boostZip)) {
            & curl.exe -fSL --retry 5 -o $boostZip "https://archives.boost.io/release/1.86.0/source/boost_1_86_0.zip"
            if ($LASTEXITCODE -ne 0) { throw "Failed to download boost_1_86_0.zip" }
        }
        if (Test-Path $boostTmp) { Remove-Item -Recurse -Force $boostTmp }
        & 7z x $boostZip "boost_1_86_0/boost/*" "-o$boostTmp" -y | Out-Null
        if ($LASTEXITCODE -ne 0) { throw "Failed to extract Boost 1.86.0 headers" }
        New-Item -ItemType Directory -Force -Path $boostIncRoot | Out-Null
        Copy-Item -Path (Join-Path $boostTmp "boost_1_86_0\boost") -Destination $boostIncRoot -Recurse -Force
        Remove-Item -Recurse -Force $boostTmp
        Remove-Item -Force $boostZip
    }

    # Install Krita-specific libraries not packaged in KDE Craft blueprints via vcpkg
    $vcpkgExe = if ($env:VCPKG_INSTALLATION_ROOT) { Join-Path $env:VCPKG_INSTALLATION_ROOT "vcpkg.exe" } else { "C:\vcpkg\vcpkg.exe" }
    if (Test-Path $vcpkgExe) {
        $vcpkgRoot = Split-Path $vcpkgExe -Parent
        $vcpkgPrefix = Join-Path $vcpkgRoot "installed\x64-windows"
        Write-Host "Installing Krita extra MSVC deps (immer, zug, lager, libunibreak, fontconfig, xsimd) via vcpkg..."
        & $vcpkgExe install --triplet x64-windows immer zug lager libunibreak fontconfig xsimd
        if ($LASTEXITCODE -ne 0) { throw "vcpkg dependency installation failed." }
        # Copy runtime DLLs (fontconfig, unibreak, etc.) into DepsDir/bin so packaging picks them up
        Get-ChildItem (Join-Path $vcpkgPrefix "bin\*.dll") -ErrorAction SilentlyContinue | ForEach-Object {
            $dst = Join-Path "$DepsDir\bin" $_.Name
            if (-not (Test-Path $dst)) { Copy-Item $_.FullName $dst }
        }
    } else {
        Write-Warning "vcpkg.exe not found; assuming immer/zug/lager/libunibreak/fontconfig are already in $DepsDir."
    }
}

if (-not (Test-Path $DepsDir)) {
    throw "DepsDir '$DepsDir' does not exist. Re-run with -BootstrapCraft or pass -DepsDir <path-to-msvc-qt6-deps>."
}

# Prepend DepsDir/bin and dev-utils/bin to PATH for cmake, ninja, windeployqt6, etc.
$env:PATH = "$DepsDir\bin;$DepsDir\dev-utils\bin;$env:PATH"
$cmakePrefixPath = $DepsDir
$vcpkgPrefixCandidate = if ($env:VCPKG_INSTALLATION_ROOT) { Join-Path $env:VCPKG_INSTALLATION_ROOT "installed\x64-windows" } else { "C:\vcpkg\installed\x64-windows" }
if (Test-Path $vcpkgPrefixCandidate) {
    $cmakePrefixPath = "$DepsDir;$vcpkgPrefixCandidate"
}

# ---------------------------------------------------------------------------
# 4. Configure, Build, and Install Krita (MSVC + Ninja + CUDA)
# ---------------------------------------------------------------------------
Write-Host "`n=== Configuring Krita ===" -ForegroundColor Cyan
$cmakeArgs = @(
    "-S", $RepoRoot,
    "-B", $BuildDir,
    "-G", "Ninja",
    "-DCMAKE_BUILD_TYPE=$BuildType",
    "-DCMAKE_PREFIX_PATH=$cmakePrefixPath",
    "-DCMAKE_INSTALL_PREFIX=$InstallDir",
    "-DBUILD_WITH_QT6=ON",
    "-DALLOW_UNSTABLE=QT6",
    "-DKRITA_ENABLE_CUDA_CANVAS=ON",
    "-DCMAKE_CUDA_ARCHITECTURES=$CudaArchitectures",
    "-DCMAKE_CUDA_FLAGS=--allow-unsupported-compiler",
    "-DHIDE_SAFE_ASSERTS=OFF",
    "-DBUILD_TESTING=$(if ($RunTests) { 'ON' } else { 'OFF' })"
)
if ($DisablePython) {
    $cmakeArgs += "-DENABLE_PYTHON_2=OFF"
    $cmakeArgs += "-DBUILD_KRITA_QT_DESIGNER_PLUGINS=OFF"
}

& cmake @cmakeArgs
if ($LASTEXITCODE -ne 0) { throw "CMake configure failed." }

Write-Host "`n=== Building Krita (CUDA + all custom plugins) ===" -ForegroundColor Cyan
& cmake --build $BuildDir --parallel -- -k 0
if ($LASTEXITCODE -ne 0) { throw "Build failed." }

Write-Host "`n=== Installing Krita to $InstallDir ===" -ForegroundColor Cyan
& cmake --install $BuildDir
if ($LASTEXITCODE -ne 0) { throw "Install failed." }

if ($RunTests) {
    Write-Host "`n=== Running SUT Importer unit tests ===" -ForegroundColor Cyan
    $env:QT_QPA_PLATFORM = "offscreen"
    $sutTest = Join-Path $BuildDir "bin\TestSutImporter.exe"
    if (Test-Path $sutTest) {
        & $sutTest
        if ($LASTEXITCODE -ne 0) { throw "TestSutImporter failed." }
    }
}

# ---------------------------------------------------------------------------
# 5. Package portable Windows ZIP (with kritagpu.dll + cudart64_*.dll)
# ---------------------------------------------------------------------------
if (-not $SkipPackage) {
    Write-Host "`n=== Packaging Portable Windows Binary ===" -ForegroundColor Cyan
    $pkgScript = Join-Path $RepoRoot "packaging\windows\package-complete-msvc.py"
    $pkgArgs = @(
        "-u", $pkgScript,
        "--no-interactive",
        "--skip-debug-package",
        "--package-name", $PackageName,
        "--src-dir", $RepoRoot,
        "--deps-install-dir", $DepsDir,
        "--krita-install-dir", $InstallDir,
        "--cuda-bin-dir", $CudaBinDir
    )
    foreach ($b in $ExtraBundle) {
        $pkgArgs += @("--extra-bundle", $b)
    }

    # Remove stale package folder/zip from previous local runs
    $outFolder = Join-Path (Get-Location) $PackageName
    $outZip    = Join-Path (Get-Location) "$PackageName.zip"
    if (Test-Path $outFolder) { Remove-Item -Recurse -Force $outFolder }
    if (Test-Path $outZip)    { Remove-Item -Force $outZip }

    & python @pkgArgs
    if ($LASTEXITCODE -ne 0) { throw "Packaging failed." }

    Write-Host "`nSUCCESS! Portable Windows CUDA Krita package ready: $outZip" -ForegroundColor Green
}
