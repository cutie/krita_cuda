#!/usr/bin/env python

# SPDX-FileCopyrightText: 2021 L. E. Segovia <amy@amyspark.me>
# SPDX-License-Identifier: GPL-2.0-or-later

# This Python script is meant to prepare a Krita package folder to be zipped or
# to be a base for the installer.

import argparse
import glob
import itertools
import os
import re
import pathlib
import shutil
import subprocess
import sys
import warnings


# Subroutines

def choice(prompt="Is this ok?"):
    c = input(f"{prompt} [y/n] ")
    if c == "y":
        return True
    else:
        return False


def find_on_path(variable, executable):
    os.environ[variable] = shutil.which(executable)


def prompt_for_dir(prompt):
    user_input = input(f"{prompt} ")
    if not len(user_input):
        return None
    result = os.path.exists(user_input)
    if result is None:
        print("Input does not point to valid dir!")
        return prompt_for_dir(prompt)
    else:
        return os.path.realpath(user_input)


print("Krita Windows packaging script (MSVC version)")


# command-line args parsing
parser = argparse.ArgumentParser()

basic_options = parser.add_argument_group("Basic options")
basic_options.add_argument("--no-interactive", action='store_true',
                           help="Run without interactive prompts. When not specified, the script will prompt for some of the parameters.")
basic_options.add_argument(
    "--package-name", action='store', help="Specify the package name", required=True)

path_options = parser.add_argument_group("Path options")
path_options.add_argument("--src-dir", action='store',
                          help="Specify Krita source dir. If unspecified, this will be determined from the script location")
path_options.add_argument("--deps-install-dir", action='store',
                          help="Specify deps install dir")
path_options.add_argument("--krita-install-dir", action='store',
                          help="Specify Krita install dir")

special_options = parser.add_argument_group("Special options")
special_options.add_argument("--pre-zip-hook", action='store',
                             help="Specify a script to be called before packaging the zip archive, can be used to sign the binaries")
special_options.add_argument("--cuda-bin-dir", action='store',
                             help="Specify CUDA Toolkit bin dir containing cudart64_*.dll (auto-detected from CUDA_PATH/PATH if omitted)")
special_options.add_argument("--extra-bundle", action='append', default=[],
                             help="Extra .bundle file to pre-install into share/krita/bundles/ (can be repeated)")
special_options.add_argument("--skip-debug-package", action='store_true',
                             help="Skip creating the separate -dbg.zip PDB archive")

args = parser.parse_args()

# Check environment config

if os.environ.get("SEVENZIP_EXE") is None:
    find_on_path("SEVENZIP_EXE", "7z.exe")
if os.environ.get("SEVENZIP_EXE") is None:
    find_on_path("SEVENZIP_EXE", "7za.exe")
if os.environ.get("SEVENZIP_EXE") is None:
    os.environ["SEVENZIP_EXE"] = f"{os.environ['ProgramFiles']}\\7-Zip\\7-Z.exe"
    if not os.path.isfile(os.environ["SEVENZIP_EXE"]):
        os.environ["SEVENZIP_EXE"] = "{}\\7-Zip\\7-Z.exe".format(
            os.environ["ProgramFiles(x86)"])
    if not os.path.isfile(os.environ["SEVENZIP_EXE"]):
        warnings.warn("7-Zip not found!")
        exit(102)
print(f"7-Zip: {os.environ['SEVENZIP_EXE']}")

# Windows SDK is needed for windeployqt to get d3dcompiler_xx.dll
# If we don't define this variable, windeployqt will fetch the library
# from  %WINDIR%\system32, which is not supposed to be redistributable
if os.environ.get("WindowsSdkDir") is None and os.environ.get("ProgramFiles(x86)") is not None:
    os.environ["WindowsSdkDir"] = "{}\\Windows Kits\\10".format(
        os.environ["ProgramFiles(x86)"])

KRITA_SRC_DIR = None

if args.src_dir is not None:
    KRITA_SRC_DIR = args.src_dir

if KRITA_SRC_DIR is None:
    _temp = sys.argv[0]
    if os.path.dirname(_temp).endswith("\\packaging\\windows"):
        _base = pathlib.PurePath(_temp)
        if os.path.isfile(f"{_base.parents[2]}\\CMakeLists.txt"):
            if os.path.isfile(f"{_base.parents[2]}\\libs\\version\\kritaversion.h.cmake"):
                KRITA_SRC_DIR = os.path.realpath(_base.parents[2])
                print("Script is running inside Krita source dir")

if KRITA_SRC_DIR is None:
    if args.no_interactive:
        KRITA_SRC_DIR = prompt_for_dir("Provide path of Krita src dir")
    if KRITA_SRC_DIR is None:
        warnings.warn("ERROR: Krita src dir not found!")
        exit(102)
print(f"Krita src: {KRITA_SRC_DIR}")

DEPS_INSTALL_DIR = None

if args.deps_install_dir is not None:
    DEPS_INSTALL_DIR = args.deps_install_dir
if DEPS_INSTALL_DIR is None:
    DEPS_INSTALL_DIR = f"{os.getcwd()}\\i_deps"
    print(f"Using default deps install dir: {DEPS_INSTALL_DIR}")
    if not args.no_interactive:
        status = choice()
        if not status:
            DEPS_INSTALL_DIR = prompt_for_dir(
                "Provide path of deps install dir")
    if DEPS_INSTALL_DIR is None:
        warnings.warn("ERROR: Deps install dir not set!")
        exit(102)
print(f"Deps install dir: {DEPS_INSTALL_DIR}")

KRITA_INSTALL_DIR = None

if args.krita_install_dir is not None:
    KRITA_INSTALL_DIR = args.krita_install_dir
if KRITA_INSTALL_DIR is None:
    KRITA_INSTALL_DIR = f"{os.getcwd()}\\i"
    print(f"Using default Krita install dir: {KRITA_INSTALL_DIR}")
    if not args.no_interactive:
        status = choice()
        if not status:
            KRITA_INSTALL_DIR = prompt_for_dir(
                "Provide path of Krita install dir")
    if KRITA_INSTALL_DIR is None:
        warnings.warn("ERROR: Krita install dir not set!")
        exit(102)
print(f"Krita install dir: {KRITA_INSTALL_DIR}")

# Simple checking
if not os.path.isdir(DEPS_INSTALL_DIR):
    warnings.warn("ERROR: Cannot find the deps install folder!")
    exit(1)
if not os.path.isdir(KRITA_INSTALL_DIR):
    warnings.warn("ERROR: Cannot find the krita install folder!")
    exit(1)
# Amyspark: paths with spaces are automagically handled by Python!

pkg_name = args.package_name
print(f"Package name is {pkg_name}")

pkg_root = f"{os.getcwd()}\\{pkg_name}"
print(f"Packaging dir is {pkg_root}\n")
if os.path.isdir(pkg_root):
    warnings.warn(
        "ERROR: Packaging dir already exists! Please remove or rename it first.")
    exit(1)
if os.path.isfile(f"{pkg_root}.zip"):
    warnings.warn(
        "ERROR: Packaging zip already exists! Please remove or rename it first.")
    exit(1)
if os.path.isfile(f"{pkg_root}-dbg.zip"):
    warnings.warn(
        "ERROR: Packaging debug zip already exists! Please remove or rename it first.")
    exit(1)

if not args.no_interactive:
    status = choice()
    if not status:
        exit(255)
    print("")

# Initialize PATH
os.environ["PATH"] = f"{DEPS_INSTALL_DIR}\\bin;{os.environ['PATH']}"

print("\nThis is the packaging script for MSVC.\n")

print("\nCreating base directories...")

try:
    os.makedirs(f"{pkg_root}", exist_ok=True)
    os.makedirs(f"{pkg_root}\\bin", exist_ok=True)
    os.makedirs(f"{pkg_root}\\etc", exist_ok=True)
    os.makedirs(f"{pkg_root}\\lib", exist_ok=True)
    os.makedirs(f"{pkg_root}\\share", exist_ok=True)
except:
    warnings.warn("ERROR: Cannot create packaging dir tree!")
    exit(1)

print("\nCopying files...")
# Detect Qt6 vs Qt5 build
use_qt6 = os.path.isfile(f"{DEPS_INSTALL_DIR}\\bin\\Qt6Core.dll")
qt_prefix = "Qt6" if use_qt6 else "Qt5"
kf_dir = "kf6" if use_qt6 else "kf5"
print(f"INFO: Detected {qt_prefix} Windows MSVC build")

def safe_copy(src, dst):
    if os.path.isfile(src):
        shutil.copy(src, dst)

def safe_xcopy_dir(src, dst, check=False):
    if os.path.isdir(src):
        subprocess.run(["xcopy", "/S", "/Y", "/I", src, dst], check=check)

# krita.exe
shutil.copy(f"{KRITA_INSTALL_DIR}\\bin\\krita.exe", f"{pkg_root}\\bin\\")
safe_copy(f"{KRITA_INSTALL_DIR}\\bin\\krita.com", f"{pkg_root}\\bin\\")
safe_copy(f"{KRITA_INSTALL_DIR}\\bin\\krita.pdb", f"{pkg_root}\\bin\\")
# kritarunner.exe
safe_copy(f"{KRITA_INSTALL_DIR}\\bin\\kritarunner.exe", f"{pkg_root}\\bin\\")
safe_copy(f"{KRITA_INSTALL_DIR}\\bin\\kritarunner.pdb", f"{pkg_root}\\bin\\")
safe_copy(f"{KRITA_INSTALL_DIR}\\bin\\kritarunner_com.com", f"{pkg_root}\\bin\\")

if os.path.isfile(f"{KRITA_INSTALL_DIR}\\bin\\FreehandStrokeBenchmark.exe"):
    shutil.copy(f"{KRITA_INSTALL_DIR}\\bin\\FreehandStrokeBenchmark.exe", f"{pkg_root}\\bin\\")
    safe_xcopy_dir(f"{DEPS_INSTALL_DIR}\\bin\\data\\", f"{pkg_root}\\bin\\data\\")

# DLLs from bin/
print(f"INFO: Copying all DLLs except {qt_prefix}* from bin/")
files = glob.glob(f"{KRITA_INSTALL_DIR}\\bin\\*.dll")
pdbs = glob.glob(f"{KRITA_INSTALL_DIR}\\bin\\*.pdb")
for f in itertools.chain(files, pdbs):
    if not os.path.basename(f).startswith(qt_prefix):
        shutil.copy(f, f"{pkg_root}\\bin")
files = glob.glob(f"{DEPS_INSTALL_DIR}\\bin\\*.dll")
for f in files:
    pdb = f"{os.path.dirname(f)}\\{os.path.splitext(os.path.basename(f))[0]}.pdb"
    if not os.path.basename(f).startswith(qt_prefix):
        shutil.copy(f, f"{pkg_root}\\bin")
        if os.path.isfile(pdb):
            shutil.copy(pdb, f"{pkg_root}\\bin")

# Bundle CUDA runtime DLL (cudart64_*.dll) when kritagpu.dll is present
if os.path.isfile(f"{pkg_root}\\bin\\kritagpu.dll") or os.path.isfile(f"{KRITA_INSTALL_DIR}\\bin\\kritagpu.dll"):
    cuda_bin = args.cuda_bin_dir
    if not cuda_bin and os.environ.get("CUDA_PATH"):
        cand = os.path.join(os.environ["CUDA_PATH"], "bin")
        if os.path.isdir(cand):
            cuda_bin = cand
    if not cuda_bin:
        nvcc_exe = shutil.which("nvcc.exe")
        if nvcc_exe:
            cuda_bin = os.path.dirname(nvcc_exe)
    if cuda_bin and os.path.isdir(cuda_bin):
        cudarts = glob.glob(os.path.join(cuda_bin, "cudart64_*.dll"))
        for dll in cudarts:
            print(f"INFO: Bundling CUDA runtime {dll}")
            shutil.copy(dll, f"{pkg_root}\\bin\\")
        if not cudarts:
            warnings.warn(f"WARNING: kritagpu.dll present, but no cudart64_*.dll found in {cuda_bin}")
    else:
        warnings.warn("WARNING: kritagpu.dll present, but CUDA bin dir not found; cudart64_*.dll not bundled!")

# symsrv.yes for Dr. Mingw (optional on MSVC/Craft)
safe_copy(f"{DEPS_INSTALL_DIR}\\bin\\symsrv.yes", f"{pkg_root}\\bin")
# KF plugins may be placed at different locations depending on how Qt is built
safe_xcopy_dir(f"{DEPS_INSTALL_DIR}\\lib\\plugins\\imageformats\\", f"{pkg_root}\\bin\\imageformats\\")
safe_xcopy_dir(f"{DEPS_INSTALL_DIR}\\plugins\\imageformats\\", f"{pkg_root}\\bin\\imageformats\\")
safe_xcopy_dir(f"{DEPS_INSTALL_DIR}\\plugins\\{kf_dir}\\", f"{pkg_root}\\bin\\{kf_dir}\\")
safe_xcopy_dir(f"{DEPS_INSTALL_DIR}\\lib\\plugins\\{kf_dir}\\", f"{pkg_root}\\bin\\{kf_dir}\\")

# Copy the sql drivers explicitly (required for Krita resourcecache.sqlite & CSP .sut importer)
safe_xcopy_dir(f"{DEPS_INSTALL_DIR}\\plugins\\sqldrivers\\", f"{pkg_root}\\bin\\sqldrivers")
safe_xcopy_dir(f"{DEPS_INSTALL_DIR}\\lib\\plugins\\sqldrivers\\", f"{pkg_root}\\bin\\sqldrivers")

# Qt Translations
os.makedirs(f"{pkg_root}\\bin\\translations", exist_ok=True)
files = glob.glob(f"{DEPS_INSTALL_DIR}\\translations\\qt_*.qm")
for f in files:
    # Exclude qt_help_*.qm
    if not os.path.basename(f).startswith("qt_help"):
        shutil.copy(f, f"{pkg_root}\\bin\\translations")

# Krita plugins
subprocess.run(["xcopy", "/Y", "{}\\lib\\kritaplugins\\*.dll".format(
    KRITA_INSTALL_DIR), f"{pkg_root}\\lib\\kritaplugins\\"], check=True)
if glob.glob(f"{KRITA_INSTALL_DIR}\\lib\\kritaplugins\\*.pdb"):
    subprocess.run(["xcopy", "/Y", "{}\\lib\\kritaplugins\\*.pdb".format(
        KRITA_INSTALL_DIR), f"{pkg_root}\\lib\\kritaplugins\\"], check=True)
safe_xcopy_dir(f"{DEPS_INSTALL_DIR}\\lib\\krita-python-libs", f"{pkg_root}\\lib\\krita-python-libs")
safe_xcopy_dir(f"{KRITA_INSTALL_DIR}\\lib\\krita-python-libs", f"{pkg_root}\\lib\\krita-python-libs")
safe_xcopy_dir(f"{DEPS_INSTALL_DIR}\\lib\\site-packages", f"{pkg_root}\\lib\\site-packages")

# MLT plugins and their data (optional)
safe_xcopy_dir(f"{DEPS_INSTALL_DIR}\\lib\\mlt", f"{pkg_root}\\lib\\mlt")
safe_xcopy_dir(f"{DEPS_INSTALL_DIR}\\share\\mlt", f"{pkg_root}\\share\\mlt")

# Fontconfig (optional)
safe_xcopy_dir(f"{DEPS_INSTALL_DIR}\\etc\\fonts", f"{pkg_root}\\etc\\fonts")

# Share
safe_xcopy_dir(f"{KRITA_INSTALL_DIR}\\share\\color", f"{pkg_root}\\share\\color")
safe_xcopy_dir(f"{KRITA_INSTALL_DIR}\\share\\color-schemes", f"{pkg_root}\\share\\color-schemes")
safe_xcopy_dir(f"{KRITA_INSTALL_DIR}\\share\\icons", f"{pkg_root}\\share\\icons")
safe_xcopy_dir(f"{KRITA_INSTALL_DIR}\\share\\krita", f"{pkg_root}\\share\\krita")
safe_xcopy_dir(f"{KRITA_INSTALL_DIR}\\share\\kritaplugins", f"{pkg_root}\\share\\kritaplugins")
safe_xcopy_dir(f"{DEPS_INSTALL_DIR}\\share\\{kf_dir}", f"{pkg_root}\\share\\{kf_dir}")
safe_xcopy_dir(f"{DEPS_INSTALL_DIR}\\share\\mime", f"{pkg_root}\\share\\mime")

# Copy any extra custom bundles (e.g. ClipStudioPaint_Brushes.bundle)
if args.extra_bundle:
    os.makedirs(f"{pkg_root}\\share\\krita\\bundles", exist_ok=True)
    for bpath in args.extra_bundle:
        if os.path.isfile(bpath):
            print(f"INFO: Including extra bundle {bpath}")
            shutil.copy(bpath, f"{pkg_root}\\share\\krita\\bundles\\")
        else:
            warnings.warn(f"WARNING: Extra bundle not found: {bpath}")

# Copy locale to bin
safe_xcopy_dir(f"{KRITA_INSTALL_DIR}\\share\\locale", f"{pkg_root}\\bin\\locale")
safe_xcopy_dir(f"{DEPS_INSTALL_DIR}\\share\\locale", f"{pkg_root}\\bin\\locale")

# Copy shortcut link and qt.conf from source
safe_copy(f"{KRITA_SRC_DIR}\\packaging\\windows\\krita.lnk", pkg_root)
safe_copy(f"{KRITA_SRC_DIR}\\packaging\\windows\\krita-minimal.lnk", pkg_root)
safe_copy(f"{KRITA_SRC_DIR}\\packaging\\windows\\krita-animation.lnk", pkg_root)
safe_copy(f"{KRITA_SRC_DIR}\\packaging\\windows\\qt.conf", f"{pkg_root}\\bin\\")

QMLDIR_ARGS = []
if os.path.isdir(f"{DEPS_INSTALL_DIR}\\qml"):
    QMLDIR_ARGS.extend(["--qmldir", f"{DEPS_INSTALL_DIR}\\qml"])
if os.path.isdir(f"{KRITA_INSTALL_DIR}\\lib\\qml"):
    safe_xcopy_dir(f"{KRITA_INSTALL_DIR}\\lib\\qml", f"{pkg_root}\\bin\\")
    QMLDIR_ARGS.extend(["--qmldir", f"{KRITA_INSTALL_DIR}\\lib\\qml"])

# windeployqt (Qt6 or Qt5)
windeployqt = shutil.which("windeployqt6.exe") if use_qt6 else None
if not windeployqt:
    windeployqt = shutil.which("windeployqt.exe") or "windeployqt.exe"
deploy_targets = [f"{pkg_root}\\bin\\krita.exe"]
for extra_bin in ("krita.dll", "kritaui.dll", "kritagpu.dll", "kritaimage.dll"):
    cand = f"{pkg_root}\\bin\\{extra_bin}"
    if os.path.isfile(cand):
        deploy_targets.append(cand)
if use_qt6:
    # Qt6 windeployqt6 auto-detects linked modules from PE imports (old Qt5 --gui/--core flags are rejected)
    qt_modules = ["--release", "--no-system-d3d-compiler", "--dir", f"{pkg_root}\\bin"]
else:
    qt_modules = ["--release", "--gui", "--core", "--concurrent", "--network",
                  "--printsupport", "--svg", "--xml", "--sql", "--opengl"]
    if QMLDIR_ARGS:
        qt_modules.extend(["--qml", "--quick", "--quickwidgets"])
subprocess.run([windeployqt, *QMLDIR_ARGS, *qt_modules, *deploy_targets], check=True)
if use_qt6:
    # Ensure Qt6 DLLs used by dynamically-loaded Krita plugins are also present
    for qt_dll in ("Qt6Core5Compat.dll", "Qt6Sql.dll", "Qt6Svg.dll", "Qt6SvgWidgets.dll",
                   "Qt6OpenGL.dll", "Qt6OpenGLWidgets.dll", "Qt6PrintSupport.dll",
                   "Qt6Concurrent.dll", "Qt6Xml.dll", "Qt6Network.dll", "Qt6Multimedia.dll"):
        src = f"{DEPS_INSTALL_DIR}\\bin\\{qt_dll}"
        dst = f"{pkg_root}\\bin\\{qt_dll}"
        if os.path.isfile(src) and not os.path.isfile(dst):
            shutil.copy(src, dst)

# ffmpeg
if os.path.exists(f"{DEPS_INSTALL_DIR}\\bin\\ffmpeg.exe"):
    shutil.copy(f"{DEPS_INSTALL_DIR}\\bin\\ffmpeg.exe", f"{pkg_root}\\bin")
    safe_copy(f"{DEPS_INSTALL_DIR}\\bin\\ffprobe.exe", f"{pkg_root}\\bin")
    safe_copy(f"{DEPS_INSTALL_DIR}\\bin\\ffmpeg_LICENSE.txt", f"{pkg_root}\\bin")
    safe_copy(f"{DEPS_INSTALL_DIR}\\bin\\ffmpeg_README.txt", f"{pkg_root}\\bin")

# Copy embedded Python (optional)
if os.path.isdir(f"{DEPS_INSTALL_DIR}\\python"):
    safe_xcopy_dir(f"{DEPS_INSTALL_DIR}\\python", f"{pkg_root}\\python")
    if os.path.exists(f"{pkg_root}\\python\\python.exe"):
        os.remove(f"{pkg_root}\\python\\python.exe")
    if os.path.exists(f"{pkg_root}\\python\\pythonw.exe"):
        os.remove(f"{pkg_root}\\python\\pythonw.exe")

# Remove Python cache files
for d in os.walk(pkg_root):
    pycache = f"{d[0]}\\__pycache__"
    if os.path.isdir(pycache):
        print(f"Deleting Python cache {pycache}")
        shutil.rmtree(pycache)

if os.path.exists(f"{pkg_root}\\lib\\site-packages"):
    print(f"Deleting unnecessary Python packages")
    for f in glob.glob(f"{pkg_root}\\lib\\site-packages\\packaging*"):
        shutil.rmtree(f)
    for f in glob.glob(f"{pkg_root}\\lib\\site-packages\\pip*"):
        shutil.rmtree(f)
    for f in glob.glob(f"{pkg_root}\\lib\\site-packages\\ply*"):
        shutil.rmtree(f)
    for f in glob.glob(f"{pkg_root}\\lib\\site-packages\\pyparsing*"):
        shutil.rmtree(f)
    for f in glob.glob(f"{pkg_root}\\lib\\site-packages\\PyQt_builder*"):
        shutil.rmtree(f)
    for f in glob.glob(f"{pkg_root}\\lib\\site-packages\\setuptools.pth"):
        os.remove(f)
    for f in glob.glob(f"{pkg_root}\\lib\\site-packages\\setuptools*"):
        shutil.rmtree(f)
    for f in glob.glob(f"{pkg_root}\\lib\\site-packages\\sip*"):
        shutil.rmtree(f)
    for f in glob.glob(f"{pkg_root}\\lib\\site-packages\\toml*"):
        shutil.rmtree(f)
    for f in glob.glob(f"{pkg_root}\\lib\\site-packages\\easy-install.pth"):
        os.remove(f)

if args.pre_zip_hook:
    print("Running pre-zip hook...")
    subprocess.run(["cmd", "/c", args.pre_zip_hook,
                   f"{pkg_root}\\"], check=True)

print("\nPackaging stripped binaries...")
subprocess.run([os.environ["SEVENZIP_EXE"], "a", "-tzip",
               f"{pkg_name}.zip", f"{pkg_root}\\", "-xr!**\\*.pdb"], check=True)
print("--------\n")
skip_dbg = args.skip_debug_package or (os.environ.get("KRITA_SKIP_DEBUG_PACKAGE", "") in ("1", "true", "TRUE"))
if not skip_dbg and glob.glob(f"{pkg_root}\\**\\*.pdb", recursive=True):
    print("Packaging debug info...")
    # (note that the top-level package dir is not included)
    subprocess.run([os.environ["SEVENZIP_EXE"], "a", "-tzip",
                   f"{pkg_name}-dbg.zip", "-r", f"{pkg_root}\\**\\*.pdb"], check=True)
    print("--------\n")

print("\n")
print(f"Krita packaged as {pkg_name}.zip")
if os.path.isfile(f"{pkg_name}-dbg.zip"):
    print(f"Debug info packaged as {pkg_name}-dbg.zip")
print(f"Packaging dir is {pkg_root}")
print("NOTE: Do not create installer with packaging dir. Extract from")
print(f"      {pkg_name}.zip instead")
print("and do _not_ run krita inside the extracted directory because it will")
print("       create extra unnecessary files.\n")
print("Please remember to actually test the package before releasing it.\n")
