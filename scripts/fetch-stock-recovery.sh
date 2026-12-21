#!/usr/bin/env bash
#
# Fetch the supported official (encrypted) FiiO firmware from the firmware-archive
# releases, extract the stock RECOVERY rootfs from it, and print the recovered
# versions. Version-independent: the recovery OS version is read from the OTA
# manifest inside the zip (recovery/ota_v<N>), not assumed.
#
# Usage: bash scripts/fetch-stock-recovery.sh <output-dir>
#   Prints two lines to stdout on success:
#     RECOVERY_VERSION=<n>
#     RECOVERY_SHA256=<hex>
#   The stock recovery squashfs is written to <output-dir>/stock-recovery.squashfs
#
set -euo pipefail

OUT_DIR="${1:?usage: fetch-stock-recovery.sh <output-dir>}"
ARCHIVE_REPO="linuxct/snowsky-disc-firmware-archive"
HERE="$(cd "$(dirname "$0")" && pwd)"

mkdir -p "$OUT_DIR"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

# Pin the base; a future OTA may require different kernels, modules or layout.
ZIP_NAME=SNOWSKY_DISC_update_20261216_v273.zip

# Download it (gh handles redirects + auth-free public downloads).
gh release download 2.73 \
  --repo "$ARCHIVE_REPO" --pattern "$ZIP_NAME" --dir "$WORK" --clobber
ZIP_PATH="$WORK/$ZIP_NAME"
if [ ! -f "$ZIP_PATH" ]; then
  echo "error: download failed for $ZIP_NAME" >&2
  exit 1
fi

# Extract the stock recovery rootfs + versions using the decrypt script.
PY="${PYTHON:-python3}"
if ! "$PY" -c 'import Crypto' >/dev/null 2>&1; then
  echo "[+] Installing pycryptodome" >&2
  "$PY" -m pip install --quiet pycryptodome
fi

# extract_recovery.py prints the SHA; we re-read the version from the manifest
# via a tiny inline call so the shell can emit both values.
"$PY" "$HERE/extract_recovery.py" "$ZIP_PATH" -o "$OUT_DIR/stock-recovery.squashfs" >&2

# Recover the recovery OS version from the extracted image's OTA manifest path
# is not retained; instead read it back from the zip directly (version-independent).
REC_VER="$("$PY" - "$ZIP_PATH" <<'PYEOF'
import re, sys, zipfile
z = zipfile.ZipFile(sys.argv[1])
for n in z.namelist():
    m = re.search(r'recovery/ota_v(\d+)/', n)
    if m:
        print(m.group(1)); break
else:
    sys.exit("no recovery/ota_v<N> component found in firmware zip")
PYEOF
)"

REC_SHA="$(sha256sum "$OUT_DIR/stock-recovery.squashfs" | awk '{print $1}')"

echo "RECOVERY_VERSION=$REC_VER"
echo "RECOVERY_SHA256=$REC_SHA"
echo "[+] Stock recovery ready: version=$REC_VER sha=$REC_SHA" >&2