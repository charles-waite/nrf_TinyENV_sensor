#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${ROOT_DIR}/build/xiao_ble_uf2_app"
ZEPHYR_DIR="${BUILD_DIR}/zephyr"
MMWS_ZEPHYR_DIR="${ROOT_DIR}/build/xiao_ble_uf2_mmws/zephyr"
BOARD="xiao_ble"
APP_OFFSET_DEFAULT="0x27000"
DO_BUILD=1
LABEL=""

usage() {
  cat >&2 <<'USAGE'
Usage: scripts/package_release.sh [label] [--no-build]

Builds both production profiles and packages release-ready artifacts:
  - Standard UF2 with temperature sharing off by default
  - Mini Matter Weather Station Compatible UF2 with sharing on by default
  - HEX and raw application BIN for the standard profile

The package label defaults to the firmware version in VERSION.

Examples:
  scripts/package_release.sh
  scripts/package_release.sh --no-build
USAGE
}

for arg in "$@"; do
  case "${arg}" in
    --no-build)
      DO_BUILD=0
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    --*)
      usage
      exit 2
      ;;
    *)
      if [[ -n "${LABEL}" || ! "${arg}" =~ ^[A-Za-z0-9][A-Za-z0-9._-]*$ ]]; then
        usage
        exit 2
      fi
      LABEL="${arg}"
      ;;
  esac
done

FIRMWARE_VERSION="$(awk '
  $1 == "VERSION_MAJOR" { major = $3 }
  $1 == "VERSION_MINOR" { minor = $3 }
  $1 == "PATCHLEVEL" { patch = $3 }
  END { print major "." minor "." patch }
' "${ROOT_DIR}/VERSION")"
[[ "${FIRMWARE_VERSION}" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || {
  echo "Invalid firmware version in ${ROOT_DIR}/VERSION." >&2
  exit 1
}

LABEL="${LABEL:-${FIRMWARE_VERSION}}"
OUT_DIR="${ROOT_DIR}/build/releases/${LABEL}"
BASENAME="tinyenv_nrf_xiao_ble_${LABEL}"

if [[ "${DO_BUILD}" == "1" ]]; then
  "${ROOT_DIR}/scripts/build_uf2.sh"
  "${ROOT_DIR}/scripts/build_uf2.sh" --mmws-compatible
fi

for artifact in zephyr.uf2 zephyr.hex zephyr.bin; do
  if [[ ! -f "${ZEPHYR_DIR}/${artifact}" ]]; then
    echo "Missing ${ZEPHYR_DIR}/${artifact}; run scripts/build_uf2.sh first." >&2
    exit 1
  fi
done

if [[ ! -f "${MMWS_ZEPHYR_DIR}/zephyr.uf2" ]]; then
  echo "Missing ${MMWS_ZEPHYR_DIR}/zephyr.uf2; run scripts/build_uf2.sh --mmws-compatible first." >&2
  exit 1
fi

if ! grep -qx '# CONFIG_TINYENV_MMWS_COMPATIBLE is not set' "${ZEPHYR_DIR}/.config" ||
   ! grep -qx 'CONFIG_TINYENV_MMWS_COMPATIBLE=y' "${MMWS_ZEPHYR_DIR}/.config"; then
  echo "Build configurations do not match the expected standard and compatible profiles." >&2
  exit 1
fi

for profile_dir in "${ZEPHYR_DIR}" "${MMWS_ZEPHYR_DIR}"; do
  if ! grep -Fxq "CONFIG_CHIP_DEVICE_SOFTWARE_VERSION_STRING=\"${FIRMWARE_VERSION}\"" "${profile_dir}/.config" ||
     ! LC_ALL=C strings "${profile_dir}/zephyr.bin" | grep -Fx "${FIRMWARE_VERSION}" > /dev/null ||
     [[ "${profile_dir}/zephyr.uf2" -ot "${profile_dir}/zephyr.bin" ]]; then
    echo "Firmware in ${profile_dir} is stale or does not match VERSION (${FIRMWARE_VERSION}). Rebuild both production profiles." >&2
    exit 1
  fi
done

APP_OFFSET="${APP_OFFSET_DEFAULT}"
if [[ -f "${BUILD_DIR}/zephyr/.config" ]]; then
  configured_offset="$(sed -n 's/^CONFIG_FLASH_LOAD_OFFSET=//p' "${BUILD_DIR}/zephyr/.config" | tail -n 1 | tr -d '"')"
  if [[ -n "${configured_offset}" ]]; then
    APP_OFFSET="${configured_offset}"
  fi
fi

COMMIT="$(git -C "${ROOT_DIR}" rev-parse HEAD)"
COMMIT_SHORT="$(git -C "${ROOT_DIR}" rev-parse --short HEAD)"
WORKTREE_DIRTY=false
if [[ -n "$(git -C "${ROOT_DIR}" status --porcelain)" ]]; then
  WORKTREE_DIRTY=true
fi
BUILD_UTC="$(date -u '+%Y-%m-%dT%H:%M:%SZ')"

rm -rf "${OUT_DIR}"
mkdir -p "${OUT_DIR}"

UF2_OUT="${OUT_DIR}/${BASENAME}.uf2"
MMWS_UF2_OUT="${OUT_DIR}/${BASENAME}_mmws_compatible.uf2"
HEX_OUT="${OUT_DIR}/${BASENAME}.hex"
BIN_OUT="${OUT_DIR}/${BASENAME}_app_${APP_OFFSET}.bin"
README_OUT="${OUT_DIR}/README_${LABEL}.txt"
MANIFEST_OUT="${OUT_DIR}/manifest_${LABEL}.json"

cp "${ZEPHYR_DIR}/zephyr.uf2" "${UF2_OUT}"
cp "${MMWS_ZEPHYR_DIR}/zephyr.uf2" "${MMWS_UF2_OUT}"
cp "${ZEPHYR_DIR}/zephyr.hex" "${HEX_OUT}"
cp "${ZEPHYR_DIR}/zephyr.bin" "${BIN_OUT}"

cat > "${README_OUT}" <<EOF_README
TinyENV nRF Sensor Release: ${LABEL}

Build metadata
- Firmware version: ${FIRMWARE_VERSION}
- Git commit: ${COMMIT} (${COMMIT_SHORT})
- Local working tree changes: ${WORKTREE_DIRTY}
- Board: ${BOARD}
- Profile: production low-power UF2
- Built UTC: ${BUILD_UTC}
- Application flash offset for raw BIN: ${APP_OFFSET}

Artifacts
- $(basename "${UF2_OUT}"): standard UF2, temperature sharing off by default.
- $(basename "${MMWS_UF2_OUT}"): compatible UF2, temperature sharing on by default.
- $(basename "${HEX_OUT}"): addressed Intel HEX image for SWD/debug-probe flashing.
- $(basename "${BIN_OUT}"): raw application binary; write this at ${APP_OFFSET} only.

UF2 flashing
1. Put the XIAO nRF52840 into bootloader mode.
2. Copy the UF2 for the desired profile to the mounted UF2 volume.
3. Leave settings intact to preserve commissioning and per-fabric temperature-sharing overrides.

For a runtime override, use the USB or UART diagnostic build and run
temp_share to list fabrics, then temp_share on <fabric-index> or
temp_share off <fabric-index>. Reinstall either production UF2 to return
to low-power operation with the override preserved.

On upgrade from an experimental compatible image, older grants are preserved
when the firmware cannot identify the original ACL entry. Use temp_share off
on a diagnostic image to clear such a grant.

SWD/debug-probe flashing
- Prefer the HEX artifact because it carries flash addresses:
  nrfjprog --family NRF52 --program $(basename "${HEX_OUT}") --sectorerase --verify --reset

Raw BIN flashing
- The BIN does not carry addresses. Configure your flashing tool to write it at ${APP_OFFSET}.
- If your tool cannot set an explicit load address, use the HEX artifact instead.
EOF_README

cat > "${MANIFEST_OUT}" <<EOF_MANIFEST
{
  "name": "TinyENV nRF Sensor",
  "version": "${FIRMWARE_VERSION}",
  "package_label": "${LABEL}",
  "git_commit": "${COMMIT}",
  "worktree_dirty": ${WORKTREE_DIRTY},
  "board": "${BOARD}",
  "profile": "production-low-power-uf2",
  "built_utc": "${BUILD_UTC}",
  "app_flash_offset": "${APP_OFFSET}",
  "artifacts": {
    "uf2": "$(basename "${UF2_OUT}")",
    "mmws_compatible_uf2": "$(basename "${MMWS_UF2_OUT}")",
    "hex": "$(basename "${HEX_OUT}")",
    "bin": "$(basename "${BIN_OUT}")"
  }
}
EOF_MANIFEST

(
  cd "${OUT_DIR}"
  shasum -a 256 "$(basename "${UF2_OUT}")" "$(basename "${MMWS_UF2_OUT}")" "$(basename "${HEX_OUT}")" "$(basename "${BIN_OUT}")" "$(basename "${README_OUT}")" "$(basename "${MANIFEST_OUT}")" > SHA256SUMS.txt
)

cat <<EOF_DONE
Release package created: ${OUT_DIR}
UF2: ${UF2_OUT}
Compatible UF2: ${MMWS_UF2_OUT}
HEX: ${HEX_OUT}
BIN: ${BIN_OUT}
README: ${README_OUT}
SHA256: ${OUT_DIR}/SHA256SUMS.txt
EOF_DONE
