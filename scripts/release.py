#!/usr/bin/env python3
"""Build the release assets of the fork and, with --publish, put them on GitHub.

    python3 scripts/release.py 1.1.0             # build and check, nothing leaves the Mac
    python3 scripts/release.py 1.1.0 --publish   # also tag vX.Y.Z, push the tag, create the release

The build runs in a temporary git worktree at HEAD, so only committed code is released and
the local `sdkconfig`, `sdkconfig.notas` and build folders never take part. It uses the tracked
`sdkconfig.notas.example` (no keys: they are entered in the setup portal and live in NVS).

Assets (the names are what the firmware looks for, see components/ota_service/Kconfig):
  folloup-notas-ws397-ota.bin      app image: over-the-air updates and the Launcher slot
  folloup-notas-ws397-version.txt  the version, read by "Settings > Updates"
  folloup-notas-ws397-full.bin     bootloader + partition table + app, flash at 0x0 over USB
  SHA256SUMS.txt
"""

from __future__ import annotations

import argparse
import glob
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
GITHUB_REPO = "dcarnicer/folloup-notas"
PUSH_REMOTE = "fork"
PROJECT_NAME = "folloup_sticky"
OTA_ASSET = "folloup-notas-ws397-ota.bin"
VERSION_ASSET = "folloup-notas-ws397-version.txt"
FULL_ASSET = "folloup-notas-ws397-full.bin"
SUMS_ASSET = "SHA256SUMS.txt"
LAUNCHER_SLOT_BYTES = 0x320000  # FolloUp's slot under Launcher (follou, 3200K)
ESP32S3_CHIP_ID = 9
APP_DESC_MAGIC = 0xABCD5432
SDKCONFIG_DEFAULTS = "sdkconfig.defaults;sdkconfig.notas.example"


def run(cmd: list[str], **kwargs) -> subprocess.CompletedProcess:
    print("+", " ".join(cmd), flush=True)
    return subprocess.run(cmd, check=True, **kwargs)


def git(*args: str, capture: bool = True) -> str:
    result = subprocess.run(["git", "-C", str(REPO), *args], check=True,
                            capture_output=capture, text=True)
    return result.stdout.strip() if capture else ""


def fail(message: str) -> None:
    sys.exit(f"release: {message}")


def idf_python() -> str:
    tools = os.environ.get("IDF_TOOLS_PATH", str(Path.home() / ".espressif"))
    for candidate in sorted(glob.glob(f"{tools}/python_env/idf5.5_py*_env/bin/python")):
        if os.access(candidate, os.X_OK):
            return candidate
    fail("ESP-IDF 5.5 Python environment not found (needed for esptool)")
    return ""


def check_sources(version: str, publish: bool) -> None:
    if not re.fullmatch(r"\d+\.\d+\.\d+", version):
        fail(f"version must be X.Y.Z, got {version!r}")
    file_version = (REPO / "version.txt").read_text().strip()
    if file_version != version:
        fail(f"version.txt says {file_version}; bump it and commit before releasing {version}")
    if git("status", "--porcelain"):
        fail("the working tree has changes; commit or stash them first")
    tag = f"v{version}"
    if git("tag", "--list", tag):
        fail(f"tag {tag} already exists")
    if publish:
        head = git("rev-parse", "HEAD")
        branch = git("rev-parse", "--abbrev-ref", "HEAD")
        remote_head = subprocess.run(
            ["git", "-C", str(REPO), "ls-remote", PUSH_REMOTE, f"refs/heads/{branch}"],
            check=True, capture_output=True, text=True).stdout.split()
        if not remote_head or remote_head[0] != head:
            fail(f"push {branch} to {PUSH_REMOTE} first, so the tag points at a published commit")


def build(worktree: Path) -> Path:
    build_dir = worktree / "build"
    env = dict(os.environ, FOLLOUP_RELEASE="1")
    run([str(worktree / "scripts" / "idf.sh"), "-B", str(build_dir),
         "-D", f"SDKCONFIG={build_dir / 'sdkconfig'}",
         "-D", f"SDKCONFIG_DEFAULTS={SDKCONFIG_DEFAULTS}", "build"], env=env)
    return build_dir


def c_string(data: bytes) -> str:
    return data.split(b"\0", 1)[0].decode("ascii", "replace")


def check_app_image(path: Path, version: str) -> None:
    data = path.read_bytes()
    if len(data) > LAUNCHER_SLOT_BYTES:
        fail(f"app is {len(data):#x} bytes, more than the Launcher slot ({LAUNCHER_SLOT_BYTES:#x})")
    if data[0] != 0xE9:
        fail("app image does not start with the ESP image magic 0xE9")
    chip_id = struct.unpack_from("<H", data, 12)[0]
    if chip_id != ESP32S3_CHIP_ID:
        fail(f"app image is for chip id {chip_id}, not ESP32-S3 ({ESP32S3_CHIP_ID})")
    # esp_app_desc_t sits at the start of the first segment: 24-byte image header + 8-byte
    # segment header. Version at +16 and project name at +48, 32 bytes each.
    desc = 24 + 8
    if struct.unpack_from("<I", data, desc)[0] != APP_DESC_MAGIC:
        fail("app descriptor magic not found")
    image_version = c_string(data[desc + 16:desc + 48])
    project = c_string(data[desc + 48:desc + 80])
    if image_version != version:
        fail(f"app reports version {image_version!r}, expected {version!r}")
    if project != PROJECT_NAME:
        fail(f"app project name is {project!r}, expected {PROJECT_NAME!r}")
    print(f"app ok: {project} {image_version}, {len(data):#x} bytes "
          f"({100 * len(data) // LAUNCHER_SLOT_BYTES}% of the Launcher slot)")


def check_sdkconfig(build_dir: Path) -> None:
    config = (build_dir / "sdkconfig").read_text()
    if re.search(r"^CONFIG_FOLLOWUP_SERIAL_TEST_HOOKS=y", config, re.M):
        fail("the release build has the serial test hooks on")
    for line in config.splitlines():
        match = re.match(r'^(CONFIG_\w*(?:API_KEY|TOKEN|SECRET|PASSWORD)\w*)="(.+)"$', line)
        if match:
            fail(f"{match.group(1)} has a value in the release sdkconfig; keys belong in NVS")


def merge_full_image(build_dir: Path, output: Path) -> None:
    flasher = json.loads((build_dir / "flasher_args.json").read_text())
    settings = flasher["flash_settings"]
    files = sorted(flasher["flash_files"].items(), key=lambda item: int(item[0], 16))
    offsets = [offset for offset, _ in files]
    if offsets != ["0x0", "0x8000", "0xf000", "0x20000"]:
        fail(f"unexpected flash layout {offsets}")
    args = [idf_python(), "-m", "esptool", "--chip", "esp32s3", "merge_bin", "-o", str(output),
            "--flash_mode", settings["flash_mode"], "--flash_freq", settings["flash_freq"],
            "--flash_size", settings["flash_size"]]
    for offset, name in files:
        args += [offset, str(build_dir / name)]
    run(args)


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def release_notes(version: str) -> str:
    return f"""FolloUp notas {version} for the Waveshare ESP32-S3-ePaper-3.97.

**Under Launcher:** copy `{OTA_ASSET}` to the SD card and install it from Launcher.

**On its own (no Launcher):** flash `{FULL_ASSET}` at `0x0` once over USB
(`esptool.py --chip esp32s3 write_flash 0x0 {FULL_ASSET}`; this replaces whatever was on the
board, Launcher included). Later versions install from *Settings > Updates*.

API keys are not in the image: enter them in the setup portal.

Check the files against `{SUMS_ASSET}`.
"""


def publish(version: str, out_dir: Path, assets: list[Path]) -> None:
    tag = f"v{version}"
    run(["git", "-C", str(REPO), "tag", "-a", tag, "-m", f"FolloUp notas {version}"])
    run(["git", "-C", str(REPO), "push", PUSH_REMOTE, tag])
    notes = out_dir / "notes.md"
    notes.write_text(release_notes(version))
    run(["gh", "release", "create", tag, "--repo", GITHUB_REPO, "--verify-tag",
         "--title", f"FolloUp notas {version}", "--notes-file", str(notes), "--latest",
         *[str(asset) for asset in assets]])


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("version", help="X.Y.Z, must match version.txt")
    parser.add_argument("--publish", action="store_true",
                        help="tag, push the tag and create the GitHub release")
    parser.add_argument("--out", type=Path, default=REPO / "dist",
                        help="where to leave the assets (default: dist/)")
    parser.add_argument("--keep-worktree", action="store_true",
                        help="leave the temporary worktree for inspection")
    args = parser.parse_args()

    check_sources(args.version, args.publish)
    out_dir = args.out / f"v{args.version}"
    if out_dir.exists():
        shutil.rmtree(out_dir)
    out_dir.mkdir(parents=True)

    worktree = Path(tempfile.mkdtemp(prefix="folloup-release-"))
    worktree.rmdir()
    git("worktree", "add", "--detach", str(worktree), "HEAD", capture=False)
    try:
        build_dir = build(worktree)
        app = build_dir / f"{PROJECT_NAME}.bin"
        check_app_image(app, args.version)
        check_sdkconfig(build_dir)
        ota = out_dir / OTA_ASSET
        shutil.copyfile(app, ota)
        (out_dir / VERSION_ASSET).write_text(args.version + "\n")
        merge_full_image(build_dir, out_dir / FULL_ASSET)
    finally:
        if args.keep_worktree:
            print(f"worktree kept at {worktree}")
        else:
            git("worktree", "remove", "--force", str(worktree), capture=False)

    assets = [out_dir / OTA_ASSET, out_dir / VERSION_ASSET, out_dir / FULL_ASSET]
    sums = out_dir / SUMS_ASSET
    sums.write_text("".join(f"{sha256(asset)}  {asset.name}\n" for asset in assets))
    assets.append(sums)
    print(sums.read_text(), end="")
    print(f"assets in {out_dir}")

    if args.publish:
        publish(args.version, out_dir, assets)
    else:
        print("dry run: nothing was tagged or uploaded (add --publish)")


if __name__ == "__main__":
    main()
