# TinyENV nRF Sensor (Matter + Thread)

This repo customizes Nordic's Matter Temperature Sensor sample for the Seeed XIAO nRF52840.

## Current Functionality

- **SHT4x sensor on I2C0** (real temperature + humidity).
- **Battery voltage sense** using the XIAO nRF52840 VBAT circuit:
  - **Enable pin**: P0.14 (drive low to enable)
  - **ADC input**: P0.31 (AIN7)
  - **Divider**: 1 MΩ / 510 kΩ
- **Wake button (optional)**: add a `wake_btn` alias in the devicetree overlay to enable a GPIO wake event.
- **Sleep logging toggle**: set `kEnableSleepLogs = true` in `src/app_task.cpp` to log sleep/wake cycles.
- **Diagnostic mode** (`CONFIG_TINYENV_DIAGNOSTIC_MODE=y` in `prj.conf`):
  - Persists boot/watchdog/thread/sensor/ADC counters under `tinyenv/diag/*`.
  - Captures and stores `RESETREAS` at boot.
  - Enables watchdog reset recovery tracking.
  - Stores periodic health snapshots (uptime + Thread role).
  - Reboots if a commissioned node remains Thread-detached longer than the configured threshold.

## Branches

### `main` (MCUboot)

Builds MCUboot + signed application via sysbuild.

Outputs:
- `build/xiao_ble/mcuboot/zephyr/zephyr.uf2` (MCUboot)
- `build/xiao_ble/nrf-TinyENV/zephyr/zephyr.uf2` (signed app)
- `build/xiao_ble/merged.hex` (MCUboot + app)

Flashing:
- If MCUboot is already installed, you can copy the **signed app UF2** over USB.
- If MCUboot is **not** installed, you need SWD once to flash `build/xiao_ble/merged.hex`.

### `uf2` (UF2-only)

Builds a UF2 app without MCUboot/OTA for the stock UF2 bootloader.

Output:
- `build/xiao_ble_uf2_app/zephyr/zephyr.uf2`
- USB diagnostic UF2 output (`--diag-usb`): `build/xiao_ble_uf2_diag_usb/zephyr/zephyr.uf2`
- UART diagnostic UF2 output (`--diag-uart`): `build/xiao_ble_uf2_diag_uart/zephyr/zephyr.uf2`

Build commands (from repo root):

```sh
PATH=/opt/nordic/ncs/toolchains/322ac893fe/bin:$PATH \
ZEPHYR_TOOLCHAIN_VARIANT=zephyr \
ZEPHYR_SDK_INSTALL_DIR=/opt/nordic/ncs/toolchains/322ac893fe/opt/zephyr-sdk \
/opt/homebrew/bin/cmake -DWEST_PYTHON=/opt/nordic/ncs/toolchains/322ac893fe/opt/python@3.12/bin/python3.12 \
  -DZEPHYR_BASE=/opt/nordic/ncs/v3.2.1/zephyr \
  -B./build/xiao_ble_uf2_app -GNinja \
  -DBOARD=xiao_ble -S. \
  -DCONF_FILE=config/app/prj.conf \
  -DEXTRA_CONF_FILE=config/app/prj_uf2.conf

PATH=/opt/nordic/ncs/toolchains/322ac893fe/bin:$PATH \
/opt/homebrew/bin/cmake --build ./build/xiao_ble_uf2_app
```

Default low-power UF2 build:

```sh
./scripts/build_uf2.sh
```

Release package build:

```sh
./scripts/package_release.sh
```

Release package output for firmware `4.0.0`

- `build/releases/4.0.0/tinyenv_nrf_xiao_ble_4.0.0.uf2`: standard UF2 for the stock XIAO nRF52840 bootloader.
- `build/releases/4.0.0/tinyenv_nrf_xiao_ble_4.0.0_mmws_compatible.uf2`: UF2 with sharing enabled by default.
- `build/releases/4.0.0/tinyenv_nrf_xiao_ble_4.0.0.hex`: addressed image for SWD/debug-probe flashing.
- `build/releases/4.0.0/tinyenv_nrf_xiao_ble_4.0.0_app_0x27000.bin`: raw application binary for address `0x27000`.
- `build/releases/4.0.0/SHA256SUMS.txt`: checksums for release attachments.

See [firmware versioning](docs/versioning.md) and the [changelog](CHANGELOG.md).

USB-CDC diagnostic UF2 build:

```sh
./scripts/build_uf2.sh --diag-usb
```

UART diagnostic UF2 build:

```sh
./scripts/build_uf2.sh --diag-uart
```

Notes:
- `./scripts/build_uf2.sh` now defaults to the low-power profile by adding `config/app/prj_lowpower.conf`.
- `./scripts/build_uf2.sh --diag-usb` builds a diagnostic UF2 image with USB-CDC console/logging.
- `./scripts/build_uf2.sh --diag-uart` builds a diagnostic UF2 image with hardware UART console/logging:
  - overlays `boards/xiao_ble_uart_console.overlay`
  - disables USB device + CDC in `config/app/prj_diag_uart.conf`
  - routes Zephyr console/shell/log transport to `uart0` (TX=D6, RX=D7, 115200 baud)
- `./scripts/build_uf2.sh --diag` remains accepted as a compatibility alias for `--diag-usb`.
- Shell command `diag_dump` prints persisted diagnostic keys from `tinyenv/diag/*` when shell support is enabled.
- The build script uses `ccache` by default. Set `CCACHE_DISABLE=1` to bypass cache.

See [device serial numbers](docs/device-serials.md) for the TinyENV and WALL-Env formats.

## Matter temperature sharing

Both production UF2s use the same low-power configuration and device identity. Install the app UF2 with settings intact to preserve commissioning.

| Firmware | Build command | UF2 |
| --- | --- | --- |
| Standard, sharing off by default | `scripts/build_uf2.sh` | `build/xiao_ble_uf2_app/zephyr/zephyr.uf2` |
| Mini Matter Weather Station Compatible, sharing on by default | `scripts/build_uf2.sh --mmws-compatible` | `build/xiao_ble_uf2_mmws/zephyr/zephyr.uf2` |

The compatible image automatically grants CASE peers on each commissioned fabric read and subscription access to Temperature Measurement on endpoint 1. The grant covers only that endpoint and cluster. Other attributes such as the device name require separate access.

For a runtime override, install USB or UART diagnostic firmware with settings intact. Diagnostic firmware leaves the existing sharing grants in place. Run `temp_share` to list local fabric indices and sharing status, then run `temp_share on <fabric-index>` or `temp_share off <fabric-index>`. A successful command persists across reboots and either production image. The `off` command removes entries with the exact temperature-sharing scope on the selected fabric. Other ACL entries are preserved. Reinstall either production UF2 for low-power operation.

The standard image removes tracked, profile-created grants. Explicit serial choices and independently configured grants survive a profile switch. Earlier experimental compatible images recorded no ACL entry index, so their grants are preserved on upgrade. Use `temp_share off <fabric-index>` once on a diagnostic image if you want to clear an earlier grant.

Run `scripts/package_release.sh [label]` to build and package both production UF2s. Use `--no-build` when both profiles are already built for the firmware version in `VERSION`.

## Repository Layout

- `config/app/`: application config overlays (`prj*.conf`).
- `config/sysbuild/`: sysbuild config overlays.
- `config/pm/`: partition manager static files for xiao_ble builds.
- `boards/`: xiao_ble board overlays used by this project.
- `docs/`: project notes and handoff docs.
- `scripts/`: reproducible local build wrappers.

## TODO

- Research the Matter Low Power (0x0508) cluster before enabling it in ZAP.
- Consider adding atmospheric pressure sensing/cluster support.
