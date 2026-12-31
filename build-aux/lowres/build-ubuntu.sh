#!/usr/bin/env bash
# Build and package OBS Studio (low-resource fork) on Ubuntu 26.04.
# Produces a side-by-side .deb (prefix /opt/obs-studio-lowres), a portable
# .tar.zst, and SHA256SUMS.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SOURCE_DIR="${SOURCE_DIR:-$(cd "${SCRIPT_DIR}/../.." && pwd)}"
BUILD_DIR="${BUILD_DIR:-${SOURCE_DIR}/build-lowres}"
OUT_DIR="${OUT_DIR:-${SOURCE_DIR}/dist-lowres}"
OBS_VERSION="${OBS_VERSION:-33.0.1-lowres.3}"
BUILD_TYPE="${BUILD_TYPE:-RelWithDebInfo}"
JOBS="${JOBS:-$(nproc)}"
PREFIX="/opt/obs-studio-lowres"
PKG_NAME="obs-studio-lowres"

if [[ ! "${OBS_VERSION}" =~ ^[0-9]+\.[0-9]+\.[0-9]+([-.+~][0-9A-Za-z.+~-]+)?$ ]]; then
  echo "ERROR: Invalid OBS_VERSION '${OBS_VERSION}'. Expected MAJOR.MINOR.PATCH[-suffix]." >&2
  exit 1
fi

if ! dpkg --validate-version "${OBS_VERSION}"; then
  echo "ERROR: OBS_VERSION '${OBS_VERSION}' is not a valid Debian package version." >&2
  exit 1
fi

case "${BUILD_TYPE}" in
  RelWithDebInfo|Release) ;;
  *)
    echo "ERROR: BUILD_TYPE must be RelWithDebInfo or Release (got '${BUILD_TYPE}')." >&2
    exit 1
    ;;
esac

ARCH="$(dpkg --print-architecture)"
STAGE_DIR="${BUILD_DIR}/stage"
WORK_PKG_DIR="${BUILD_DIR}/pkg"
DEB_ROOT="${WORK_PKG_DIR}/deb"
TAR_STAGE="${WORK_PKG_DIR}/tar"
SHLIBS_WORK="${WORK_PKG_DIR}/shlibs"

DEB_NAME="${PKG_NAME}_${OBS_VERSION}_ubuntu26.04_${ARCH}.deb"
TAR_ROOT_NAME="${PKG_NAME}-${OBS_VERSION}-ubuntu26.04-${ARCH}"
TAR_NAME="${PKG_NAME}_${OBS_VERSION}_ubuntu26.04_${ARCH}.tar.zst"

CCACHE_ARGS=()
if command -v ccache >/dev/null 2>&1; then
  CCACHE_ARGS=(
    -DCMAKE_C_COMPILER_LAUNCHER=ccache
    -DCMAKE_CXX_COMPILER_LAUNCHER=ccache
  )
fi

echo "==> Configuring ${PKG_NAME} ${OBS_VERSION} (${BUILD_TYPE}, ${ARCH})"
cmake -S "${SOURCE_DIR}" -B "${BUILD_DIR}" -G Ninja \
  -DCMAKE_BUILD_TYPE="${BUILD_TYPE}" \
  -DCMAKE_INSTALL_PREFIX="${PREFIX}" \
  -DOBS_VERSION_OVERRIDE="${OBS_VERSION}" \
  -DENABLE_RELOCATABLE=ON \
  -DENABLE_AJA=OFF \
  -DENABLE_BROWSER=OFF \
  -DENABLE_WEBRTC=OFF \
  -DENABLE_VLC=OFF \
  -DENABLE_NVENC=OFF \
  -DENABLE_SCRIPTING=OFF \
  -DENABLE_DECKLINK=OFF \
  -DENABLE_VST3=OFF \
  -DCMAKE_COMPILE_WARNING_AS_ERROR=OFF \
  ${CCACHE_ARGS[@]+"${CCACHE_ARGS[@]}"}

echo "==> Building with ${JOBS} jobs"
ninja -j "${JOBS}" -C "${BUILD_DIR}"

echo "==> Installing stripped files to staging directory"
rm -rf "${STAGE_DIR}" "${WORK_PKG_DIR}"
mkdir -p "${STAGE_DIR}" "${DEB_ROOT}" "${TAR_STAGE}" "${SHLIBS_WORK}/debian" "${OUT_DIR}"

DESTDIR="${STAGE_DIR}" cmake --install "${BUILD_DIR}" --strip

# Ensure every ELF binary and shared library is stripped cleanly.
while IFS= read -r -d '' elf; do
  desc="$(file -b "${elf}")"
  case "${desc}" in
    *ELF*executable*|*ELF*PIE\ executable*)
      strip --strip-all --remove-section=.comment --remove-section=.note "${elf}"
      ;;
    *ELF*shared\ object*)
      strip --strip-unneeded --remove-section=.comment --remove-section=.note "${elf}"
      ;;
  esac
done < <(find "${STAGE_DIR}${PREFIX}" -type f -print0)

echo "==> Stripped binary verification"
file "${STAGE_DIR}${PREFIX}/bin/obs" "${STAGE_DIR}${PREFIX}/lib/libobs.so.30"

# Ubuntu's FFmpeg uses the GnuTLS build of SRT. Linking the OpenSSL build as well
# loads two copies with the same symbols, which corrupts memory once SRT is used.
echo "==> Checking that only one SRT library is loaded"
OBS_FFMPEG="$(find "${STAGE_DIR}${PREFIX}/lib" -name obs-ffmpeg.so)"
SRT_LIBS="$(ldd "${OBS_FFMPEG}" | awk '/libsrt/ {print $1}' | sort -u)"
if [[ "$(wc -w <<< "${SRT_LIBS}")" -gt 1 ]]; then
  echo "ERROR: obs-ffmpeg loads several SRT libraries: ${SRT_LIBS//$'\n'/ }. Build with libsrt-gnutls-dev." >&2
  exit 1
fi

echo "==> Assembling .deb tree"
mkdir -p \
  "${DEB_ROOT}/DEBIAN" \
  "${DEB_ROOT}${PREFIX}" \
  "${DEB_ROOT}/usr/bin" \
  "${DEB_ROOT}/usr/share/applications" \
  "${DEB_ROOT}/usr/share/doc/${PKG_NAME}" \
  "${DEB_ROOT}/usr/share/icons/hicolor/128x128/apps" \
  "${DEB_ROOT}/usr/share/icons/hicolor/256x256/apps" \
  "${DEB_ROOT}/usr/share/icons/hicolor/512x512/apps" \
  "${DEB_ROOT}/usr/share/icons/hicolor/scalable/apps"

cp -a "${STAGE_DIR}${PREFIX}/." "${DEB_ROOT}${PREFIX}/"

# Remove upstream desktop/metainfo/icons under /opt to keep the prefix tidy;
# side-by-side desktop integration is installed under /usr/share with unique names.
rm -rf \
  "${DEB_ROOT}${PREFIX}/share/applications" \
  "${DEB_ROOT}${PREFIX}/share/metainfo" \
  "${DEB_ROOT}${PREFIX}/share/icons"

# Create empty third-party plugin directories under the private prefix.
mkdir -p \
  "${DEB_ROOT}${PREFIX}/lib/obs-plugins" \
  "${DEB_ROOT}${PREFIX}/lib/obs-modules/plugins"

cat > "${DEB_ROOT}/usr/bin/obs-lowres" <<'EOF'
#!/bin/sh
export LD_LIBRARY_PATH="/opt/obs-studio-lowres/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
exec /opt/obs-studio-lowres/bin/obs "$@"
EOF
chmod 0755 "${DEB_ROOT}/usr/bin/obs-lowres"

cat > "${DEB_ROOT}/usr/share/applications/obs-lowres.desktop" <<'EOF'
[Desktop Entry]
Version=1.0
Name=OBS Studio (Low-Resource)
GenericName=Streaming/Recording Software
Comment=OBS Studio low-resource build (installed alongside distro OBS)
Exec=obs-lowres
Icon=obs-lowres
Terminal=false
Type=Application
Categories=AudioVideo;Recorder;
StartupNotify=true
StartupWMClass=obs
EOF
chmod 0644 "${DEB_ROOT}/usr/share/applications/obs-lowres.desktop"

ICON_SRC="${SOURCE_DIR}/frontend/cmake/linux/icons"
install -m 0644 "${ICON_SRC}/obs-logo-128.png" "${DEB_ROOT}/usr/share/icons/hicolor/128x128/apps/obs-lowres.png"
install -m 0644 "${ICON_SRC}/obs-logo-256.png" "${DEB_ROOT}/usr/share/icons/hicolor/256x256/apps/obs-lowres.png"
install -m 0644 "${ICON_SRC}/obs-logo-512.png" "${DEB_ROOT}/usr/share/icons/hicolor/512x512/apps/obs-lowres.png"
install -m 0644 "${ICON_SRC}/obs-logo-scalable.svg" "${DEB_ROOT}/usr/share/icons/hicolor/scalable/apps/obs-lowres.svg"
install -m 0644 "${SOURCE_DIR}/COPYING" "${DEB_ROOT}/usr/share/doc/${PKG_NAME}/copyright"

echo "==> Computing runtime dependencies via dpkg-shlibdeps"
ELF_FILES=()
while IFS= read -r -d '' elf; do
  if file -b "${elf}" | grep -q 'ELF '; then
    ELF_FILES+=("${elf}")
  fi
done < <(find "${DEB_ROOT}${PREFIX}" -type f -print0)

if [[ "${#ELF_FILES[@]}" -eq 0 ]]; then
  echo "ERROR: No ELF files found under ${DEB_ROOT}${PREFIX}" >&2
  exit 1
fi

cat > "${SHLIBS_WORK}/debian/control" <<EOF
Source: ${PKG_NAME}

Package: ${PKG_NAME}
Architecture: ${ARCH}
EOF

# Register private OBS shared libraries shipped inside this package so
# dpkg-shlibdeps does not treat them as unresolved external libraries.
cat > "${SHLIBS_WORK}/debian/shlibs.local" <<EOF
libobs 30 ${PKG_NAME}
libobs-frontend-api 30 ${PKG_NAME}
libobs-opengl 30 ${PKG_NAME}
EOF

SHLIBS_OUT="$(
  cd "${SHLIBS_WORK}"
  dpkg-shlibdeps \
    -x"${PKG_NAME}" \
    -l"${DEB_ROOT}${PREFIX}/lib" \
    -O \
    "${ELF_FILES[@]}"
)"

SHLIBS_DEPENDS="$(printf '%s\n' "${SHLIBS_OUT}" | sed -n 's/^shlibs:Depends=//p')"
if [[ -z "${SHLIBS_DEPENDS}" ]]; then
  echo "ERROR: dpkg-shlibdeps produced empty shlibs:Depends" >&2
  printf '%s\n' "${SHLIBS_OUT}" >&2
  exit 1
fi

INSTALLED_SIZE="$(du -sk "${DEB_ROOT}" | awk '{print $1}')"

cat > "${DEB_ROOT}/DEBIAN/control" <<EOF
Package: ${PKG_NAME}
Version: ${OBS_VERSION}
Section: video
Priority: optional
Architecture: ${ARCH}
Installed-Size: ${INSTALLED_SIZE}
Maintainer: YashasVM <95484845+YashasVM@users.noreply.github.com>
Homepage: https://github.com/YashasVM/obs-studio
Depends: ${SHLIBS_DEPENDS}, qt6-svg-plugins, qt6-qpa-plugins
Recommends: qt6-wayland, qt6-image-formats-plugins
Description: OBS Studio (low-resource Linux fork)
 OBS Studio built from the YashasVM/obs-studio low-resource branch,
 installed under /opt/obs-studio-lowres alongside the distro obs-studio
 package without file conflicts. Launch with obs-lowres.
EOF

echo "==> Building ${DEB_NAME}"
rm -f "${OUT_DIR}/${DEB_NAME}" "${OUT_DIR}/${TAR_NAME}" "${OUT_DIR}/SHA256SUMS"
dpkg-deb --root-owner-group --build "${DEB_ROOT}" "${OUT_DIR}/${DEB_NAME}"

echo "==> Verifying .deb metadata and conflict-free paths"
dpkg-deb -I "${OUT_DIR}/${DEB_NAME}"
DEB_CONTENTS_FILE="${WORK_PKG_DIR}/deb-contents.txt"
dpkg-deb -c "${OUT_DIR}/${DEB_NAME}" > "${DEB_CONTENTS_FILE}"

for forbidden in './usr/bin/obs ' './usr/lib/' './usr/share/obs/' 'com.obsproject.Studio'; do
  if grep -Fq "${forbidden}" "${DEB_CONTENTS_FILE}"; then
    echo "ERROR: Found conflicting path matching '${forbidden}' in ${DEB_NAME}" >&2
    exit 1
  fi
done

for required in './usr/bin/obs-lowres' './usr/share/applications/obs-lowres.desktop' './opt/obs-studio-lowres/bin/obs'; do
  if ! grep -Fq "${required}" "${DEB_CONTENTS_FILE}"; then
    echo "ERROR: Missing expected path '${required}' in ${DEB_NAME}" >&2
    exit 1
  fi
done

DEB_DEPENDS="$(dpkg-deb -f "${OUT_DIR}/${DEB_NAME}" Depends)"
if [[ "${DEB_DEPENDS}" != *"qt6-svg-plugins"* ]]; then
  echo "ERROR: qt6-svg-plugins missing from Depends" >&2
  exit 1
fi

echo "==> Building ${TAR_NAME}"
mkdir -p "${TAR_STAGE}/${TAR_ROOT_NAME}"
cp -a "${DEB_ROOT}${PREFIX}/." "${TAR_STAGE}/${TAR_ROOT_NAME}/"

cat > "${TAR_STAGE}/${TAR_ROOT_NAME}/obs-lowres" <<'EOF'
#!/bin/sh
DIR="$(cd "$(dirname "$0")" && pwd)"
export LD_LIBRARY_PATH="${DIR}/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
exec "${DIR}/bin/obs" "$@"
EOF
chmod 0755 "${TAR_STAGE}/${TAR_ROOT_NAME}/obs-lowres"

tar -I 'zstd -9 -T0' -cf "${OUT_DIR}/${TAR_NAME}" -C "${TAR_STAGE}" "${TAR_ROOT_NAME}"

echo "==> Generating SHA256SUMS"
(
  cd "${OUT_DIR}"
  sha256sum "${DEB_NAME}" "${TAR_NAME}" > SHA256SUMS
  sha256sum -c SHA256SUMS
)

ls -lh "${OUT_DIR}/${DEB_NAME}" "${OUT_DIR}/${TAR_NAME}" "${OUT_DIR}/SHA256SUMS"
