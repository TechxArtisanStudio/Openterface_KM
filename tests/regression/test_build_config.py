"""The build flag table is the only place that decides what an image contains.

Local builds (`build.sh`), CI (`build.yml`) and the docs all read it. On this
branch the three had already drifted once — `build.sh` produced the ECM
composition while CI produced the NCM one — so the resolution is pinned here:
keymod-plus and keymod-plus-beta default to the ACM+NCM composite (mode 9),
keymod-mini defaults to CDC-NCM (mode 8), `USB_TRANSPORT=ecm` is the opt-out,
and the two shipping products are not affected by either.

Every check is static. It resolves flags through `make show-config`, which
prints the table without invoking a compiler, so these run on any machine with
GNU make — that is why they belong to the `formula` layer and not to the bench
layers in tests/regression/README.md.
"""

from __future__ import annotations

import re
import shutil
import subprocess
from pathlib import Path

import pytest

pytestmark = pytest.mark.formula

ROOT = Path(__file__).resolve().parents[2]
BUILD_DIR = ROOT / "build"
BUILD_SH = ROOT / "build.sh"

NCM_MODE = 8
ACM_NCM_MODE = 9
KEYMOD_PRODUCTS = ["keymod-plus", "keymod-plus-beta", "keymod-mini"]

# mode 9 is the ACM+ECM layout with the NIC switched to NCM, so keymod-plus and
# its beta keep the COM port; keymod-mini has no host CDC-ACM and stays mode 8.
DEFAULT_MODES = {
    "keymod-plus": ("hid_acm_ncm_bridge", ACM_NCM_MODE),
    "keymod-plus-beta": ("hid_acm_ncm_bridge", ACM_NCM_MODE),
    "keymod-mini": ("hid_ncm_bridge", NCM_MODE),
}

# mode 7 keeps the CDC-ACM port; keymod-mini never had one (mode 4).
ECM_MODES = {
    "keymod-plus": ("hid_acm_ecm_bridge", 7),
    "keymod-plus-beta": ("hid_acm_ecm_bridge", 7),
    "keymod-mini": ("hid_ecm_bridge", 4),
}

# Mini-KVM ships the HID + CDC-ACM serial composite only (mode 1); KVMGo ships
# HID + CDC-ACM + CDC-NCM (mode 9, BLE enabled) so the host gets the CH9329
# COM port and the NCM NIC together. KVMGo's former mode 7
# (hid_acm_ecm_bridge) descriptor contradicted the USBFS HID endpoint layout,
# so the target never enumerated its keyboard/mouse.
MINIKVM_MODE = ("hid_acm", 1)
KVMGO_MODE = ("hid_acm_ncm_bridge", 9)

needs_make = pytest.mark.skipif(shutil.which("make") is None, reason="GNU make not installed")


def show_config(product: str, **overrides: str) -> tuple[str, int]:
    """Resolve one product through the table; returns (USB_WORK_MODE, mode id)."""
    cmd = ["make", "--no-print-directory", f"PRODUCT={product}", "show-config"]
    cmd += [f"{k}={v}" for k, v in overrides.items()]
    proc = subprocess.run(
        cmd, cwd=BUILD_DIR, capture_output=True, text=True, timeout=120
    )
    assert proc.returncode == 0, f"show-config failed for {product}: {proc.stderr}"
    line = proc.stdout.strip().splitlines()[-1]
    mode_name = re.search(r"USB_WORK_MODE=(\w+)", line)
    mode_id = re.search(r"\(mode (\d+)\)", line)
    assert mode_name and mode_id, f"unparsable show-config line: {line!r}"
    return mode_name.group(1), int(mode_id.group(1))


@needs_make
def test_flash_refuses_the_app_only_image() -> None:
    # Print the recipe only. Even an old tree sees a dummy writer and no build.
    proc = subprocess.run(
        ["make", "-n", "-o", "openterface-km-firmware.bin",
         "WCHISP=/bin/false", "PRODUCT=minikvm", "flash"],
        cwd=BUILD_DIR, capture_output=True, text=True, timeout=10,
    )
    assert proc.returncode != 0
    assert "-full.bin" in proc.stderr
    assert "flash openterface-km-firmware.bin" not in proc.stdout


@pytest.mark.parametrize("script, args", [
    ("firmware.sh", ["flash", "--clean"]),
    ("build_flash_cycle.sh", ["--dry-run"]),
    ("build_flash_cycle.sh", ["--dry-run", "--no-build"]),
])
def test_legacy_helpers_stop_before_build_or_device_access(tmp_path, script, args):
    # Provide only the path helper and an inert Make, never any device tools.
    bash = shutil.which("bash")
    dirname = shutil.which("dirname")
    if not bash or not dirname:
        pytest.skip("Bash and dirname are required")
    (tmp_path / "dirname").symlink_to(dirname)
    proc = subprocess.run(
        [bash, str(ROOT / "tools" / script), *args],
        env={"PATH": str(tmp_path), "HOME": str(tmp_path), "MAKE": "/bin/false"},
        capture_output=True, text=True, timeout=10,
    )
    assert proc.returncode != 0 and "-full.bin" in proc.stderr


@pytest.mark.parametrize("shell, script, boundary, resolve", [
    ("bash", "flash-win.sh", "# --- Detect available tool ---",
     'resolve_firmware\nprintf "%s\\n" "$FIRMWARE_FILE"'),
    ("pwsh", "flash.ps1", "# Detect available flash tool",
     "Resolve-Firmware\nWrite-Output $FirmwareFile"),
], ids=["git-bash", "powershell"])
def test_windows_image_selection(tmp_path, shell, script, boundary, resolve):
    executable = shutil.which(shell)
    if not executable:
        pytest.skip(f"{shell} is required")
    # Copy only argument parsing and the resolver. No tool or USB code runs.
    prefix, found, _ = (ROOT / "tools" / script).read_text().partition(boundary)
    assert found
    entry = tmp_path / "tools" / script
    entry.parent.mkdir()
    entry.write_text(prefix + resolve + "\n")
    args = [executable]
    if shell == "pwsh":
        args.extend(["-NoProfile", "-NonInteractive", "-File"])
    args.extend([str(entry), "minikvm"])

    output = tmp_path / "output"
    output.mkdir()
    for suffix in (".bin", ".hex"):
        (output / ("openterface-km-firmware-minikvm" + suffix)).touch()
    (output / "openterface-km-firmware-kvmgo-full.bin").touch()
    missing = subprocess.run(args, capture_output=True, text=True, timeout=10)
    assert missing.returncode != 0 and "-full.bin" in (missing.stdout + missing.stderr)

    image = output / "openterface-km-firmware-minikvm-full.bin"
    image.touch()
    chosen = subprocess.run(args, check=True, capture_output=True, text=True, timeout=10)
    assert Path(chosen.stdout.strip()).name == image.name


def test_combined_windows_helper_cannot_select_a_stale_image(tmp_path):
    pwsh = shutil.which("pwsh")
    if not pwsh:
        pytest.skip("PowerShell is required")
    # No adjacent tools or builds. Even an explicit path must not be forwarded.
    script = tmp_path / "copy" / "build-and-flash.ps1"
    script.parent.mkdir()
    shutil.copyfile(ROOT / script.name, script)
    args = [pwsh, "-NoProfile", "-NonInteractive", "-File", str(script)]
    for options in (["minikvm"], ["-Firmware", "old.bin"]):
        proc = subprocess.run(args + options, capture_output=True, text=True, timeout=10)
        assert proc.returncode != 0 and "-full.bin" in proc.stderr


@needs_make
@pytest.mark.parametrize("product", KEYMOD_PRODUCTS)
def test_keymod_defaults_to_its_shipped_mode(product: str) -> None:
    # The user-visible promise: `./build.sh <keymod product>` is the image that
    # product ships with — ACM+NCM (mode 9) where there is a COM port to keep,
    # CDC-NCM (mode 8) on keymod-mini.
    assert show_config(product) == DEFAULT_MODES[product]


@needs_make
@pytest.mark.parametrize("product", ["keymod-plus", "keymod-plus-beta"])
def test_keymod_plus_can_pick_either_ncm_layout(product: str) -> None:
    # Both NCM layouts stay reachable from the same table: plain CDC-NCM for a
    # NIC-only image, acm-ncm for the shipping composite.
    assert show_config(product, USB_TRANSPORT="ncm") == ("hid_ncm_bridge", NCM_MODE)
    assert show_config(product, USB_TRANSPORT="acm-ncm") == (
        "hid_acm_ncm_bridge",
        ACM_NCM_MODE,
    )


@needs_make
def test_keymod_mini_refuses_acm_ncm() -> None:
    # keymod-mini compiles no CDC-ACM interface, so mode 9 would describe a COM
    # port that does not exist; the table has to reject it rather than fall back.
    proc = subprocess.run(
        ["make", "--no-print-directory", "PRODUCT=keymod-mini",
         "USB_TRANSPORT=acm-ncm", "show-config"],
        cwd=BUILD_DIR, capture_output=True, text=True, timeout=120,
    )
    assert proc.returncode != 0
    assert "does not apply to keymod-mini" in (proc.stdout + proc.stderr)


@needs_make
@pytest.mark.parametrize("product", KEYMOD_PRODUCTS)
def test_keymod_ecm_selects_the_ecm_bridge(product: str) -> None:
    # The other half of the promise: ECM stays buildable from the same entry
    # point, with the composition that product ships today.
    assert show_config(product, USB_TRANSPORT="ecm") == ECM_MODES[product]


@needs_make
def test_minikvm_uses_acm_serial_only() -> None:
    # Mini-KVM v1.2 exposes the host CDC-ACM serial port (plus target HID) and
    # nothing else; no ECM/NCM interface may slip into its image.
    assert show_config("minikvm") == MINIKVM_MODE


@needs_make
def test_kvmgo_uses_the_usable_acm_ncm_mode() -> None:
    # KVM-GO ships mode 9 (HID + CDC-ACM + CDC-NCM with BLE): the ACM port
    # keeps CH9329 control, the NCM NIC carries the Ethernet bridge. Mode 7 has
    # a target descriptor that contradicts the endpoint layout and leaves the
    # target without keyboard/mouse, so it must not come back as the default.
    assert show_config("kvmgo") == KVMGO_MODE


@needs_make
@pytest.mark.parametrize("product", ["kvmgo", "minikvm"])
def test_shipping_products_ignore_the_transport_switch(product: str) -> None:
    # kvmgo and minikvm have one composition each. A transport flag must not be
    # able to remove the COM port from a released product, so the mode has to be
    # identical with and without it.
    default = show_config(product)
    assert show_config(product, USB_TRANSPORT="ecm") == default
    assert show_config(product, USB_TRANSPORT="ncm") == default


@needs_make
def test_unknown_transport_is_a_hard_error() -> None:
    # An unrecognised value must not silently fall back to a default transport:
    # a typo would otherwise produce an image nobody asked for.
    proc = subprocess.run(
        ["make", "--no-print-directory", "PRODUCT=keymod-plus",
         "USB_TRANSPORT=tcm", "show-config"],
        cwd=BUILD_DIR, capture_output=True, text=True, timeout=120,
    )
    assert proc.returncode != 0
    assert "ncm, ecm or acm-ncm" in (proc.stdout + proc.stderr)


def run_build_sh(*args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [str(BUILD_SH), *args], cwd=ROOT, capture_output=True, text=True, timeout=120
    )


def test_build_script_rejects_the_switch_for_shipping_products() -> None:
    # Both arg parsing and the refusal happen before the compiler check, so this
    # needs no toolchain.
    proc = run_build_sh("--ncm", "kvmgo")
    assert proc.returncode == 1
    assert "does not apply" in proc.stdout
    # and it has to name the way to get the bench image anyway.
    assert "USB_WORK_MODE=hid_ncm_bridge" in proc.stdout


def test_build_script_rejects_acm_ncm_on_keymod_mini() -> None:
    # The same refusal at the script entry point, before any compiler runs.
    proc = run_build_sh("--acm-ncm", "keymod-mini")
    assert proc.returncode == 1
    assert "--acm-ncm does not apply to keymod-mini" in proc.stdout


def test_help_states_the_default_transport() -> None:
    proc = run_build_sh("--help")
    assert proc.returncode == 0
    assert "--ecm" in proc.stdout
    assert "--ncm" in proc.stdout
    assert "--acm-ncm" in proc.stdout
    assert "CDC-NCM" in proc.stdout
    assert "CDC-ECM" in proc.stdout
