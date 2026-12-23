#!/usr/bin/env python3
"""Bind a firmware build to its inputs and package it in its own release channel."""
from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from patches import apply_adapter_patches as adapter

BOARDS = {"printsphere_2_8c_p2": "lcd_2_8c", "printsphere_1_75_p2": "amoled_1_75"}
IDF_VERSION = "5.5.5"


def digest(data):
    return hashlib.sha256(data).hexdigest()


def app_identity(data: bytes) -> dict:
    if len(data) < 288 or data[0] != 0xE9 or struct.unpack_from("<I", data, 32)[0] != 0xABCD5432:
        raise ValueError("Missing ESP32 application descriptor")

    def field(offset):
        return data[offset:offset + 32].split(b"\0", 1)[0].decode("ascii")

    result = {"version": field(48), "project": field(80), "idf": field(144)}
    if result["project"] not in BOARDS:
        raise ValueError("Image is not a board-identified PrintSphere application")
    if not re.fullmatch(r"[a-zA-Z0-9][a-zA-Z0-9_.+-]{0,30}", result["version"]):
        raise ValueError("Unsupported application version")
    result["board"] = BOARDS[result["project"]]
    return result


def source_tree_hash(source_root: Path) -> str:
    files = {p for directory in ("main", "components", "tools/patches")
             for p in (source_root / directory).rglob("*")
             if p.is_file() and "__pycache__" not in p.parts and p.suffix != ".pyc"}
    files.update(source_root / name for name in (
        "VERSION", "CMakeLists.txt", "sdkconfig.defaults", "partitions.csv",
        "tools/package_initial_flash.py"))
    result = hashlib.sha256()
    for path in sorted(files, key=lambda p: p.relative_to(source_root).as_posix()):
        result.update(path.relative_to(source_root).as_posix().encode() + b"\0")
        result.update(path.read_bytes())
    return result.hexdigest()


def git_revision(directory):
    # Source archives and SDK distributions need not have Git metadata.
    result = subprocess.run(["git", "rev-parse", "--show-toplevel", "HEAD"],
                            cwd=directory, capture_output=True, text=True)
    lines = result.stdout.splitlines()
    if not result.returncode and len(lines) == 2 and Path(lines[0]).resolve() == directory.resolve():
        return lines[1]
    return None


def channel_for(version, debug=False, beta=False):
    if debug and beta:
        raise ValueError("Choose only one release channel")
    if re.fullmatch(r"v?\d+\.\d+(?:\.\d+)?", version):
        return "debug" if debug else "beta" if beta else "stable"
    if re.fullmatch(r"v?\d+\.\d+(?:\.\d+)?[-_](?:beta|alpha|rc)[0-9.]*", version, re.I):
        return "debug" if debug else "beta"
    if beta:
        raise ValueError("A diagnostic image cannot be promoted to beta")
    return "debug"


def load_images(build):
    flasher = json.loads((build / "flasher_args.json").read_text(encoding="utf-8"))
    files = flasher["flash_files"]
    if not files or flasher["extra_esptool_args"]["chip"] != "esp32s3":
        raise ValueError("Expected ESP32-S3 flash layout")
    for role in ("app", "bootloader", "partition-table", "otadata"):
        entry = flasher[role]
        if files.get(entry["offset"]) != entry["file"]:
            raise ValueError(f"{role} entry differs from flash layout")
    image = bytearray()
    app = None
    for offset, filename in sorted((int(k, 0), v) for k, v in files.items()):
        path = (build / filename).resolve()
        if build not in path.parents or offset < len(image) or offset + path.stat().st_size > 16 << 20:
            raise ValueError(f"Invalid or overlapping flash segment {filename}")
        payload = path.read_bytes()
        if not payload:
            raise ValueError(f"Empty flash segment {filename}")
        if filename == flasher["app"]["file"]:
            app = payload
        image.extend(b"\xff" * (offset - len(image)))
        image.extend(payload)
    return app, image


def build_inputs(build, board, version):
    app, image = load_images(build)
    identity = app_identity(app)
    expected = identity["version"] + ("-2.8c" if identity["board"] == "lcd_2_8c" else "")
    if (board and board != identity["board"]) or (version and version != expected):
        raise ValueError(f"Requested board/version differs from {identity['board']} {expected}")
    manifest = {
        **identity, "package_version": expected, "idf_required": IDF_VERSION,
        "adapter_patchset": adapter.PATCHSET,
        "adapter_sha256": adapter.verify(build / "patched_adapter"),
        "mqtt_patchset": adapter.MQTT_PATCHSET,
        "mqtt_sha256": adapter.verify(build / "patched_mqtt", mqtt=True),
        "dependencies_lock_sha256": digest((build / "dependencies.lock").read_bytes()),
        "sdkconfig_sha256": digest((build / "config/sdkconfig.h").read_bytes()),
        "ota": {"bytes": len(app), "sha256": digest(app)},
        "initial": {"bytes": len(image), "sha256": digest(image)},
    }
    return manifest, app, image


def write_json(path, data):
    path.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")


def capture(build, manifest, app, idf_version):
    project = json.loads((build / "project_description.json").read_text(encoding="utf-8"))
    if (idf_version != IDF_VERSION or project["project_name"] != manifest["project"]
            or project["project_version"] != manifest["version"] or project["target"] != "esp32s3"
            or project["git_revision"] != manifest["idf"]
            or hashlib.sha256((build / project["app_elf"]).read_bytes()).digest() != app[176:208]):
        raise ValueError("App does not match the ESP-IDF project and ELF")
    # Hash the actual board lock, never the mutable legacy root dependencies.lock.
    pin = ROOT / "tools/patches" / f"dependencies.{manifest['board']}.lock"
    if pin.read_text(encoding="utf-8") != (build / "dependencies.lock").read_text(encoding="utf-8"):
        raise ValueError(f"Resolved dependencies differ from {pin}")
    commands = json.loads((build / "compile_commands.json").read_text(encoding="utf-8"))
    inputs = [(Path(c["directory"]) / c["file"]).resolve() for c in commands]
    for kind in ("adapter", "mqtt"):
        for name in manifest[f"{kind}_sha256"]:
            if [p for p in inputs if p.name == name] != [build / f"patched_{kind}" / name]:
                raise ValueError(f"{kind} file is not the verified build input: {name}")
    app_command = next(c["command"] for c in commands if Path(c["file"]).name == "app_main.cpp")
    manifest.update(
        idf_version=idf_version, idf_commit=git_revision(Path(project["idf_path"])),
        git_commit=git_revision(ROOT), source_tree_sha256=source_tree_hash(ROOT),
        amoled_spi_trace="-DPRINTSPHERE_AMOLED_SPI_TRACE=1" in app_command,
        amoled_async_te="-DPRINTSPHERE_AMOLED_ASYNC_TE=1" in app_command,
        amoled_pin_spi_core="-DPRINTSPHERE_AMOLED_SPI_CORE=1" in app_command)
    write_json(build / "firmware-inputs.json", manifest)


def package(build, manifest, app, image, args):
    recorded = json.loads((build / "firmware-inputs.json").read_text(encoding="utf-8"))
    if (any(recorded.get(k) != v for k, v in manifest.items())
            or recorded.get("idf_version") != IDF_VERSION or not recorded.get("source_tree_sha256")):
        raise ValueError("Build inputs changed after firmware generation. Rebuild before packaging.")
    channel = channel_for(recorded["version"], args.debug, args.beta)
    if recorded["amoled_spi_trace"] and channel != "debug":
        raise ValueError("SPI diagnostics require the debug channel")
    if recorded.get("amoled_async_te") and (channel != "debug" or recorded["board"] != "amoled_1_75"):
        raise ValueError("Async TE requires the AMOLED diagnostic channel")
    board_root = ROOT / "release" / ("2.8c" if recorded["board"] == "lcd_2_8c" else "")
    release_root = Path(args.release_root).resolve() if args.release_root else board_root
    if release_root in (ROOT / "release", ROOT / "release/2.8c") and release_root != board_root:
        raise ValueError("Release directory belongs to another board")
    output = release_root if channel == "stable" else release_root / channel
    full = (output / "initial" if channel == "stable" else output) / "printsphere_full.bin"
    ota = (output / "ota" if channel == "stable" else output) / "printsphere_ota.bin"
    for requested, actual in ((args.output, full), (args.ota_output, ota)):
        if requested and Path(requested).resolve() != actual:
            raise ValueError(f"Output conflicts with {channel} channel: {actual}")
    version = recorded["package_version"]
    for path, data in ((full, image), (ota, app)):
        archive = path.parent / "archive"
        archive.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        (archive / f"{path.stem}-{version}.bin").write_bytes(data)
        print(f"Wrote {path} ({len(data)} bytes, SHA256 {digest(data)})")
    write_json(output / "manifest.json", {**recorded, "channel": channel})


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", default="build")
    parser.add_argument("--release-root", help="Board-specific release directory")
    parser.add_argument("--board", choices=BOARDS.values())
    parser.add_argument("--version", help="Expected package version, including any -2.8c suffix")
    parser.add_argument("--capture-build", action="store_true", help="Record build inputs for ESP-IDF")
    parser.add_argument("--idf-version")
    parser.add_argument("--output", help="Expected full image path")
    parser.add_argument("--ota-output", help="Expected OTA image path")
    parser.add_argument("--debug", action="store_true", help="Use the board's debug directory")
    parser.add_argument("--beta", action="store_true", help="Use the board's beta directory")
    args = parser.parse_args(argv)
    build = Path(args.build_dir).resolve()
    manifest, app, image = build_inputs(build, args.board, args.version)
    if args.capture_build:
        capture(build, manifest, app, args.idf_version)
    else:
        package(build, manifest, app, image, args)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
