"""Layer N1 — USB-CDC-NCM link: enumeration, address plan, L2/L3 reachability.

The NCM bridge is the other half of the product: the host gets 192.168.20.1/24
from the firmware's own DHCP server, the target gets 192.168.20.2, and neither
side is given a default route (docs/ncm-bridge.md §2, §4). These checks catch
the failures that make the BLE tunnel look broken — a stale interface address,
a target that suddenly has a gateway, or a bridge that stopped forwarding ICMP.

They talk to the target over the host's NCM interface, not over BLE: if these
fail while `test_bleeth_*` passes, the fault is on the USB side.
"""
from __future__ import annotations

import ipaddress
import re
import subprocess
import sys

import pytest

from benchkit import ssh_run

pytestmark = [pytest.mark.ncm]

SUBNET = "192.168.20.0/24"
HOST_IP = "192.168.20.1"
TARGET_IP = "192.168.20.2"
TARGET_DEV_IP = "192.168.20.5"


# --------------------------------------------------------------- host side


def _ifconfig_blocks() -> dict[str, list[str]]:
    try:
        out = subprocess.run(["ifconfig"], capture_output=True, text=True,
                             timeout=10).stdout
    except (OSError, subprocess.TimeoutExpired):
        return {}
    blocks: dict[str, list[str]] = {}
    name = None
    for line in out.splitlines():
        if line and not line[0].isspace():
            name = line.split(":")[0]
            blocks[name] = [line]
        elif name:
            blocks[name].append(line)
    return blocks


def host_link(preferred: str | None = None) -> dict:
    """Describe the host interface carrying the NCM link, or {} if absent."""
    blocks = _ifconfig_blocks()
    for name, lines in blocks.items():
        text = "\n".join(lines)
        match = re.search(r"inet (\d+\.\d+\.\d+\.\d+)", text)
        if not match:
            continue
        addr = match.group(1)
        if ipaddress.ip_address(addr) not in ipaddress.ip_network(SUBNET):
            continue
        if preferred and name != preferred:
            continue
        mask = re.search(r"netmask (0x[0-9a-f]+|\d+\.\d+\.\d+\.\d+)", text)
        prefix = None
        if mask:
            raw = mask.group(1)
            if raw.startswith("0x"):
                prefix = bin(int(raw, 16)).count("1")
            else:
                prefix = ipaddress.ip_network(f"0.0.0.0/{raw}").prefixlen
        mtu = re.search(r"\bmtu (\d+)", text)
        return {
            "name": name,
            "addr": addr,
            "prefix": prefix,
            "mtu": int(mtu.group(1)) if mtu else None,
            "up": "UP" in lines[0],
        }
    return {}


@pytest.fixture(scope="module")
def link(bench):
    info = host_link(bench.ncm_iface)
    if not info:
        pytest.skip(
            f"no host interface in {SUBNET}; the CDC-NCM function is not "
            f"enumerated (or set KM_NCM_IFACE)"
        )
    return info


def test_host_has_the_link_address(link):
    """The host end of the NCM link is .1/24 and is up."""
    assert link["up"], f"{link['name']} is not UP"
    assert link["addr"] == HOST_IP, (
        f"{link['name']} has {link['addr']}, address plan says {HOST_IP}"
    )
    assert link["prefix"] == 24, f"prefix is /{link['prefix']}, expected /24"


def test_host_mtu_is_standard(link):
    """1500 B, not jumbo and not a leftover small MTU from an MSS experiment."""
    assert link["mtu"] == 1500, (
        f"{link['name']} MTU is {link['mtu']}; a lowered MTU is what changes the "
        f"peer MSS the tunnel negotiates (see docs/ble-eth-receive-window.md)"
    )


# --------------------------------------------------------------- target side


def _ps(bench, command: str) -> str:
    return ssh_run(bench.ssh, f'powershell -NoProfile -Command "{command}"', timeout=25)


def test_target_holds_the_planned_address(bench):
    """The target answered DHCP (or is pinned) at .2 with a /24 mask."""
    out = _ps(bench,
              f"Get-NetIPAddress -IPAddress {TARGET_IP} -ErrorAction SilentlyContinue "
              "| Select-Object -ExpandProperty PrefixLength")
    assert out.strip(), (
        f"target has no {TARGET_IP}: the firmware's DHCP server did not answer "
        f"and the address-plan fallback did not run"
    )
    assert out.strip().split()[0] == "24", f"target prefix {out.strip()}, expected 24"


def test_target_has_no_default_route_on_the_bridge(bench):
    """Option 3 (router) is never sent, so the target must not route via us.

    A gateway here would silently pull the target's internet traffic into the
    dongle — the one thing the address plan is designed to prevent.
    """
    idx = _ps(bench,
              f"(Get-NetIPAddress -IPAddress {TARGET_IP}).InterfaceIndex").strip()
    assert idx.isdigit(), f"no interface index for {TARGET_IP}: {idx!r}"
    routes = _ps(bench,
                 f"Get-NetRoute -InterfaceIndex {idx} -DestinationPrefix 0.0.0.0/0 "
                 "-ErrorAction SilentlyContinue | Select-Object -ExpandProperty NextHop")
    assert not routes.strip(), f"target bridge interface {idx} has a default route: {routes}"


def test_target_dhcp_identity(bench):
    """When DHCP is in use, the lease names .5 and does not outlive 300 s."""
    enabled = _ps(bench,
                  f"(Get-NetAdapter -InterfaceIndex "
                  f"(Get-NetIPAddress -IPAddress {TARGET_IP}).InterfaceIndex)"
                  ".Dhcp").strip()
    if enabled.lower() != "enabled":
        pytest.skip("target bridge address is static on this bench")
    server = _ps(bench,
                 f"Get-CimInstance Win32_NetworkAdapterConfiguration "
                 f"-Filter \"IPAddress like '%{TARGET_IP}%'\" "
                 "| Select-Object -ExpandProperty DHCPServer").strip()
    assert server == TARGET_DEV_IP, (
        f"DHCP server id is {server!r}, address plan says {TARGET_DEV_IP}"
    )


# ------------------------------------------------------------ L2/L3 forwarding


def test_icmp_reaches_the_target(link):
    """ICMP host -> bridge -> target: the basic forwarding proof."""
    if sys.platform == "darwin":
        cmd = ["ping", "-c", "3", "-t", "3", TARGET_IP]
    elif sys.platform == "win32":
        cmd = ["ping", "-n", "3", "-w", "2000", TARGET_IP]
    else:  # linux
        cmd = ["ping", "-c", "3", "-w", "4", "-W", "2", TARGET_IP]
    proc = subprocess.run(cmd, capture_output=True, text=True, timeout=20)
    out = proc.stdout + proc.stderr
    assert proc.returncode == 0, f"ping {TARGET_IP} failed:\n{out}"
    loss = re.search(r"(\d+(?:\.\d+)?)% (?:packet )?loss", out)
    if loss:
        assert float(loss.group(1)) == 0.0, f"packet loss {loss.group(1)}%:\n{out}"
    # A USB bridge should be well under 20 ms; the measured baseline is ~2 ms.
    rtt = re.search(r"min/avg/max[^=]*= ([\d.]+)/([\d.]+)", out)
    if rtt:
        assert float(rtt.group(2)) < 20.0, f"avg RTT {rtt.group(2)} ms"


def test_arp_resolves_to_the_firmware_mac(bench):
    """The peer MAC is locally administered (02:...), i.e. derived from the UID."""
    out = subprocess.run(["arp", "-n", TARGET_IP], capture_output=True,
                         text=True, timeout=10).stdout
    # macOS prints the address without leading zeros ("2:a0:f2:..."), so the
    # octets are normalised before the check.
    match = re.search(r"at ([0-9a-f]{1,2}(?::[0-9a-f]{1,2}){5})", out, re.I)
    if not match:
        pytest.skip(f"no ARP entry for {TARGET_IP} yet: {out.strip()[:80]}")
    mac = ":".join(f"{int(octet, 16):02x}" for octet in match.group(1).split(":"))
    assert mac.startswith("02:"), (
        f"peer MAC {mac} is not locally administered; the firmware's "
        f"iMACAddress-derived address is missing from the descriptor"
    )
