"""Prepare and verify pinned display and MQTT sources in the build tree."""
import argparse
import hashlib
from pathlib import Path
import subprocess
import tempfile

PATCHSET = "esp_lvgl_adapter-0.8.0~1-ps1"
HERE = Path(__file__).resolve().parent
PATCH = HERE / "lvgl-0.8.0_1-fixes.patch"
MQTT_PATCHSET = "espressif/mqtt-1.0.0-ps1"
MQTT_PATCH = HERE / "mqtt-1.0.0-psram.patch"
MQTT_SOURCES = {
    "mqtt_client.c": (
        "4b24720b34c2bd44b0857a5251f5392663225c618595229540b35f1529663a9a",
        "392c892b0896e2e9e94ce283546bf34397d7ce5285dc2c6d3504b7f4a94289e7",
    ),
    "lib/mqtt_msg.c": (
        "f536a71cb75bcf054f997bda520c3a2f804daa29831ed18277fb3d8f9fe00087",
        "2ef064ff700d15b3c2eba5239bc27e375051d418d144c860fe08f727b41cd709",
    ),
}
# LF-normalized SHA-256 of each stock registry source and its build-local copy.
SOURCES = {
    "src/adapter/esp_lv_adapter.c": (
        "e36a96019d43d9ff83f361c3bdb7126a26fde67576ea7cf62772088eae382a37",
        "51b5c47b4c24ebad04b6a3a12cd0d906820d8517b370c0bfebda2c30bd7ee7c0",
    ),
    "src/display/bridge/v9/lvgl_bridge_v9.c": (
        "268578a836233fcd66eaf010aea2594a18ccb106a3f466319d3ff14c7ef37cba",
        "8348c62e0fd74b692ccb92e4d6a22021a802b0a387367c58cc1f9033e52c94c7",
    ),
    "src/display/display_te_sync.c": (
        "6f5220922fd134eb528e8b8206f7baafb12dfca9316c3093a3837266e221365e",
        "d65e261473e724e7ff66dca56678f7eead3c2d8734ac4ac30a626e49bd8295b1",
    ),
}


def read_checked(path, expected):
    content = path.read_bytes().replace(b"\r\n", b"\n")
    actual = hashlib.sha256(content).hexdigest()
    if actual != expected:
        raise RuntimeError(f"Unexpected source {path} (SHA-256 {actual}, expected {expected})")
    return content, actual


def verify(output, *, mqtt=False):
    sources = MQTT_SOURCES if mqtt else SOURCES
    return {Path(src).name: read_checked(Path(output) / Path(src).name, expected)[1]
            for src, (_, expected) in sources.items()}


def apply(root, output, *, verify_only=False, mqtt=False):
    sources, patch = (MQTT_SOURCES, MQTT_PATCH) if mqtt else (SOURCES, PATCH)
    root, output = Path(root).resolve(), Path(output).resolve()
    if root == output or root in output.parents:
        raise ValueError("Patched outputs must be outside managed_components")
    inputs = {Path(src).name: read_checked(root / src, stock)[0]
              for src, (stock, _) in sources.items()}
    if verify_only:
        return verify(output, mqtt=mqtt)
    with tempfile.TemporaryDirectory() as temp:
        staging = Path(temp)
        for name, content in inputs.items():
            (staging / name).write_bytes(content)
        command = ["git", "-c", "core.autocrlf=false", "apply", "--no-index",
                   *[f"--include={name}" for name in inputs], "-"]
        subprocess.run(command, cwd=staging, check=True,
                       input=patch.read_bytes().replace(b"\r\n", b"\n"))
        verify(staging, mqtt=mqtt)
        output.mkdir(parents=True, exist_ok=True)
        for name in inputs:
            dst = output / name
            content = (staging / name).read_bytes()
            if not dst.exists() or dst.read_bytes() != content:
                dst.write_bytes(content)
    return verify(output, mqtt=mqtt)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root")
    parser.add_argument("--output")
    parser.add_argument("--mqtt", action="store_true")
    parser.add_argument("--verify", action="store_true")
    args = parser.parse_args()
    root = args.root or "managed_components/espressif__" + ("mqtt" if args.mqtt else "esp_lvgl_adapter")
    output = args.output or "build/patched_" + ("mqtt" if args.mqtt else "adapter")
    apply(root, output, verify_only=args.verify, mqtt=args.mqtt)
    print(f"Verified {MQTT_PATCHSET if args.mqtt else PATCHSET} in {output}")
