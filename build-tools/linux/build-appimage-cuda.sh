#!/usr/bin/env bash
# Builds a portable Linux x86_64 AppImage of Krita 6 (CUDA GPU canvas + native CSP brush engine)
# inside Fedora 41 with CUDA Toolkit mounted at /usr/local/cuda.
set -euo pipefail

REPO_ROOT="${REPO_ROOT:-/work/src}"
BUILD_DIR="${BUILD_DIR:-/work/build}"
APPDIR="${APPDIR:-/work/AppDir}"
OUT_DIR="${OUT_DIR:-/work/out}"
CUDA_ARCHS="${CUDA_ARCHS:-61;75;80;86;89;120}"
PKG_NAME="${PKG_NAME:-krita-cuda-x86_64}"

mkdir -p "$BUILD_DIR" "$APPDIR" "$OUT_DIR"

echo "=== 1. Installing Fedora 41 Qt6 / KF6 / Krita dependencies ==="
dnf -y install --setopt=install_weak_deps=False \
    gcc gcc-c++ cmake ninja-build git curl wget file patchelf pkgconf-pkg-config \
    desktop-file-utils gettext findutils which tar xz \
    qt6-qtbase-devel qt6-qtbase-private-devel qt6-qt5compat-devel \
    qt6-qtsvg-devel qt6-qttools-devel qt6-qtmultimedia-devel \
    qt6-qtdeclarative-devel qt6-qtwayland-devel \
    extra-cmake-modules \
    kf6-kconfig-devel kf6-kcoreaddons-devel kf6-kguiaddons-devel \
    kf6-ki18n-devel kf6-kitemmodels-devel kf6-kitemviews-devel \
    kf6-kwidgetsaddons-devel kf6-kwindowsystem-devel kf6-karchive-devel \
    kf6-kcompletion-devel kf6-kcolorscheme-devel kf6-kcrash-devel \
    kf6-kconfigwidgets-devel \
    boost-devel eigen3-devel lcms2-devel libpng-devel libjpeg-turbo-devel turbojpeg-devel \
    libtiff-devel libwebp-devel openexr-devel openjpeg2-devel fftw-devel \
    gsl-devel zlib-devel quazip-qt6-devel exiv2-devel xsimd-devel \
    fribidi-devel harfbuzz-devel freetype-devel fontconfig-devel \
    libunibreak-devel libheif-devel libjxl-devel giflib-devel \
    libmypaint-devel mesa-libGL-devel libXi-devel libxkbcommon-devel \
    python3 python3-devel python3-pyqt6 python3-pyqt6-devel python3-pyqt6-sip sip6

echo "=== 2. Installing header-only immer, zug, lager ==="
DEPS_TMP="/tmp/krita-hdr-deps"
mkdir -p "$DEPS_TMP"
for repo in \
    "https://github.com/arximboldi/immer.git" \
    "https://github.com/arximboldi/zug.git" \
    "https://github.com/arximboldi/lager.git"; do
    name="$(basename "$repo" .git)"
    if [ ! -d "$DEPS_TMP/$name" ]; then
        git clone --depth 1 "$repo" "$DEPS_TMP/$name"
    fi
    cmake -S "$DEPS_TMP/$name" -B "$DEPS_TMP/$name-build" -G Ninja \
        -DCMAKE_INSTALL_PREFIX=/usr \
        -D${name}_BUILD_TESTS=OFF -D${name}_BUILD_EXAMPLES=OFF \
        -D${name}_BUILD_DOCS=OFF -D${name}_BUILD_EXTRAS=OFF \
        -DBUILD_TESTING=OFF
    cmake --install "$DEPS_TMP/$name-build"
done
rm -rf "$DEPS_TMP"

echo "=== 3. Configuring Krita 6 + CUDA ($CUDA_ARCHS) ==="
export PATH="/usr/local/cuda/bin:$PATH"
export LD_LIBRARY_PATH="/usr/local/cuda/lib64:${LD_LIBRARY_PATH:-}"
# Wrap nvcc so --allow-unsupported-compiler is always passed (including during CMakeDetermineCUDACompiler with GCC 14)
cat > /usr/local/bin/nvcc-wrap <<'EOF'
#!/bin/sh
exec /usr/local/cuda/bin/nvcc --allow-unsupported-compiler "$@"
EOF
chmod +x /usr/local/bin/nvcc-wrap
/usr/local/bin/nvcc-wrap --version

cmake -S "$REPO_ROOT" -B "$BUILD_DIR" -G Ninja \
    -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DCMAKE_INSTALL_PREFIX=/usr \
    -DCMAKE_INSTALL_LIBDIR=lib \
    -DBUILD_WITH_QT6=ON \
    -DALLOW_UNSTABLE=QT6 \
    -DKRITA_ENABLE_CUDA_CANVAS=ON \
    -DCMAKE_CUDA_COMPILER=/usr/local/bin/nvcc-wrap \
    -DCMAKE_CUDA_ARCHITECTURES="$CUDA_ARCHS" \
    -DENABLE_PYTHON_2=OFF \
    -DBUILD_KRITA_QT_DESIGNER_PLUGINS=OFF \
    -DBUILD_TESTING=OFF

echo "=== 4. Building Krita ==="
cmake --build "$BUILD_DIR" --parallel

echo "=== 5. Installing into AppDir ==="
DESTDIR="$APPDIR" cmake --install "$BUILD_DIR"

# Verify pykrita (Python 3 + PyQt6 scripting plugin) actually built and installed
if [ ! -f "$APPDIR/usr/lib/kritaplugins/kritapykrita.so" ]; then
    echo "ERROR: kritapykrita.so was not built! Check CMake Python/SIP/PyQt6 detection." >&2
    exit 1
fi

# Bundle CUDA runtime library (libcudart.so.*) into AppDir/usr/lib
mkdir -p "$APPDIR/usr/lib"
cp -a /usr/local/cuda/lib64/libcudart.so* "$APPDIR/usr/lib/"

# Bundle Python 3 runtime (libpython, stdlib, lib-dynload, PyQt6 ONLY — exclude distro rpm/dnf/hawkey site-packages)
PYVER="$(python3 -c 'import sys; print(f"{sys.version_info.major}.{sys.version_info.minor}")')"
echo "=== Bundling Python ${PYVER} runtime + PyQt6 into AppDir ==="
cp -a /usr/lib64/libpython${PYVER}.so* "$APPDIR/usr/lib/"
mkdir -p "$APPDIR/usr/lib/python${PYVER}/site-packages"
for item in "/usr/lib64/python${PYVER}"/*; do
    base="$(basename "$item")"
    [ "$base" = "site-packages" ] && continue
    cp -a "$item" "$APPDIR/usr/lib/python${PYVER}/"
done
if [ -d "/usr/lib/python${PYVER}" ]; then
    for item in "/usr/lib/python${PYVER}"/*; do
        base="$(basename "$item")"
        [ "$base" = "site-packages" ] && continue
        [ ! -e "$APPDIR/usr/lib/python${PYVER}/$base" ] && cp -a "$item" "$APPDIR/usr/lib/python${PYVER}/"
    done
fi
for sp in "/usr/lib64/python${PYVER}/site-packages" "/usr/lib/python${PYVER}/site-packages"; do
    for mod in PyQt6 PyQt6_sip* PyQt6-*.dist-info sip*; do
        for item in "$sp"/$mod; do
            [ -e "$item" ] && cp -a "$item" "$APPDIR/usr/lib/python${PYVER}/site-packages/"
        done
    done
done
rm -rf "$APPDIR/usr/lib/python${PYVER}/test" "$APPDIR/usr/lib/python${PYVER}/idlelib" \
       "$APPDIR/usr/lib/python${PYVER}/tkinter" "$APPDIR/usr/lib/python${PYVER}/turtle"*
find "$APPDIR/usr/lib/python${PYVER}" -name '__pycache__' -type d -exec rm -rf {} + 2>/dev/null || true

# Copy org.krita.components QML module into usr/qml/ as well so qt.conf finds it natively
if [ -d "$APPDIR/usr/lib64/qt6/qml/org" ]; then
    mkdir -p "$APPDIR/usr/qml"
    cp -a "$APPDIR/usr/lib64/qt6/qml/org" "$APPDIR/usr/qml/"
fi

# Ensure desktop file & icon are at AppDir root as expected by linuxdeploy
DESKTOP_FILE="$(find "$APPDIR/usr/share/applications" -name '*krita*.desktop' | head -n 1)"
ICON_FILE="$(find "$APPDIR/usr/share/icons/hicolor" -name '*krita*.png' | grep -E '256x256|512x512|128x128' | head -n 1 || true)"
if [ -z "$ICON_FILE" ]; then
    ICON_FILE="$(find "$APPDIR/usr/share/icons" -name '*krita*.png' | head -n 1)"
fi
echo "Desktop file: $DESKTOP_FILE"
echo "Icon file   : $ICON_FILE"

echo "=== 6. Packaging portable AppImage via linuxdeploy + qt plugin ==="
TOOLS_DIR="/tmp/appimage-tools"
mkdir -p "$TOOLS_DIR"
curl -fSL -o "$TOOLS_DIR/linuxdeploy-x86_64.AppImage" \
    "https://github.com/linuxdeploy/linuxdeploy/releases/download/continuous/linuxdeploy-x86_64.AppImage"
curl -fSL -o "$TOOLS_DIR/linuxdeploy-plugin-qt-x86_64.AppImage" \
    "https://github.com/linuxdeploy/linuxdeploy-plugin-qt/releases/download/continuous/linuxdeploy-plugin-qt-x86_64.AppImage"
chmod +x "$TOOLS_DIR"/linuxdeploy*.AppImage

# Strip with Fedora 40's modern strip (supports .relr.dyn) and disable linuxdeploy's bundled ancient strip
find "$APPDIR/usr/lib" "$APPDIR/usr/bin" -type f \( -name '*.so*' -o -name 'krita*' \) -exec strip --strip-unneeded {} + 2>/dev/null || true

export APPIMAGE_EXTRACT_AND_RUN=1
export NO_STRIP=1
export QMAKE=/usr/bin/qmake6
export EXTRA_QT_PLUGINS="svg;sqldrivers;iconengines;wayland;platforms;xcbglintegrations;imageformats"
export LD_LIBRARY_PATH="$APPDIR/usr/lib:/usr/local/cuda/lib64:${LD_LIBRARY_PATH:-}"
export OUTPUT="$OUT_DIR/${PKG_NAME}.AppImage"

# Deploy Krita, Qt plugins, and all Krita plugin .so dependencies into AppDir
DEPLOY_ARGS=(
    --appdir "$APPDIR"
    --executable "$APPDIR/usr/bin/krita"
    --desktop-file "$DESKTOP_FILE"
    --icon-file "$ICON_FILE"
    --library "$APPDIR/usr/lib/libkritagpu.so"
    --deploy-deps-only "$APPDIR/usr/lib/kritaplugins"
    --plugin qt
)
if [ -d "$APPDIR/usr/lib/qml" ]; then
    DEPLOY_ARGS+=(--deploy-deps-only "$APPDIR/usr/lib/qml")
fi

cd "$OUT_DIR"
"$TOOLS_DIR/linuxdeploy-x86_64.AppImage" "${DEPLOY_ARGS[@]}"

# Guarantee relative RPATHs so dlopen() of plugins resolves libkritalibpaintop,
# libkritabasicflakes, libkritaqmlwidgets, etc. from $APPDIR/usr/lib
find "$APPDIR/usr/lib/kritaplugins" -maxdepth 1 -name '*.so' -type f \
    -exec patchelf --set-rpath '$ORIGIN/..' {} +
find "$APPDIR/usr/lib" -maxdepth 1 -name 'libkrita*.so*' -type f \
    -exec patchelf --set-rpath '$ORIGIN' {} +

# Verify no plugin has unresolved libkrita* dependencies inside AppDir
MISSING_KRITA_DEPS="$(
    LD_LIBRARY_PATH="$APPDIR/usr/lib" ldd "$APPDIR/usr/lib/kritaplugins"/*.so 2>/dev/null \
        | grep -E 'libkrita.*not found' || true
)"
if [ -n "$MISSING_KRITA_DEPS" ]; then
    echo "ERROR: unresolved Krita library dependencies in AppDir plugins:" >&2
    echo "$MISSING_KRITA_DEPS" >&2
    exit 1
fi

# Write a proper AppRun outside $APPDIR so linuxdeploy can copy it into $APPDIR/AppRun
CUSTOM_APPRUN="/tmp/krita-AppRun"
cat > "$CUSTOM_APPRUN" <<EOF
#!/usr/bin/env bash
HERE="\$(dirname "\$(readlink -f "\${0}")")"
export APPDIR="\$HERE"
export PATH="\$HERE/usr/bin:\$PATH"
export LD_LIBRARY_PATH="\$HERE/usr/lib:\$HERE/usr/lib64:\${LD_LIBRARY_PATH:-}"
export QT_PLUGIN_PATH="\$HERE/usr/plugins:\$HERE/usr/lib/kritaplugins:\$HERE/usr/lib64/qt6/plugins:\${QT_PLUGIN_PATH:-}"
export QML2_IMPORT_PATH="\$HERE/usr/qml:\$HERE/usr/lib64/qt6/qml:\$HERE/usr/lib/qml:\${QML2_IMPORT_PATH:-}"
export QML_IMPORT_PATH="\$HERE/usr/qml:\$HERE/usr/lib64/qt6/qml:\$HERE/usr/lib/qml:\${QML_IMPORT_PATH:-}"
export PYTHONHOME="\$HERE/usr"
export PYTHONPATH="\$HERE/usr/lib/krita-python-libs:\$HERE/usr/share/krita/pykrita:\$HERE/usr/lib/python${PYVER}:\$HERE/usr/lib/python${PYVER}/lib-dynload:\$HERE/usr/lib/python${PYVER}/site-packages:\${PYTHONPATH:-}"
export XDG_DATA_DIRS="\$HERE/usr/share:\${XDG_DATA_DIRS:-/usr/local/share:/usr/share}"
export XDG_CONFIG_DIRS="\$HERE/etc/xdg:\${XDG_CONFIG_DIRS:-/etc/xdg}"
exec "\$HERE/usr/bin/krita" "\$@"
EOF
chmod +x "$CUSTOM_APPRUN"

"$TOOLS_DIR/linuxdeploy-x86_64.AppImage" \
    --appdir "$APPDIR" \
    --custom-apprun "$CUSTOM_APPRUN" \
    --output appimage

ls -lh "$OUT_DIR"/*.AppImage
