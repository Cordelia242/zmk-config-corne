#!/bin/bash
# Builds the Corne Bluetooth -> USB receiver: HID Remapper (jfedor2, MIT) for
# the nice!nano, plus the MSP1503 status screen from this repository.
#
# Needs west and the Zephyr SDK (GitHub Actions uses the Zephyr CI image).
# Output: receiver/artifacts/corne_receiver_nice_nano.uf2
#
# Environment:
#   NCS_DIR   where the nRF Connect SDK is (checked out there if missing)
#   SCREEN=n  build without the screen (plain HID Remapper + no patches besides hooks)

set -e -u -o pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
REPO_ROOT=$(cd "${HERE}/.." && pwd)
NCS_VERSION=v3.4.2
REMAPPER_COMMIT=ccc5e06ff14c9414b3eea2c32b799a0e25717dd3
NCS_DIR=${NCS_DIR:-${HERE}/sdk/ncs-${NCS_VERSION}}
WORK=${HERE}/work
ARTIFACTS=${HERE}/artifacts
SCREEN=${SCREEN:-y}

mkdir -p "${WORK}" "${ARTIFACTS}"

# nRF Connect SDK
if [ ! -d "${NCS_DIR}/.west" ]; then
    mkdir -p "${NCS_DIR}/manifest"
    cat > "${NCS_DIR}/manifest/west.yml" <<YML
manifest:
  remotes:
    - name: ncs
      url-base: https://github.com/nrfconnect
  projects:
    - name: nrf
      remote: ncs
      repo-path: sdk-nrf
      revision: ${NCS_VERSION}
      import: true
YML
    west init -l "${NCS_DIR}/manifest"
    (cd "${NCS_DIR}" && west update -o=--depth=1 -n)
fi

# HID Remapper at a pinned commit, with the screen hooks
if [ ! -d "${WORK}/hid-remapper/.git" ]; then
    git clone https://github.com/jfedor2/hid-remapper.git "${WORK}/hid-remapper"
fi
(
    cd "${WORK}/hid-remapper"
    git fetch -q origin "${REMAPPER_COMMIT}" || true
    git checkout -q -f "${REMAPPER_COMMIT}"
    git clean -q -fdx firmware-bluetooth/src
    git apply "${HERE}/hid-remapper-screen.patch"
)

APP=${WORK}/hid-remapper/firmware-bluetooth
EXTRA=()
if [ "${SCREEN}" = "y" ]; then
    EXTRA=(
        # Sysbuild only forwards Zephyr's own variables, prefixed with the
        # app's name (RECEIVER_SCREEN_DIR goes through the environment).
        -Dfirmware-bluetooth_EXTRA_CONF_FILE="${HERE}/screen/screen.conf"
        -Dfirmware-bluetooth_EXTRA_DTC_OVERLAY_FILE="${HERE}/screen/nice_nano_screen.overlay"
        # For the SSD1327 I2C binding in dts/bindings (the driver itself is
        # compiled by screen.cmake).
        -Dfirmware-bluetooth_DTS_ROOT="${REPO_ROOT}"
    )
fi

if [ "${SCREEN}" = "y" ]; then
    export RECEIVER_SCREEN_DIR="${HERE}/screen"
else
    unset RECEIVER_SCREEN_DIR
fi

cd "${APP}"
ZEPHYR_BASE="${NCS_DIR}/zephyr" west build -p -d "${WORK}/build" -b nice_nano . -- \
    -DBOARD_ROOT="${APP}" "${EXTRA[@]}"

cp "${WORK}/build/firmware-bluetooth/zephyr/remapper.uf2" "${ARTIFACTS}/corne_receiver_nice_nano.uf2"
ls -l "${ARTIFACTS}"
