#!/bin/sh
# Build and install libvips with the threadpool race fix (libvips/libvips#5430, PR #5431) from
# Araham7/libvips, branch fix-threadpool-stop-race. With this libvips, vipspp can run several worker
# threads per image (Config::concurrency > 1) without a corrupt image aborting the process.
#
#   scripts/build-fixed-libvips.sh [PREFIX]        # default PREFIX=/usr/local
#
# Environment (all optional):
#   LIBVIPS_REPO       git URL      (default https://github.com/Araham7/libvips)
#   LIBVIPS_REF        commit       (default the pinned fix commit below)
#   LIBVIPS_BUILDTYPE  meson buildtype: release (default) or debug (asserts compiled in, for tests)
#   LIBVIPS_WORK       empty folder for the sources and builds (default a new temporary folder)
#   LIBHEIF            1 (default): first build libheif 1.23.7 into PREFIX too; 0: use the system one
#
# Why libheif: libvips 8.18.6+ treats its HEIC / AVIF loader as untrusted when libheif is older than
# 1.23.2 (Ubuntu 24.04 has 1.17.6), and vipspp blocks untrusted loaders, so HEIC / AVIF input would stop
# working. libheif is built with libde265 (HEIC decode) and libaom (AVIF encode + decode), no plugins.
#
# Needs: git, cmake, meson, ninja, a C/C++ compiler, and the -dev packages of the formats you want
# (Ubuntu 24.04 list in README.md, "Multi-threaded libvips"). Loaders that libvips calls untrusted
# (ImageMagick, MATLAB, OpenSlide, FITS, ...) are left out: vipspp blocks them anyway.
set -eu

PREFIX=${1:-/usr/local}
LIBHEIF=${LIBHEIF:-1}
LIBHEIF_REF=${LIBHEIF_REF:-12a259a5882dd99d45ec5fc77e296a3b620d1e2e}  # v1.23.7
REPO=${LIBVIPS_REPO:-https://github.com/Araham7/libvips}
# fix-threadpool-stop-race: libvips master e5f525e (8.19.1 dev) + "threadpool: set stop under allocate_lock"
REF=${LIBVIPS_REF:-08f17c369d64c2be172223eb8bd762c01926689c}
BUILDTYPE=${LIBVIPS_BUILDTYPE:-release}
WORK=${LIBVIPS_WORK:-$(mktemp -d)}
SRC="$WORK/libvips"

export PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"

if [ "$LIBHEIF" = 1 ]; then
    HEIF_SRC="$WORK/libheif"
    mkdir -p "$HEIF_SRC"
    (
        cd "$HEIF_SRC"
        [ -d .git ] || { git init -q && git remote add origin https://github.com/strukturag/libheif; }
        git fetch -q --depth 1 origin "$LIBHEIF_REF"
        git checkout -q FETCH_HEAD
        echo "libheif: $(git rev-parse --short HEAD)"
        rm -rf build
        cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$PREFIX" \
            -DCMAKE_INSTALL_LIBDIR=lib -DENABLE_PLUGIN_LOADING=OFF \
            -DWITH_LIBDE265=ON -DWITH_AOM_DECODER=ON -DWITH_AOM_ENCODER=ON \
            -DWITH_X265=OFF -DWITH_X264=OFF -DWITH_OpenH264_DECODER=OFF -DWITH_DAV1D=OFF \
            -DWITH_LIBSHARPYUV=OFF -DWITH_EXAMPLES=OFF -DWITH_GDK_PIXBUF=OFF \
            -DBUILD_TESTING=OFF -DBUILD_DOCUMENTATION=OFF
        cmake --build build
        cmake --install build
    )
fi

mkdir -p "$SRC"
cd "$SRC"
if [ ! -d .git ]; then
    git init -q
    git remote add origin "$REPO"
fi
git fetch -q --depth 1 origin "$REF"
git checkout -q FETCH_HEAD
echo "libvips: $REPO @ $(git rev-parse --short HEAD), buildtype $BUILDTYPE, prefix $PREFIX"

# fail early if the fix is not in this source
grep -q 'g_mutex_lock(&pool->allocate_lock);' libvips/iofuncs/threadpool.c &&
    sed -n '/^vips_threadpool_wait(/,/^}/p' libvips/iofuncs/threadpool.c | grep -q allocate_lock ||
    { echo "error: $REF does not have the threadpool fix (vips_threadpool_wait without allocate_lock)" >&2; exit 1; }

rm -rf build
meson setup build --prefix="$PREFIX" --libdir=lib --buildtype="$BUILDTYPE" \
    -Dcplusplus=true -Dexamples=false -Ddeprecated=false -Dintrospection=disabled \
    -Ddocs=false -Dcpp-docs=false -Dmodules=disabled \
    -Dmagick=disabled -Dmatio=disabled -Dopenslide=disabled -Dcfitsio=disabled \
    -Dopenexr=disabled -Dnifti=disabled -Dpdfium=disabled -Draw=disabled
meson compile -C build
grep -q "libheif *: 1.2[3-9]\|libheif *: 1.[3-9]\|libheif *: [2-9]" build/meson-logs/meson-log.txt 2>/dev/null ||
    echo "warning: libheif older than 1.23.2: libvips treats HEIC / AVIF input as untrusted (vipspp blocks it)" >&2
meson install -C build --quiet
# mark this libvips as fixed: vipspp's CMake reads it (pkg-config variable threadpool_fix) and then
# reports libvipsThreadpoolFixed() == true
for pc in "$PREFIX"/lib/pkgconfig/vips.pc "$PREFIX"/lib/pkgconfig/vips-cpp.pc; do
    grep -q '^threadpool_fix=' "$pc" || sed -i '1i threadpool_fix=1' "$pc"
done
if [ "$(id -u)" = 0 ] && command -v ldconfig >/dev/null; then ldconfig; fi
echo "libvips $(PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig" pkg-config --modversion vips) installed in $PREFIX"
