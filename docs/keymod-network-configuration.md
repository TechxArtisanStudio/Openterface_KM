# KeyMod Network Configuration Guide

This guide explains how to configure the two network paths provided by the KeyMod / KVM-GO firmware:

1. **USB ECM bridge**: connects two computers through USB network interfaces (wired, L2 bridge).
2. **BLE-ETH TCP tunnel**: proxies TCP connections to the other side of the bridge over BLE (wireless).

Related documentation:

- [ecm-ip-config-design.md](ecm-ip-config-design.md): ECM IP configuration design
- [ch9329-communication-protocol.md](ch9329-communication-protocol.md): CH9329 commands `0x26` / `0x27`
- [ble-eth-protocol.md](ble-eth-protocol.md): BLE-ETH commands `0x22` / `0x23`
- [ecm-bridge-dhcp.md](ecm-bridge-dhcp.md): ECM bridge, DHCP/ARP implementation
- [ble-eth-ssh-usage.md](ble-eth-ssh-usage.md): running SSH over BLE-ETH
- [controllable-usb-endpoint-modes.md](controllable-usb-endpoint-modes.md): USB work modes

## 1. Network Paths and Shipping Profiles

| Scenario | Recommended path | Host requirements |
| --- | --- | --- |
| Both computers have a USB port; low-latency direct link (SSH/file transfer/any TCP) | USB ECM bridge | Host can bind a CDC-ECM NIC (macOS, Linux; stock Windows cannot) |
| Host can only use BLE (e.g. Windows does not bind ECM, or wireless is required) | BLE-ETH TCP tunnel | BLE-capable host + Python `bleak` |
| Hands-free tunnel that opens as soon as BLE connects | BLE-ETH + `SET_DEFAULT` | Same as above |

Shipping images (see [build/makefile](../build/makefile)):

| Product | Build | USB work mode | Host-facing functions | Target-facing functions |
| --- | --- | --- | --- | --- |
| KeyMod Plus | `./build.sh keymod-plus` | `hid_acm_ecm_bridge` (7) | CDC ACM + CDC ECM | HID + CDC ECM |
| KeyMod Plus Beta | `PRODUCT=keymod-plus-beta` | `hid_acm_ecm_bridge` (7) | CDC ACM + CDC ECM | HID + CDC ECM |
| KeyMod Mini | `./build.sh keymod-mini` | `hid_ecm_bridge` (4) | CDC ECM | HID + CDC ECM |

All shipping images enable runtime USB profile switching (`USB_WORK_MODE_RUNTIME_PROFILES=1`). The `0x30` command can read, write and clear the stored mode, and supports modes 1-7 as reported by the device's capability mask. A mode change only takes effect after a reset/re-enumeration. Windows helper:

```powershell
python tests/test_usb_mode_hid_windows.py --write-mode 7 --reboot
```

## 2. USB ECM Bridge

### 2.1 Topology and Factory Addressing

```
Host PC (macOS/Linux)                 Target (macOS/Linux)
   |  USB: host port                      |  USB: target port
   v                                       v
┌──────────────────────────────────────────────────┐
│ KeyMod (CH32V208)                                │
│  Host-side CDC ECM  <── L2 frame forwarding ──>  │
│                           Target-side CDC ECM    │
└──────────────────────────────────────────────────┘
```

The firmware runs a minimal DHCP server on each side. Factory defaults:

| Entity | IP | MAC | Notes |
| --- | --- | --- | --- |
| Host PC | `192.168.20.1` | Host ECM NIC MAC | Assigned over DHCP |
| Target | `192.168.20.2` | Target ECM NIC MAC | Assigned over DHCP |
| Firmware (host side) | `192.168.20.3` | `02:00:00:00:00:32` | ARP/ICMP peer identity |
| Firmware (target side) | `192.168.20.5` | `02:00:00:00:03:32` | ARP/ICMP peer identity |
| Subnet mask | `255.255.255.0` | - | Same on both sides |

DHCP behavior: lease time is 3600 seconds and DNS is advertised as `8.8.8.8`. No default gateway is advertised on purpose, so the USB link does not override the host's Wi-Fi/Ethernet route. All other Ethernet frames are forwarded unchanged, so both sides behave as if they were on the same L2 segment.

The defaults above are the values compiled into `ECM_IP_CONFIG_DEFAULT` in [APP/include/ecm_ip_config.h](../APP/include/ecm_ip_config.h). They can be changed at runtime and are persisted (see 2.5).

### 2.2 Automatic Addressing

After plugging in both USB ports, each computer sends a DHCP Discover and normally receives `.1` / `.2` automatically:

```bash
# macOS: locate the new enXX interface
ifconfig | grep -A4 '^en'
ipconfig getpacket en20 | grep yiaddr

# Linux: locate the new enxXXXX interface
ip -br addr show
```

If the system does not start DHCP (or DHCP is disabled), configure a static address as described below.

### 2.3 Configuring Static Addresses

The host and target must use different addresses, and must not use the firmware's `.3` / `.5`.

macOS host:

```bash
sudo ifconfig en20 inet 192.168.20.1 netmask 255.255.255.0 up
```

Linux host:

```bash
sudo ip addr add 192.168.20.1/24 dev enx0123456789ab
sudo ip link set enx0123456789ab up
```

The target is configured the same way with `192.168.20.2/24`.

Windows:

- Stock Windows does not bind CDC ECM as a NIC (Device Manager shows an unknown/uninstalled device), so it cannot assign an IP to the ECM interface.
- To involve Windows, use the BLE-ETH tunnel instead, or install a third-party driver that supports CDC ECM/RNDIS/NCM.
- If the target itself is Windows, the BLE-ETH tunnel cannot reach it either (the target side also needs an ECM NIC). Check this before choosing the topology.

### 2.4 Verification

```bash
# 1) Interface and address present?
ip -br addr show            # Linux
ifconfig                    # macOS

# 2) Firmware identity reachable (ARP + ICMP)
arp -an | grep 192.168.20.3
ping -c 3 192.168.20.3      # answered by the firmware itself

# 3) End-to-end TCP (target SSH port as an example)
nc -vz 192.168.20.2 22
```

Notes:

- The firmware answers ICMP echo for all four configured addresses (`.1`, `.2`, `.3`, `.5`). A successful ping proves the bridge/firmware path is alive, but `ping .2` does **not** prove the target OS itself is reachable, because the firmware can answer on behalf of that address.
- Use ARP and TCP for end-to-end checks against the target.
- Built-in diagnostic script: `python tools/diagnose_eth_bridge.py --target 192.168.20.2`.

### 2.5 Changing ECM Addresses at Runtime

The ECM addresses are stored in a dual-page flash record with CRC32 validation and wear leveling (pages `0x0806B000` and `0x0806C000`). Changes survive power cycles. There are two command paths:

| Path | Set | Get |
| --- | --- | --- |
| CH9329 (`0x26` / `0x27`) over host CDC ACM or BLE raw pass | `0x26` | `0x27` |
| BLE-ETH (`0x22` / `0x23`) | `0x22` | `0x23` |

CH9329 `0x26` sub-commands: `0x00` set all (21 bytes), `0x01` set host side (13 bytes), `0x02` set target side (9 bytes), `0x03` reset to defaults. Status: `0x00` OK, `0xE5` invalid parameter, `0xE9`/`0xEA`/`0xEB` flash erase/program/verify errors. BLE-ETH uses the same payloads except reset is sub-command `0x04`. See the protocol docs for exact byte layouts.

Recommended tools:

```bash
# Over BLE (works on any host OS; also works on KeyMod Mini, which has no host CDC ACM)
python3 tools/ble_ecm_ip.py --name KeyMod get
python3 tools/ble_ecm_ip.py --name KeyMod get --sub status
python3 tools/ble_ecm_ip.py --name KeyMod set --all 192.168.50.1 192.168.50.3 255.255.255.0 192.168.50.2 192.168.50.5
python3 tools/ble_ecm_ip.py --name KeyMod set --host 192.168.50.1 192.168.50.3 255.255.255.0
python3 tools/ble_ecm_ip.py --name KeyMod set --target 192.168.50.2 192.168.50.5
python3 tools/ble_ecm_ip.py --name KeyMod reset

# Over the host CDC ACM port (KeyMod Plus / Plus Beta only)
python3 tools/set_ecm_ip.py --port /dev/cu.usbmodemXXXX --get
python3 tools/set_ecm_ip.py --port COM7 --preset 50
python3 tools/set_ecm_ip.py --port COM7 192.168.50.1 192.168.50.3
```

Behavior and caveats:

- The firmware validates the new addresses (same subnet, unique addresses, valid mask). Invalid values return `0xE5` and nothing is written.
- Changing host-side addresses (host IP, device IP or mask) replies first, then detaches/re-attaches the host-facing USB controller about 500 ms later. The host sees the ACM/ECM functions disappear and come back within roughly one second.
- Changing target-side addresses re-enumerates the target-facing USB controller the same way. Target HID is unavailable for about one second, then reappears; the target re-runs DHCP against the new scope.
- After a host-side change, renew the host's lease if it kept the old one:

```bash
# Linux
sudo dhclient -r enx0123456789ab && sudo dhclient enx0123456789ab

# macOS
sudo ipconfig set en20 DHCP
```

- Each change writes flash. Avoid frequent changes in automated loops.
- **Authority (2026-12-09, revision 4 / "M2"):** address changes over BLE are
  accepted from an **owner** link — one that paired with the long-term code —
  because pairing already proved the peer knows the code. No unlock step. CH9329
  `0x26` and BLE-ETH `SET_ECM_IP` / `SET_DEFAULT` therefore succeed from the
  owner's phone. A **guest** link (paired with a one-time invite) is refused with
  `0xE7` (`BLE_ETH_STATUS_DENIED` for BLE-ETH). Read commands (`0x27`,
  `GET_ECM_IP`, `GET_DEFAULT`) are unaffected and work on both:
  [ble-owner-authority-plan-m2-guest-isolation.md](ble-owner-authority-plan-m2-guest-isolation.md).

### 2.6 Firmware-Side Parameters

| Parameter | Location | Runtime-configurable? |
| --- | --- | --- |
| Host/target IPs, firmware IPs, subnet | Dual flash pages `0x0806B000` / `0x0806C000`; defaults in `APP/include/ecm_ip_config.h` | Yes (`0x26` / `0x22`) |
| DHCP lease / DNS | `APP/ecm_bridge.c` | No, compile-time constants |
| Firmware MACs | `APP/ecm_bridge.c` | No, compile-time constants |
| Active USB work mode | Flash page `0x0806F000`; compiled default from `build/makefile` | Yes (`0x30`), effective after reset |

## 3. BLE-ETH TCP Tunnel

### 3.1 Topology and GATT

```
Host (BLE central) ──BLE──> KeyMod ──target-side CDC ECM──> Target
```

- BLE service: `00000001-e3ec-4c1b-96b1-29195b8d5096` (shared 128-bit family; legacy `0000fff0-0000-1000-8000-00805f9b34fb` still exposed during the compatibility window — see `docs/ble-gatt-uuid-migration-plan.md`)
- Device → host notifications: `00000002-e3ec-4c1b-96b1-29195b8d5096` (legacy `0000fff1-...`); host → device writes: `00000003-e3ec-4c1b-96b1-29195b8d5096` (legacy `0000fff2-...`)
- Device name matching: `KeyMod`, `KVM-GO`, `Openterface` (case-insensitive), with service UUID fallback
- The `CONNECT (0x10)` target IP can be any address reachable on either side of the bridge. The firmware returns success only after ARP and the TCP three-way handshake complete.

### 3.2 Temporary Connection (No Flash Write)

```bash
# Start a local proxy and launch SSH. Omit --target to read the target host
# from the device's current ECM configuration.
python3 tools/ssh_through_ble_eth.py --device-name KeyMod --user <user>

# Explicit target
python3 tools/ssh_through_ble_eth.py --device-name KeyMod --target 192.168.20.2 --target-port 22 --user <user>

# Proxy only, for ssh/scp/nc
python3 tools/ssh_through_ble_eth.py --device-name KeyMod --proxy-only --local-port 18048
ssh -p 18048 <user>@127.0.0.1
```

Common options:

| Option | Default | Description |
| --- | --- | --- |
| `--device-name` | `KVM-GO` | Scan by BLE name; pass `KeyMod` explicitly for KeyMod |
| `--ble-addr` | none | Use a specific BLE address and skip name scanning |
| `--target` | read from device | Tunnel target IP; defaults to the device's configured target host |
| `--target-port` | `22` | Tunnel target port |
| `--local-port` | `18048` | Local proxy port |
| `--data-ack-policy` | `feature` | Enable strict DATA ACK only when the firmware advertises support |

Opening a tunnel directly from Python:

```python
import asyncio, sys
sys.path.insert(0, ".")
from tools.ble_eth_tunnel import BleEthClient

async def main():
    client = BleEthClient(device_name="KeyMod")
    await client.connect()

    # Read the target host from the device's ECM configuration
    cfg = await client.get_ecm_ip()
    target = cfg["target_host"]

    conn_id = await client.open_tunnel(target, 22, timeout=10)
    print(await client.recv_data(conn_id, timeout=10))  # SSH banner
    await client.close_tunnel(conn_id)
    await client.disconnect()

asyncio.run(main())
```

### 3.3 Configuring the Default Target (Persistent + Auto-Connect)

The firmware can store a default target IP/port in a dedicated Flash page and configure it at runtime through the BLE-ETH protocol:

| Command | Value | Request payload | Response payload |
| --- | --- | --- | --- |
| `SET_DEFAULT` | `0x20` | `[IP 4 bytes][Port 2 bytes, big-endian]` | `0xA0 [status]` |
| `GET_DEFAULT` | `0x21` | none | `0xA1 [IP 4][Port 2 big-endian][enabled 1]` |

Behavior:

- The record is stored in Flash page `0x0806E000` (reserved by the linker, see [HAL/Link.ld:28-32](../HAL/Link.ld)), survives power loss, and is independent of the ECM IP and USB mode records.
- After a successful `SET_DEFAULT`, `enabled = 1`. On every subsequent **BLE link establishment**, the firmware automatically opens a TCP connection to that target (ARP → SYN).
- If never configured, the compile-time fallback is `192.168.11.2:22` with `enabled = 0`, so no automatic connection occurs. This fallback predates the factory `192.168.20.x` subnet; always set it explicitly to your actual target.

Write/read example (there is no standalone CLI yet; use the Python library):

```python
import asyncio, sys
sys.path.insert(0, ".")
from tools.ble_eth_tunnel import BleEthClient

async def main():
    client = BleEthClient(device_name="KeyMod")
    await client.connect()

    ok = await client.set_default_target("192.168.20.2", 22)
    print("SET_DEFAULT:", ok)                      # True means written to Flash
    print("GET_DEFAULT:", await client.get_default_target())
    # => {'ip': '192.168.20.2', 'port': 22, 'enabled': True}

    await client.disconnect()

asyncio.run(main())
```

Disabling auto-connect:

- The protocol has no dedicated "disable" command yet; `DefaultTargetConfig_Disable()` is not exposed through BLE-ETH.
- A full chip erase / reflash clears the page, or you can modify the firmware to call `DefaultTargetConfig_Disable()` at an appropriate point.
- Do not use `SET_DEFAULT 0.0.0.0:0` as a substitute: it still sets `enabled = 1`; the auto-connect just fails.

## 4. Troubleshooting

| Symptom | Likely cause | Fix |
| --- | --- | --- |
| Host does not see a new NIC | Windows does not bind CDC ECM; or the image has no host ECM | Use macOS/Linux; confirm mode 4/7; check Device Manager |
| NIC exists but gets no IP | System did not start DHCP, or DHCP failed | Configure a static address as in 2.3 |
| Host kept the old subnet after a config change | DHCP lease was not renewed | Release/renew the lease (see 2.5) |
| `arp` shows no firmware IP | Host/target ports swapped; subnet mismatch; mode not active | Plug host into the host port and target into the target port; re-enumerate after reboot |
| Firmware IP does not answer ping | Old firmware or wrong subnet | Current firmware answers ICMP for configured IPs; confirm the address |
| Target not reachable over TCP although firmware pings | `ping .2` is answered by the firmware, not the target OS | Check the target's own NIC/IP and service; use `nc` to the target port |
| `SET_ECM_IP` returns `0xE5` | Addresses are invalid (different subnets, duplicates, bad mask) | Fix the address set; see 2.5 |
| `SET_ECM_IP` returns `0xE9`/`0xEA`/`0xEB` | Flash erase/program/verify failed | Retry; if persistent, inspect the flash pages |
| USB functions disappear for ~1 s after a change | Expected re-enumeration | Wait for the device to come back; no replug needed |
| BLE-ETH `CONNECT` returns `0xE1` | Target IP unreachable / target side has no IP / ARP timeout | Confirm the target ECM NIC has an address; check `--target` |
| BLE-ETH returns `0xE7` | Tunnel slots are full | Close old sessions or wait for timeout reclamation |
| BLE device not discovered | Not advertising / name mismatch | Pass `--device-name KeyMod` or `--ble-addr`; check power |
| `SET_DEFAULT` times out | BLE writes not reaching the protocol parser | Confirm writes go to the resolved write characteristic (128-bit 00000003-… preferred, legacy `0xFFF2` fallback); retry or capture frames with `--trace-frames` |

## 5. Minimal Acceptance Checklist

1. Plug the host and target into the two USB ports of the KeyMod.
2. The two NICs get `192.168.20.1` / `192.168.20.2` respectively (or static addresses are configured correctly).
3. `arp -an | grep 192.168.20.3` returns an entry, and `ping 192.168.20.3` succeeds.
4. `nc -vz 192.168.20.2 22` succeeds (or use your actual service port).
5. `python3 tools/ble_ecm_ip.py --name KeyMod get` shows the expected addresses.
6. For BLE: `python3 tools/ssh_through_ble_eth.py --test-banner --device-name KeyMod` reads the SSH banner.
