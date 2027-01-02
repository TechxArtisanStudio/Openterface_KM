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
HOST_DEV_IP = "192.168.20.3"     # the firmware on the host-facing port
TARGET_DEV_IP = "192.168.20.5"   # firmware on the target-facing port
HOST_LEASE_S = 3600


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


# ----------------------------------------------------------- host DHCP lease
#
# The host side runs the same DHCP server code as the target side
# (`handle_dhcp_packet()` vs `handle_target_dhcp_packet()`, docs/ncm-bridge.md
# §4) and the host is *always* a DHCP client on this bench, while the target is
# pinned static for the MSS experiments. Reading the lease from the client side
# is therefore the only way to keep the DHCP option set under test on every run
# -- and it is the path a real user takes: a laptop left on "obtain an address
# automatically", with no manual configuration at all.


def _parse_bootreply(text: str) -> dict:
    """BOOTREPLY text from `ipconfig getpacket` -> {field: value}.

    Every option line becomes a key, so an option that must *not* be there is
    detectable by its absence (see `test_host_lease_carries_no_gateway` and the
    two parser checks at the end of this file, which keep that assertion from
    passing vacuously).
    """
    lease: dict = {}
    for raw in text.splitlines():
        line = raw.strip()
        if " = " in line:                                # yiaddr = 192.168.20.1
            key, _, value = line.partition(" = ")
            lease[key.strip()] = value.strip()
        elif "): " in line:                              # lease_time (uint32): 0xe10
            key, _, value = line.partition("): ")
            key, value = key.split(" (")[0], value.strip()
            if key == "lease_time":
                lease[key] = int(value, 16) if value.lower().startswith("0x") else int(value)
            else:
                lease[key] = value
    return lease


_NMCLI_LEASE_KEYS = {
    "ip_address": "yiaddr",
    "dhcp_server_identifier": "server_identifier",
    "dhcp_lease_time": "lease_time",
    "subnet_mask": "subnet_mask",
    "routers": "router",
    "domain_name_servers": "domain_name_servers",
}
_NMCLI_NUMERIC = {"dhcp_lease_time", "expiry"}


def _parse_nmcli_dhcp4(text: str) -> dict:
    """`nmcli -f DHCP4 -t device show <iface>` -> {field: value}.

    NetworkManager lists the options the client *requested*
    (`requested_routers = 1`, ...) next to the options the server actually
    sent, so `requested_*` entries are dropped: otherwise "option 3 is
    absent" could never be observed. Numeric options become ints so the
    lease-time assertion reads the same as on macOS.
    """
    lease: dict = {}
    for raw in text.splitlines():
        if not raw.startswith("DHCP4.OPTION["):
            continue
        _, sep, body = raw.partition(":")
        if not sep:
            continue
        key, eq, value = body.partition(" = ")
        if not eq:
            continue
        key, value = key.strip(), value.strip()
        if key.startswith("requested_"):
            continue
        name = _NMCLI_LEASE_KEYS.get(key, key)
        if key in _NMCLI_NUMERIC:
            try:
                value = int(value)
            except ValueError:
                pass
        lease[name] = value
    return lease


def _linux_dhcp_lease(iface: str) -> dict:
    """The host's DHCP lease as NetworkManager recorded it, or skip."""
    try:
        proc = subprocess.run(
            ["nmcli", "-f", "DHCP4", "-t", "device", "show", iface],
            capture_output=True, text=True, timeout=10)
    except (OSError, subprocess.TimeoutExpired) as exc:
        pytest.skip(f"`nmcli ... device show {iface}` could not run: {exc}")
    if proc.returncode != 0:
        pytest.skip(
            f"NetworkManager does not report {iface} "
            f"({(proc.stderr or proc.stdout).strip()[:70]}); the firmware's "
            f"DHCP server was not exercised by this run"
        )
    lease = _parse_nmcli_dhcp4(proc.stdout)
    if "yiaddr" not in lease:
        pytest.skip(
            f"{iface} holds no DHCP lease; the firmware's DHCP server was "
            f"not exercised by this run"
        )
    return lease


def _host_dhcp_lease(iface: str) -> dict:
    """The lease the host holds on the NCM interface, or skip.

    macOS `ipconfig getpacket` prints the BOOTREPLY the client accepted, i.e. the
    option set the firmware actually sent — including the one it must not send.
    Linux reads the same option set from NetworkManager, which is the DHCP
    client the bench host uses; both feed the same assertions below.
    """
    if sys.platform == "darwin":
        try:
            proc = subprocess.run(["ipconfig", "getpacket", iface],
                                  capture_output=True, text=True, timeout=10)
        except (OSError, subprocess.TimeoutExpired) as exc:
            pytest.skip(f"`ipconfig getpacket {iface}` could not run: {exc}")
        if proc.returncode != 0:
            pytest.skip(
                f"{iface} holds no DHCP lease "
                f"({(proc.stdout or proc.stderr).strip()[:70]}); the firmware's DHCP "
                f"server was not exercised by this run"
            )
        return _parse_bootreply(proc.stdout)
    if sys.platform.startswith("linux"):
        return _linux_dhcp_lease(iface)
    pytest.skip("lease parsing needs `ipconfig` (macOS) or `nmcli` (Linux)")


@pytest.fixture(scope="module")
def host_lease(link):
    return _host_dhcp_lease(link["name"])


def test_host_lease_is_served_by_the_firmware(host_lease):
    """`yiaddr` is .1 and the server identifies itself as the firmware's .3."""
    assert host_lease.get("yiaddr") == HOST_IP, (
        f"lease address is {host_lease.get('yiaddr')!r}, address plan says {HOST_IP}"
    )
    assert host_lease.get("server_identifier") == HOST_DEV_IP, (
        f"DHCP server id is {host_lease.get('server_identifier')!r}; the "
        f"host-facing port identifies itself as {HOST_DEV_IP} (docs/ncm-bridge.md §4)"
    )


def test_host_lease_is_an_hour_with_a_24_mask(host_lease):
    """1 h and /24: the host is not a transient guest, so it renews rarely."""
    assert host_lease.get("lease_time") == HOST_LEASE_S, (
        f"lease time is {host_lease.get('lease_time')!r} s, expected {HOST_LEASE_S}"
    )
    assert host_lease.get("subnet_mask") == "255.255.255.0", (
        f"mask is {host_lease.get('subnet_mask')!r}"
    )


def test_host_lease_carries_no_gateway(host_lease):
    """Option 3 is never sent, on either port.

    A gateway in this lease would make the host route its default traffic into
    the dongle — the exact failure the address plan exists to prevent, and one
    that only shows up as "the internet stopped working while the cable is
    plugged in".
    """
    assert "router" not in host_lease, (
        f"the firmware sent option 3 (router = {host_lease['router']}); "
        f"the host must have no default route on this link"
    )


# --------------------------------------------------------------- target side


def _ps(bench, command: str) -> str:
    return ssh_run(bench.ssh, f'powershell -NoProfile -Command "{command}"', timeout=25)


_posix_target_cache: dict[str, bool] = {}


def _target_is_posix(bench) -> bool:
    """True when the target answers a POSIX shell rather than PowerShell.

    The suite grew up against a Windows target; the bench is Fedora now. The
    two address-plan checks below read the target's own routing table, so they
    ask `ip` when PowerShell is not installed instead of failing on the tool.
    """
    cached = _posix_target_cache.get(bench.ssh)
    if cached is None:
        cached = not ssh_run(bench.ssh, "command -v powershell", timeout=10).strip()
        _posix_target_cache[bench.ssh] = cached
    return cached


def _target_addr(bench):
    """(prefixlen, ifname) holding TARGET_IP on the target itself, or (None, None)."""
    if _target_is_posix(bench):
        for line in ssh_run(bench.ssh, "ip -o -4 addr show", timeout=10).splitlines():
            fields = line.split()
            if len(fields) >= 4 and fields[3].startswith(f"{TARGET_IP}/"):
                return fields[3].split("/", 1)[1], fields[1].split("@")[0]
        return None, None
    prefix = _ps(bench,
                 f"Get-NetIPAddress -IPAddress {TARGET_IP} -ErrorAction SilentlyContinue "
                 "| Select-Object -ExpandProperty PrefixLength").strip()
    idx = _ps(bench,
              f"(Get-NetIPAddress -IPAddress {TARGET_IP}).InterfaceIndex").strip()
    return (prefix.split()[0] if prefix else None), (idx or None)


def test_target_holds_the_planned_address(bench):
    """The target answered DHCP (or is pinned) at .2 with a /24 mask."""
    prefix, _ifname = _target_addr(bench)
    assert prefix, (
        f"target has no {TARGET_IP}: the firmware's DHCP server did not answer "
        f"and the address-plan fallback did not run"
    )
    assert prefix == "24", f"target prefix {prefix}, expected 24"


def test_target_has_no_default_route_on_the_bridge(bench):
    """Option 3 (router) is never sent, so the target must not route via us.

    A gateway here would silently pull the target's internet traffic into the
    dongle, the one thing the address plan is designed to prevent.
    """
    _prefix, ifname = _target_addr(bench)
    assert ifname, f"no interface holds {TARGET_IP} on the target"
    if _target_is_posix(bench):
        routes = ssh_run(bench.ssh, f"ip route show default dev {ifname}",
                         timeout=10).strip()
    else:
        routes = _ps(bench,
                     f"Get-NetRoute -InterfaceIndex {ifname} "
                     "-DestinationPrefix 0.0.0.0/0 "
                     "-ErrorAction SilentlyContinue "
                     "| Select-Object -ExpandProperty NextHop").strip()
    assert not routes, f"target bridge interface {ifname} has a default route: {routes}"


def test_target_dhcp_identity(bench):
    """When the target is a DHCP client, the lease names .5.

    Skips on this bench, where the target's bridge address is pinned static for
    the MSS experiments — the static case is covered by
    `test_target_holds_the_planned_address` and
    `test_target_has_no_default_route_on_the_bridge`, and the DHCP option set
    itself is covered from the host side by the three `test_host_lease_*` checks
    above, which run on every run. Keep this for a target left on DHCP, which is
    what a fresh machine looks like.
    """
    if _target_is_posix(bench):
        pytest.skip("the target's DHCP identity is read with PowerShell only; "
                    "the option set is covered from the host side by "
                    "test_host_lease_*")
    enabled = _ps(bench,
                  f"(Get-NetAdapter -InterfaceIndex "
                  f"(Get-NetIPAddress -IPAddress {TARGET_IP}).InterfaceIndex)"
                  ".Dhcp").strip()
    if enabled.lower() != "enabled":
        pytest.skip("target bridge address is static here; see test_host_lease_* "
                    "for the DHCP option set")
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
    # macOS `arp -n` prints "at 2:a0:f2:...", Linux net-tools prints
    # "ether 02:57:5e:...", iproute2 `ip neigh` prints "lladdr 02:57:...".
    out = ""
    match = None
    for cmd, pattern in (
        (["arp", "-n", TARGET_IP], r"\bat ([0-9a-f]{1,2}(?::[0-9a-f]{1,2}){5})"),
        (["arp", "-n", TARGET_IP], r"\bether\s+([0-9a-f]{1,2}(?::[0-9a-f]{1,2}){5})"),
        (["ip", "neigh", "show", TARGET_IP],
         r"\blladdr\s+([0-9a-f]{1,2}(?::[0-9a-f]{1,2}){5})"),
    ):
        try:
            out = subprocess.run(cmd, capture_output=True, text=True,
                                 timeout=10).stdout
        except (OSError, subprocess.TimeoutExpired):
            out = ""
            continue
        # macOS prints the address without leading zeros ("2:a0:f2:..."), so
        # the octets are normalised before the check.
        match = re.search(pattern, out, re.I)
        if match:
            break
    if not match:
        pytest.skip(f"no ARP entry for {TARGET_IP} yet: {out.strip()[:80]}")
    mac = ":".join(f"{int(octet, 16):02x}" for octet in match.group(1).split(":"))
    assert mac.startswith("02:"), (
        f"peer MAC {mac} is not locally administered; the firmware's "
        f"iMACAddress-derived address is missing from the descriptor"
    )


# ------------------------------------------------------------ lease parsing
#
# `test_host_lease_carries_no_gateway` can only fail if the parser would notice a
# router option, and the bench never sends one — so the assertion is checked
# against a synthetic packet that does. No hardware needed (marker `formula`).

_SAMPLE = """op = BOOTREPLY
yiaddr = 192.168.20.1
options:
dhcp_message_type (uint8): ACK 0x5
server_identifier (ip): 192.168.20.3
lease_time (uint32): 0xe10
subnet_mask (ip): 255.255.255.0
{extra}end (none): """


@pytest.mark.formula
def test_lease_parser_sees_every_option():
    lease = _parse_bootreply(_SAMPLE.format(extra="router (ip): 192.168.20.3\n"))
    assert lease["yiaddr"] == HOST_IP
    assert lease["server_identifier"] == HOST_DEV_IP
    assert lease["lease_time"] == HOST_LEASE_S
    assert lease["subnet_mask"] == "255.255.255.0"
    # The negative test above is only meaningful if this one can see the option.
    assert lease["router"] == HOST_DEV_IP


@pytest.mark.formula
def test_lease_parser_reports_an_absent_option_as_absent():
    assert "router" not in _parse_bootreply(_SAMPLE.format(extra=""))



@pytest.mark.formula
def test_linux_lease_parser_maps_nmcli_options():
    """The Linux reader sees the same option set as the macOS one does."""
    lease = _parse_nmcli_dhcp4(
        "DHCP4.OPTION[1]:dhcp_lease_time = 3600\n"
        "DHCP4.OPTION[2]:dhcp_server_identifier = 192.168.20.3\n"
        "DHCP4.OPTION[3]:ip_address = 192.168.20.1\n"
        "DHCP4.OPTION[4]:requested_routers = 1\n"
        "DHCP4.OPTION[5]:subnet_mask = 255.255.255.0\n"
    )
    assert lease["yiaddr"] == HOST_IP
    assert lease["server_identifier"] == HOST_DEV_IP
    assert lease["lease_time"] == HOST_LEASE_S
    assert lease["subnet_mask"] == "255.255.255.0"
    # requested_routers is the client's parameter list, not option 3.
    assert "router" not in lease


@pytest.mark.formula
def test_linux_lease_parser_sees_a_router_when_sent():
    lease = _parse_nmcli_dhcp4("DHCP4.OPTION[1]:routers = 192.168.20.3\n")
    assert lease["router"] == HOST_DEV_IP
