#!/bin/sh

# Builds Hamlib macOS binary distribution.

# A script to build a set of macOS programs and a static library, each for
# both Apple silicon and Intel, from a Hamlib source tarball.  This script
# assumes that the Hamlib source tarball has been extracted to the directory
# specified in $BUILD_DIR.

# See README.build-macOS for complete details.

# running 'file' against the resulting programs should return the following or similar:
# file rigctld
# rigctld: Mach-O universal binary with 2 architectures: [x86_64:Mach-O 64-bit executable x86_64] [arm64]


# Set this to a desired directory
BUILD_DIR=~/builds

# Set this to the oldest macOS the binaries shall run on
MACOS_MIN=11.0

# Error return codes.  See /usr/include/sysexits.h
EX_USAGE=64
EX_NOINPUT=66
EX_SOFTWARE=70


# Pass name of Hamlib archive extracted in $BUILD_DIR
if test $# -ne 1
then
    echo
    echo "Usage: $(basename "$0") hamlib-version"
    echo "See README.build-macOS for more information."
    echo

    exit ${EX_USAGE}
fi

# Make sure the Hamlib archive is where we expect
if test -d "${BUILD_DIR}/$1"
then
    echo
    echo "Building macOS binaries in ${BUILD_DIR}/$1"
    echo

    cd "${BUILD_DIR}/$1" || exit ${EX_NOINPUT}
else
    echo
    echo "Build directory, ${BUILD_DIR}/$1 not found!"
    echo "Check path for $1 or correct the version number."
    echo

    exit ${EX_NOINPUT}
fi

RELEASE=$(/usr/bin/awk -F'[][]' '/^AC_INIT/ {print $4; exit}' ./configure.ac)
HL_FILENAME=hamlib-macos-${RELEASE}
INST_DIR=$(pwd)/macos-inst
PKG_DIR=$(pwd)/${HL_FILENAME}

# Keep Homebrew and MacPorts out, their libraries are missing on other Macs
# and are built for one architecture only.
PATH=/usr/bin:/bin:/usr/sbin:/sbin
PKG_CONFIG=/usr/bin/false
export PATH PKG_CONFIG

# Without an SDK the compiler and the linker also search /usr/local, where
# Homebrew lives on Intel.
SDKROOT=$(xcrun --sdk macosx --show-sdk-path) || exit ${EX_SOFTWARE}
export SDKROOT

# Both architectures are compiled in one pass.  Dependency tracking has to be
# off, as the compiler cannot write dependencies for two architectures at once.
./configure --prefix="${INST_DIR}" \
 --disable-dependency-tracking \
 --disable-shared \
 --enable-static \
 --without-cxx-binding \
 --without-libusb \
 --without-readline \
 --without-indi \
 --without-samplerate \
 CC="clang -arch arm64 -arch x86_64" \
 CFLAGS="-O2 -mmacosx-version-min=${MACOS_MIN}" || exit ${EX_SOFTWARE}

# Objects from an earlier run may be for another MACOS_MIN, and without
# dependency tracking make cannot tell.
make --no-print-directory clean || exit ${EX_SOFTWARE}
rm -rf "${INST_DIR}"

make -j 4 --no-print-directory install || exit ${EX_SOFTWARE}

# From here on any failure must stop the script before the archive is made.
set -e

rm -rf "${PKG_DIR}" "${HL_FILENAME}.tar.gz"
mkdir -p "${PKG_DIR}/bin" "${PKG_DIR}/lib" "${PKG_DIR}/include" "${PKG_DIR}/man"
cp -R "${INST_DIR}/include/hamlib" "${PKG_DIR}/include/"
cp "${INST_DIR}/lib/libhamlib.a" "${PKG_DIR}/lib/"
cp -R "${INST_DIR}/share/man/" "${PKG_DIR}/man/"

for f in AUTHORS ChangeLog COPYING COPYING.LIB LICENSE README.md README.betatester THANKS
do
    cp "${f}" "${PKG_DIR}/${f}.txt"
done

for f in "${INST_DIR}"/bin/*
do
    # Only programs can be stripped.
    if /usr/bin/file "${f}" | grep -q Mach-O
    then
        strip -o "${PKG_DIR}/bin/$(basename "${f}")" "${f}"
    else
        cp "${f}" "${PKG_DIR}/bin/"
    fi
done

for arch in arm64 x86_64
do
    if ! lipo "${PKG_DIR}/lib/libhamlib.a" -verify_arch ${arch}
    then
        echo "libhamlib.a is not built for ${arch}!"
        exit ${EX_SOFTWARE}
    fi
done

# Every program must hold both architectures and need nothing but macOS.
for f in "${PKG_DIR}"/bin/*
do
    /usr/bin/file "${f}" | grep -q Mach-O || continue

    for arch in arm64 x86_64
    do
        if ! lipo "${f}" -verify_arch ${arch}
        then
            echo "${f} is not built for ${arch}!"
            exit ${EX_SOFTWARE}
        fi
    done

    if otool -arch all -L "${f}" | grep '^	' | grep -qv '^	/usr/lib/'
    then
        echo "${f} needs a library that is not part of macOS!"
        otool -arch all -L "${f}"
        exit ${EX_SOFTWARE}
    fi
done

# Leave out the ._* files and extended attributes that macOS tar adds.
COPYFILE_DISABLE=1 tar --no-xattrs -czf "${HL_FILENAME}.tar.gz" "${HL_FILENAME}"
