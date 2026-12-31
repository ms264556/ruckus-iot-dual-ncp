# ruckus-iot-dual-ncp

Open firmware and AP software that run **Zigbee and Bluetooth LE at the same time** on the
built-in IoT radio of Ruckus access points, for use with Home Assistant (ZHA), zigbee2mqtt or any
other EZSP host, without the vendor IoT gateway package. The same radio can instead be the
**radio of a Thread border router** (an OpenThread RCP), alone or **with Bluetooth LE at the same time**.

| Component | What it is |
|---|---|
| `dual-ncp-gsdk4.4.0-efr32mg21.gbl`, `dual-ncp-gsdk4.4.0-efr32mg12.gbl` | Radio firmware, one per radio chip: Silicon Labs EmberZNet 7.4.0.0 Zigbee NCP (EZSP v13) and Bluetooth 7.0.0 NCP (BGAPI), multiplexed over one UART with CPC |
| `ot-rcp-gsdk4.4.0-efr32mg21.gbl`, `ot-rcp-gsdk4.4.0-efr32mg12.gbl` | Thread radio firmware instead: the OpenThread RCP of GSDK 4.4.0 (`SL-OPENTHREAD/2.4.0.0`), Spinel over HDLC-lite on the UART, for a border router such as otbr-agent |
| `ot-rcp-ble-gsdk4.4.0-efr32mg21.gbl`, `…-efr32mg12.gbl`, `…-efr32mg21spi.gbl` | Thread with Bluetooth: the same OpenThread RCP and a Bluetooth controller (HCI), multiplexed over one UART (or SPI) with CPC |
| `cpcd` | Silicon Labs' CPC daemon 4.9.1, the UART multiplexer, built for the AP |
| `iotd` | The AP daemon: supervises `cpcd`, serves Zigbee as EZSP-over-ASH on TCP 6638 and Bluetooth advertisements as JSON on TCP 6639, or streamed out to an address (`ble_connect`); with a Thread image, relays the radio to one border router on TCP 6640 instead, or runs the border router on the AP, with Bluetooth beside it on the `ot-rcp-ble` image |
| `ncpflash` | Flashes a GBL image onto the radio through its Gecko bootloader, reached with the radio's boot-select line or from its running firmware (EZSP, CPC or Spinel) |
| `ezsp_probe` | Diagnostic: queries the Zigbee NCP directly through `cpcd` |
| `spinel_probe` | Diagnostic: asks a radio running the Thread image for its version and EUI-64 |
| `otbr-agent`, `ot-ctl`, `mdnsd` | The Thread border router on the AP itself (OpenThread's otbr-agent from the GSDK, its CLI, and Apple's mDNS responder for the border agent and SRP advertising), run by `iotd` with `thread_border_router = yes` |
| `spidev-10.5.1.0.282.ko` | Kernel module for an R650 on ZoneDirector firmware 10.5.1.0.282, whose kernel has no driver for the radio's SPI bus |

Home Assistant connects to the AP the same way it connects to a network-attached serial
coordinator: `socket://<ap-address>:6638`.

## Hardware

Ruckus APs with a built-in IoT radio carry one of several Silicon Labs radios. There is a build
for each Zigbee-capable one:

| Radio | Image | Bootloader entry | Tested on |
|---|---|---|---|
| EFR32MG21 (Series 2), current models | `dual-ncp-gsdk4.4.0-efr32mg21.gbl` (generated for `brd4180b`, application at 0x4000) | the boot-select line `/proc/v54bsp/iot_rcv` with the reset line `iot_rst` (`ncpflash --enter pins`, the default) | R560 |
| EFR32MG12 (Series 1), R730 generation | `dual-ncp-gsdk4.4.0-efr32mg12.gbl` (generated for `brd4162a`, application at 0x0) | none in hardware: asked from the running firmware, `ncpflash --enter ezsp` from an EZSP Zigbee image, `cpcd --enter-bootloader` then `ncpflash --enter none` from this firmware, or `ncpflash --enter spinel` from the Thread image | R730 |

The Thread images (`ot-rcp-…`) are built for the same boards with the same changes and reach the
bootloader the same ways; from a running Thread image without boot-select lines, `ncpflash --enter
spinel` sends Spinel `RESET_BOOTLOADER`. The `ot-rcp-ble-…` images are CPC images like the dual NCP, so there it is
`cpcd --enter-bootloader`, then `ncpflash --enter none`. A Series 1 bootloader may start the application with the
watchdog running; the Zigbee stack feeds it and the Thread images switch it off.

The EFR32BG21 is Bluetooth-only silicon and cannot run Zigbee.

| Item | Notes |
|---|---|
| Bootloader | The radio's factory Gecko bootloader (UART XMODEM). It is not modified |
| UART | `/dev/ttyMSM1` on the models tested so far. Set `uart_device_file` in `cpcd.conf` and pass the device to `ncpflash` if your model differs |
| Reset and boot lines | `/proc/v54bsp/iot_rst` and, on EFR32MG21 models, `/proc/v54bsp/iot_rcv`, from the Ruckus board support package |
| AP firmware | Needs a root shell on the AP. Files live in `/writable/data`, which persists across reboots |

**On an EFR32MG12 radio the first flash is one-way.** Its factory firmware cannot be restored,
and with no hardware bootloader entry an image whose UART link does not come up can only be
recovered with a debug probe. The release image has been run on the R730; the vendor's own
EFR32MG12 Zigbee image is a usable fallback. A lab build that parks the radio in its bootloader
when no host connects within N minutes: `NCP_DEADMAN_MINUTES=N scripts/build-firmware.sh mg12`.

## Getting the binaries

Every release is built by GitHub Actions from this repository's pinned sources and tools. Each
file has a SHA-256 in `SHA256SUMS` and a signed build-provenance attestation:

```bash
gh attestation verify dual-ncp-gsdk4.4.0-efr32mg21.gbl --repo ms264556/ruckus-iot-dual-ncp
sha256sum -c SHA256SUMS
```

`ap-armv7.tar.gz` contains the AP programs, their configuration files and the kernel module.

## Building

Linux, x86_64 or aarch64, with about 15 GB free. Releases are built by GitHub Actions on Ubuntu
24.04 arm64. A build on another host architecture works the same way but produces a slightly
different firmware binary, because the compiler itself is a different build.

```bash
sudo apt install git git-lfs unzip curl cmake gcc-arm-linux-gnueabi libc6-dev-armel-cross file
curl -LsSf https://astral.sh/uv/install.sh | sh     # uv, for the Python tools (python3-venv also works)
git lfs install
git clone --recurse-submodules --shallow-submodules https://github.com/ms264556/ruckus-iot-dual-ncp.git
cd ruckus-iot-dual-ncp

scripts/setup-tools.sh       # pinned slc-cli, Java 21, Python pack, Arm GNU 12.2.rel1, pygbl -> .tools/
make -C ap test              # unit tests: ASH codec, crypto, scanner set-up
scripts/build-firmware.sh mg21   # -> out/firmware/dual-ncp-gsdk4.4.0-efr32mg21.gbl
scripts/build-firmware.sh mg12   # -> out/firmware/dual-ncp-gsdk4.4.0-efr32mg12.gbl
scripts/build-thread.sh mg21 ot-rcp   # -> out/firmware/ot-rcp-gsdk4.4.0-efr32mg21.gbl
scripts/build-thread.sh mg12 ot-rcp   # -> out/firmware/ot-rcp-gsdk4.4.0-efr32mg12.gbl
scripts/build-thread.sh mg21 ot-rcp-ble   # -> out/firmware/ot-rcp-ble-gsdk4.4.0-efr32mg21.gbl (also mg12, mg21spi)
scripts/build-ap.sh          # -> out/ap/
scripts/build-otbr.sh        # -> out/otbr/ (otbr-agent, ot-ctl, mdnsd for running the border router on the AP)
scripts/build-spidev.sh      # -> out/spidev/ (kernel module for the R650 on ZoneDirector 10.5.1.0.282; needs bc)
```

The Gecko SDK submodule is large (several GB with its Git LFS content). `setup-tools.sh` checks
every download against a pinned SHA-256. To use an `arm-none-eabi` toolchain that is already
installed instead of Arm GNU 12.2.rel1, set `ARM_GCC_DIR` (for example `ARM_GCC_DIR=/usr`) before
running it.

How the firmware is made: `scripts/build-firmware.sh` generates the GSDK 4.4.0 sample
`zigbee_ncp-ble_ncp-uart` for the radio board whose UART pins match the AP's radio (`brd4180b`
for the EFR32MG21, `brd4162a` for the EFR32MG12), switches its low-frequency clocks to the
internal LFRCO (the AP radio modules have no 32.768 kHz crystal), turns CPC link encryption off,
reports its build as the CPC application version (`cpcd` logs it), and for the EFR32MG12 also
puts the DCDC converter in bypass and switches off the dev kit's SWO, packet-trace, SPI flash and
VCOM pins. It is packaged as a GBL at its link address. `scripts/build-thread.sh` does the same
for GSDK 4.4.0's `ot-rcp` sample, with OpenThread's platform bootloader mode on, and for its
`rcp-uart-802154-blehci` sample (`rcp-spi-802154-blehci` for a radio on SPI) as `ot-rcp-ble`; `ot-cli-ftd` (a
Thread node with the OpenThread command line on the UART) builds the same way for testing. `scripts/build-otbr.sh` builds
otbr-agent and ot-ctl for the AP itself from the GSDK's own ot-br-posix: AP kernels have no tun driver, so
`otbr/0001-posix-netif-dummy-interface-without-tun.patch` gives the Thread interface a dummy-interface fallback, or an
empty bridge on the 4.4 kernels, which have no dummy interfaces either (a packet socket reads what the kernel routes
into it, a raw IPv6 socket sends Thread's packets out). It also builds Apple's mDNSResponder (ot-br-posix's pinned
version and patches) as `mdnsd`, with `otbr/0002-mdnsresponder-interface-allow-list.patch` so it answers only on the
interfaces in `MDNSD_INTERFACES` and never announces the AP's internal 169.254 addresses.

## Installing on an AP

Copy the release files to the AP, for example with the AP's own `scp` client pulling from a host
you control:

| File | Destination |
|---|---|
| `cpcd`, `iotd`, `ncpflash`, `ezsp_probe`, `spinel_probe`, `start.sh`, `cpcd.conf` | `/writable/data/bin/` |
| `iotd.conf.example` | `/writable/data/iotd.conf` |
| the image for your radio, `dual-ncp-gsdk4.4.0-efr32mg21.gbl` or `…-efr32mg12.gbl` (or `ot-rcp-…` for Thread, `ot-rcp-ble-…` for Thread with Bluetooth) | `/writable/data/` |

Then, in a root shell on the AP:

```sh
chmod 755 /writable/data/bin/*
# Stop the vendor IoT gateway. Its supervisor is suspended, not killed: init would respawn it,
# and it reflashes the vendor image onto the radio when it runs.
for p in $(ps | grep '[r]ksiot_gw_base' | awk '{print $1}'); do kill -STOP $p; done
killall -9 rksiot_gw rksiot_ble rksiot_zb iotd cpcd 2>/dev/null

# Flash the radio once (about a minute). EFR32MG21:
/writable/data/bin/ncpflash /writable/data/dual-ncp-gsdk4.4.0-efr32mg21.gbl
# EFR32MG12, from its factory or vendor Zigbee firmware (see the warning above):
#   /writable/data/bin/ncpflash --enter ezsp /writable/data/dual-ncp-gsdk4.4.0-efr32mg12.gbl

# Start the daemon.
/writable/data/bin/start.sh
```

On an R650 with ZoneDirector 10.5.1.0.282, load the SPI driver first: `insmod spidev-10.5.1.0.282.ko`. It fits **that
firmware only**. The kernel checks neither version nor signature, so on another firmware it can take the AP down: load it
by hand before any start script does.

`start.sh` repeats the vendor-gateway steps, so after a reboot running it again is enough; the
radio keeps its firmware. Nothing starts `iotd` at boot yet.

To check the radio without the daemon: `killall iotd`, start `cpcd -c /writable/data/bin/cpcd.conf &`,
then run `ezsp_probe`. It prints the EZSP version (13), the stack version (7.4.0.0) and the radio's
EUI64.

To return the AP to the vendor gateway: `killall iotd`, then `kill -CONT` the `rksiot_gw_base`
process. It reflashes its own radio image within a couple of minutes.

## Using it

* **Home Assistant ZHA**: add the Zigbee integration with radio type EZSP and the serial path
  `socket://<ap-address>:6638`.
* **zigbee2mqtt**: `adapter: ember`, `port: tcp://<ap-address>:6638`.
* **Bluetooth in Home Assistant**: set `api_port` and an `api_key`; the AP then appears as a
  discovered ESPHome device with that encryption key.
* Set `zigbee_allow` to Home Assistant's address so nothing else on the network can use the
  coordinator, or use `zigbee_connect` behind a controller that relays it.
* **Bluetooth**: connect to TCP 6639 and read one JSON object per line per advertisement, or set
  `ble_connect` and accept the stream.
* **Thread**: flash the `ot-rcp-…` image and set `thread = yes` (Zigbee and Bluetooth are off then), or the
  `ot-rcp-ble-…` image and also `thread_ble = yes` to keep Bluetooth on. Set `thread_allow` to the border
  router's address. On the border router's host, present the radio as
  a serial device and point otbr-agent at it:
  `socat pty,raw,echo=0,link=/dev/ttyOT0 tcp:<ap-address>:6640` and
  `otbr-agent -I wpan0 -B eth0 'spinel+hdlc+uart:///dev/ttyOT0?uart-baudrate=115200'`.

Interfaces, configuration and behaviour are described in [`ap/README.md`](ap/README.md).

## Licences

The scripts, `iotd`, `ncpflash`, `ezsp_probe` and documentation in this repository are MIT
licensed. `spidev/` and the module built from it are GPL-2.0. The firmware image and `cpcd` are built from Silicon Labs software under the Silicon
Labs Master Software License Agreement, which allows binary distribution for use with Silicon Labs
devices. See [`NOTICE.md`](NOTICE.md).

This project is not affiliated with or endorsed by Ruckus (CommScope) or Silicon Labs.
