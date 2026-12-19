#!/usr/bin/env python3
"""Extract the stock RECOVERY rootfs from an official FiiO firmware ZIP.

This is the recovery-side counterpart of fiio_extract_rootfs.py: it targets
the ``recovery/ota_v*/`` component inside the encrypted OTA ZIP instead of
``main_os/ota_v*/``, decrypts it with the same FiiO OTA password (fo123) and
the same OpenSSL-compatible AES-256-CBC + PBKDF2 scheme, verifies the chunk
checksums against the manifest, and writes the reconstructed stock recovery
SquashFS image.

The decryption logic is copied verbatim from the firmware-archive repo's
fiio_extract_rootfs.py so the recovery is produced exactly the same way the
archive produces its decrypted images.

Dependency:
    pip install pycryptodome
"""

from __future__ import annotations

import argparse
import glob
import hashlib
import re
import shutil
import sys
import tempfile
import zipfile
from pathlib import Path

try:
    from Crypto.Cipher import AES
except ImportError:
    print(
        "error: PyCryptodome is required.\n"
        "    python -m pip install pycryptodome",
        file=sys.stderr,
    )
    raise SystemExit(2)


OTA_KEY = "fo123"
SQUASH_MAGIC = b"hsqs"

MAX_ZIP_ENTRIES = 20_000
MAX_UNCOMPRESSED_SIZE = 4 * (1 << 30)   # 4 GiB
MAX_ROOTFS_SIZE = 256 * (1 << 20)       # 256 MiB


class ExtractionError(RuntimeError):
    pass


def openssl_aes_decrypt(data: bytes, password: str) -> bytes:
    """Replicate: openssl enc -d -aes-256-cbc -pbkdf2 -k <password>."""
    if len(data) < 16 or data[:8] != b"Salted__":
        raise ExtractionError("encrypted blob is missing the OpenSSL 'Salted__' header")
    salt = data[8:16]
    ciphertext = data[16:]
    if not ciphertext or len(ciphertext) % 16 != 0:
        raise ExtractionError("encrypted blob has an invalid ciphertext length")
    key_iv = hashlib.pbkdf2_hmac("sha256", password.encode("utf-8"), salt, 10_000, 48)
    key, iv = key_iv[:32], key_iv[32:48]
    plaintext = AES.new(key, AES.MODE_CBC, iv).decrypt(ciphertext)
    if not plaintext:
        raise ExtractionError("decryption produced empty plaintext")
    pad = plaintext[-1]
    if pad < 1 or pad > 16 or plaintext[-pad:] != bytes([pad]) * pad:
        raise ExtractionError("invalid PKCS#7 padding (wrong key or format?)")
    return plaintext[:-pad]


def parse_rootfs_manifest(text: str) -> tuple[str | None, int | None, str | None]:
    """Find the img_type=rootfs block; return (img_name, img_size, img_sha256)."""
    in_rootfs = False
    name: str | None = None
    size: int | None = None
    sha: str | None = None
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if line == "img_type=rootfs" or (line.startswith("img_type") and line.endswith("=rootfs")):
            in_rootfs = True
            continue
        if not in_rootfs:
            continue
        if line.startswith("img_name="):
            name = line[len("img_name="):].strip()
        elif line.startswith("img_size="):
            value = line[len("img_size="):].strip()
            if not value.isdigit():
                raise ExtractionError(f"invalid rootfs img_size: {value!r}")
            size = int(value)
        elif line.startswith("img_sha256="):
            sha = line[len("img_sha256="):].strip().lower()
        if name is not None and size is not None:
            break
    return name, size, sha


def safe_extract_zip(fw_zip: Path, destination: Path) -> None:
    with zipfile.ZipFile(fw_zip) as zf:
        infos = zf.infolist()
        if len(infos) > MAX_ZIP_ENTRIES:
            raise ExtractionError(f"ZIP contains {len(infos)} entries; refusing")
        if sum(info.file_size for info in infos) > MAX_UNCOMPRESSED_SIZE:
            raise ExtractionError("ZIP expands beyond 4 GiB; refusing")
        destination_real = destination.resolve()
        for info in infos:
            name = info.filename.replace("\\", "/")
            if name.startswith("/") or ".." in name.split("/"):
                raise ExtractionError(f"unsafe path in ZIP: {info.filename!r}")
            target = (destination / info.filename).resolve()
            try:
                target.relative_to(destination_real)
            except ValueError:
                raise ExtractionError(f"ZIP entry escapes extraction dir: {info.filename!r}")
            if info.is_dir():
                target.mkdir(parents=True, exist_ok=True)
                continue
            target.parent.mkdir(parents=True, exist_ok=True)
            with zf.open(info) as src, target.open("wb") as dst:
                shutil.copyfileobj(src, dst, length=1 << 20)


def find_recovery_manifest(extracted_root: Path) -> Path:
    """Locate recovery/ota_v*/ota_update.in.enc (the recovery component)."""
    matches = sorted(extracted_root.glob("**/recovery/ota_v*/ota_update.in.enc"))
    if not matches:
        raise ExtractionError("could not find recovery/ota_v*/ota_update.in.enc")
    if len(matches) > 1:
        raise ExtractionError(f"found {len(matches)} recovery manifests; refusing ambiguous")
    return matches[0]


def recovery_version(manifest_path: Path) -> int:
    """Recovery OS version is the integer in recovery/ota_v<N>/."""
    m = re.search(r"/ota_v(\d+)/", str(manifest_path))
    if not m:
        raise ExtractionError("cannot parse recovery version from path")
    return int(m.group(1))


def validate_image_name(name: str) -> None:
    if not name or Path(name).name != name or "/" in name or "\\" in name or name in (".", ".."):
        raise ExtractionError(f"unsafe rootfs image name: {name!r}")


def find_rootfs_chunks(ota_dir: Path, image_name: str) -> list[Path]:
    pattern = str(ota_dir / (glob.escape(image_name) + ".*.enc"))
    by_index: dict[int, Path] = {}
    for filename in glob.glob(pattern):
        path = Path(filename)
        rest = path.name[len(image_name) + 1:]
        index_text = rest.split(".", 1)[0]
        if not index_text.isdigit():
            continue
        index = int(index_text)
        if index in by_index:
            raise ExtractionError(f"duplicate rootfs chunk index {index}")
        by_index[index] = path
    if not by_index:
        raise ExtractionError(f"no encrypted chunks for {image_name!r}")
    indices = sorted(by_index)
    if indices != list(range(len(indices))):
        raise ExtractionError(f"rootfs chunk indices not contiguous: {indices}")
    return [by_index[i] for i in indices]


def extract_recovery(firmware_zip: Path, output: Path) -> tuple[int, str]:
    """Returns (recovery_version, rootfs_sha256)."""
    if not firmware_zip.is_file():
        raise ExtractionError(f"firmware file does not exist: {firmware_zip}")
    if not zipfile.is_zipfile(firmware_zip):
        raise ExtractionError(f"not a valid ZIP archive: {firmware_zip}")

    temp_dir = Path(tempfile.mkdtemp(prefix="fiio-rec-extract-"))
    try:
        extracted = temp_dir / "fw_unzip"
        extracted.mkdir()
        print(f"[+] Unpacking firmware ZIP: {firmware_zip}")
        safe_extract_zip(firmware_zip, extracted)

        manifest_path = find_recovery_manifest(extracted)
        ota_dir = manifest_path.parent
        rec_ver = recovery_version(manifest_path)
        print(f"[+] Found recovery manifest (recovery v{rec_ver}):",
              manifest_path.relative_to(extracted))

        manifest_text = openssl_aes_decrypt(manifest_path.read_bytes(), OTA_KEY).decode(
            "utf-8", errors="ignore")
        image_name, expected_size, expected_sha = parse_rootfs_manifest(manifest_text)
        if image_name is None:
            raise ExtractionError("recovery manifest has no img_type=rootfs block")
        validate_image_name(image_name)
        if expected_size is not None and not (0 < expected_size <= MAX_ROOTFS_SIZE):
            raise ExtractionError(f"implausible rootfs size: {expected_size}")

        print(f"[+] Recovery rootfs image name: {image_name}")
        if expected_sha:
            print(f"[+] Expected SHA-256: {expected_sha}")

        chunks = find_rootfs_chunks(ota_dir, image_name)
        print(f"[+] Found {len(chunks)} encrypted recovery rootfs chunks")

        output.parent.mkdir(parents=True, exist_ok=True)
        temp_output = temp_dir / "recovery.assembled"
        with temp_output.open("wb") as out:
            for index, chunk_path in enumerate(chunks):
                print(f"[+] Decrypting chunk {index + 1}/{len(chunks)}: {chunk_path.name}")
                out.write(openssl_aes_decrypt(chunk_path.read_bytes(), OTA_KEY))

        actual_size = temp_output.stat().st_size
        if expected_size is not None and actual_size != expected_size:
            raise ExtractionError(f"assembled size mismatch: got {actual_size}, expected {expected_size}")
        with temp_output.open("rb") as f:
            if f.read(4) != SQUASH_MAGIC:
                raise ExtractionError("assembled output is not a SquashFS image")

        sha = hashlib.sha256()
        with temp_output.open("rb") as f:
            while True:
                block = f.read(1 << 20)
                if not block:
                    break
                sha.update(block)
        actual_sha = sha.hexdigest()
        if expected_sha and actual_sha != expected_sha:
            raise ExtractionError(f"SHA-256 mismatch: got {actual_sha}, expected {expected_sha}")

        shutil.move(str(temp_output), str(output))
        print(f"[+] Extracted stock recovery: {output}")
        print(f"[+] Size: {output.stat().st_size} bytes")
        print(f"[+] SHA-256: {actual_sha}")
        return rec_ver, actual_sha
    finally:
        shutil.rmtree(temp_dir, ignore_errors=True)


def main() -> int:
    parser = argparse.ArgumentParser(description="Extract the stock recovery rootfs from a FiiO firmware ZIP.")
    parser.add_argument("firmware", type=Path, help="path to the official FiiO firmware ZIP")
    parser.add_argument("-o", "--output", type=Path, default=Path("stock_recovery.squashfs"))
    args = parser.parse_args()
    try:
        extract_recovery(args.firmware, args.output)
        return 0
    except ExtractionError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    except (OSError, zipfile.BadZipFile) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())