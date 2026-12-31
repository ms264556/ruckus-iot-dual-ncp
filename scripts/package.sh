#!/usr/bin/env bash
# Collect the build outputs into dist/ with a reproducible AP bundle and SHA256SUMS.
#
#   scripts/package.sh
#
# Run after build-firmware.sh, build-thread.sh (ot-rcp and ot-rcp-ble for mg21, mg12 and mg21spi), build-ap.sh,
# build-otbr.sh and build-spidev.sh. ap-armv7.tar.gz depends only on the files' contents and the commit: names are sorted, owner and group are 0, permissions are fixed
# (755 programs and scripts, 644 configuration and kernel modules), every timestamp is the commit time
# (SOURCE_DATE_EPOCH, from git when unset), and gzip stores no name or time.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT="$ROOT/out"
DIST="$ROOT/dist"
EPOCH="${SOURCE_DATE_EPOCH:-$(git -C "$ROOT" log -1 --format=%ct)}"

for f in "$OUT/firmware/dual-ncp-gsdk4.4.0-efr32mg21.gbl" "$OUT/firmware/dual-ncp-gsdk4.4.0-efr32mg12.gbl" \
         "$OUT/firmware/dual-ncp-gsdk4.4.0-efr32mg21spi.gbl" \
         "$OUT/firmware/ot-rcp-gsdk4.4.0-efr32mg21.gbl" "$OUT/firmware/ot-rcp-gsdk4.4.0-efr32mg12.gbl" \
         "$OUT/firmware/ot-rcp-gsdk4.4.0-efr32mg21spi.gbl" \
         "$OUT/firmware/ot-rcp-ble-gsdk4.4.0-efr32mg21.gbl" "$OUT/firmware/ot-rcp-ble-gsdk4.4.0-efr32mg12.gbl" \
         "$OUT/firmware/ot-rcp-ble-gsdk4.4.0-efr32mg21spi.gbl" "$OUT/ap/iotd" \
         "$OUT/otbr/otbr-agent" "$OUT/otbr/ot-ctl" "$OUT/otbr/mdnsd" \
         "$OUT/spidev/spidev-10.5.1.0.282.ko"; do
  [[ -f "$f" ]] || { echo "build first: scripts/build-firmware.sh mg21, mg12 and mg21spi, scripts/build-thread.sh mg21, mg12 and mg21spi ot-rcp and ot-rcp-ble, scripts/build-ap.sh, scripts/build-otbr.sh, scripts/build-spidev.sh ($f missing)" >&2; exit 1; }
done
# The border router programs and the kernel module travel with the other AP programs.
cp "$OUT/otbr/otbr-agent" "$OUT/otbr/ot-ctl" "$OUT/otbr/mdnsd" "$OUT"/spidev/*.ko "$OUT/ap/"
if ls "$OUT"/firmware/*deadman*.gbl >/dev/null 2>&1; then
  echo "out/firmware holds a dead-man lab build; remove it before packaging a release" >&2
  exit 1
fi

rm -rf "$DIST"
mkdir -p "$DIST"

# Fixed permissions before archiving, so the umask of the build machine does not matter.
for f in "$OUT"/ap/*; do
  case "$(basename "$f")" in
    *.conf|*.example|*.ko) chmod 644 "$f" ;;
    *) chmod 755 "$f" ;;
  esac
done
chmod 755 "$OUT/ap"

tar -C "$OUT" --format=gnu --sort=name --mtime="@$EPOCH" \
    --owner=0 --group=0 --numeric-owner -cf - ap \
  | gzip -9 -n > "$DIST/ap-armv7.tar.gz"

# Release images only: the dual NCP and the Thread RCPs (an ot-cli-ftd test build stays out).
cp "$OUT"/firmware/dual-ncp-*.gbl "$OUT"/firmware/ot-rcp-*.gbl "$OUT"/ap/* "$DIST/"
# The notices and licence texts travel with the binaries (release files are flat, so licenses/ is copied file by file).
cp "$ROOT/NOTICE.md" "$ROOT/LICENSE" "$ROOT"/licenses/* "$DIST/"
(cd "$DIST" && sha256sum -- * > SHA256SUMS && cat SHA256SUMS)
