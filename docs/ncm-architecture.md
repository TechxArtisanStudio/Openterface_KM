# CDC-NCM bridge — architecture and execution model

Status: **Reference** — the entry point for NCM. Start here, then follow the
links: what the link *does* with the frames (DHCP, the one-shot DNS greeting,
the portal, forwarding rules) is [ncm-bridge.md](ncm-bridge.md); which endpoint
sits in which buffer behind which descriptor is
[usb-endpoint-map-mode8.md](usb-endpoint-map-mode8.md); how the bridge and the
BLE stack share the main loop is [ncm-tmos-scheduling.md](ncm-tmos-scheduling.md).

Applies to: `USB_WORK_MODE=hid_ncm_bridge` (mode 8), `BOARD_VERSION=3`
products (`keymod-plus`, `keymod-plus-beta`, `keymod-mini`). `kvmgo` and
`minikvm` build mode 6 and carry no NCM interface.

Describes: firmware tree at `977b042` (2026-12-14).
Link behaviour verified on hardware at `bcb4395` (2026-11-27), KeyMod Plus beta
plus a Windows 11 target, as recorded in [ncm-bridge.md](ncm-bridge.md).
**The interrupt model in §5 changed on 2026-12-14 (`f4e1536`) and is not yet
bench-verified** — see §5.4.

---

## 1. What mode 8 is, and why it exists

The CH32V208 has two independent USB device controllers, and mode 8 puts a
CDC-NCM function on **both** of them. The dongle is therefore not a keyboard
with a network side channel; it is a two-port Ethernet bridge that also carries
HID.

| Port | Controller | Peer | Interfaces |
|---|---|---|---|
| host port | USBLIB (512 B PMA) | the operator's machine | CDC-NCM only |
| target port | USBFS (SRAM DMA) | the machine being controlled | 4 × HID + CDC-NCM |

The reason is driver availability, not preference: Windows ships an in-box NCM
driver (`UsbNcm.sys`) and no ECM one, so a Windows peer on either port needs
NCM. Mode 7 is the ECM composition of the same idea and is still selectable with
`./build.sh --ecm`; [cdc-ecm-vs-cdc-ncm.md](cdc-ecm-vs-cdc-ncm.md) compares them
and explains why both survive.

```
 operator ──USB──► [USBLIB]  NCM: EP3 OUT / EP4 IN bulk, EP5 IN notify
                     │
              frame routing (ncm_bridge.c)
                     │
   target  ──USB──► [USBFS]   NCM: EP5 OUT / EP7 IN bulk, EP6 IN notify
                              HID: EP1..EP4 IN interrupt
```

NCM is the KeyMod default since 2026-11-28: `./build.sh keymod-plus` builds
mode 8 with no flags, `--ecm` builds the other transport.

---

## 2. Data path

### 2.1 One frame, end to end

A frame arriving on either port follows the same four stages; only the endpoint
names differ.

```
 bulk OUT (64 B)  ──►  reassembly buffer  ──►  NCM_ParseNtb()  ──►  frame handler
 EP5 OUT (target)      s_target_rx_buf[2048]      one datagram      handle_target_frame()
 EP3 OUT (host)        s_host_rx_buf[2048]        per NTB           handle_host_frame()
                                                                          │
                                    ┌─────────────────────────────────────┤
                                    ▼                                     ▼
                          local answer (DHCP/ARP/ICMP/DNS)      forward to the other port
                                                                          │
                                             NTB build ──► 2-deep queue ──► 64 B chunks
                                             s_*_ntb_tx[2048]  NCM_Frame_t   ZLP if exact multiple
```

### 2.2 The NTB container

NTB-16, 2048 bytes maximum, **12-byte** header (`"NCMH"`, `wHeaderLength`,
`wSequence`, `wBlockLength`, `wNdpIndex`), then an NDP at `wNdpIndex` holding
one `(index, length)` pair. Frames below 60 bytes are zero-padded and the
datagram length covers the padding.

`NCM_NDP_MAX_DATAGRAMS` is 4 but `NCM_BuildNtb()` always emits **one** datagram,
so the effective limit today is one Ethernet frame per NTB. That is why a
1514-byte frame becomes ~1530 bytes on the wire and 24 USB packets.

The receive side validates the header before trusting anything: the first chunk
of a transfer must carry `"NCMH"` and a `wBlockLength` between 12 and 2048, or
the whole transfer is dropped silently — no counter, nothing sent to the peer.
A malformed NTB is therefore indistinguishable from a peer that never sent one.

### 2.3 Transmit

* one frame per NTB, from a 2-deep FIFO of 1514-byte frames
  (`NCM_BRIDGE_QUEUE_DEPTH`, `NCM_BRIDGE_MTU_FRAME_SIZE`);
* the NTB is built into `s_target_ntb_tx` / `s_host_ntb_tx`, 2048 B each;
* both controllers stream it in 64-byte chunks (`NCM_BRIDGE_USBFS_PACKET_SIZE`,
  `NCM_BRIDGE_HOST_PACKET_SIZE`); USBFS uses `DEF_UEP_CPY_LOAD` because the DMA
  reads asynchronously;
* a length that is an exact multiple of 64 is followed by a **ZLP**, or the peer
  keeps waiting for the rest of the transfer and the NTB never retires;
* a full queue **drops** the frame. The callers for ARP, ICMP and DHCP do not
  retry, so a burst that overflows the queue is lost, not delayed.

### 2.4 Order matters, and it is not symmetric

The target side answers DHCP before relaying broadcasts; the host side relays
first. A `DHCPDISCOVER` is an IPv4 broadcast, so relaying before the local
server runs consumes it and the peer falls back to `169.254.x.x`. The target
side was fixed in `5b3aff4`, the host side in `0a8e4c1`. The full step tables
are in [usb-endpoint-map-mode8.md](usb-endpoint-map-mode8.md) §6.

---

## 3. Identity and addressing

| Role | Default address | Notes |
|---|---|---|
| host-side peer (operator) | `192.168.20.1/24` | configured by the operator, not by us |
| host-side firmware | `192.168.20.3` | answers ARP/DHCP on the host port |
| target-side peer (target PC) | `192.168.20.2` | handed out by our DHCP server |
| target-side firmware | `192.168.20.5` | answers ARP/DHCP on the target port |

Stored in the `ecm_ip_config` flash record and editable at runtime
([ecm-ip-config-design.md](ecm-ip-config-design.md)). Neither side gets a
default gateway — there is nothing to route to, and a gateway would make the peer
try to send its whole table into a link that forwards nothing
([ncm-bridge.md](ncm-bridge.md) §4).

The two DHCP servers do **not** hand out the same lease, on purpose:

| Port | Lease | Why |
|---|---|---|
| target (peer = target PC) | **300 s** | the lease carries the DNS hint, so a firmware or policy change must be able to reach the target again within minutes |
| host (peer = operator) | **3600 s** | the operator's machine is not a transient guest and there is no greeting to refresh |

Each NIC advertises a UID-derived `02:xx:xx:xx:xx:01` in its `iMACAddress`
string, and the peer adopts it as *its own* interface MAC. Frames the firmware
injects carry `…0x32` towards the host port and `…0x33` towards the target port
(`APP/mac_uid.c`). Those two must not collide, or the peer filters our frames as
loopback.

---

## 4. Where the code lives

| File | Role |
|---|---|
| `APP/include/usb_work_mode.h` | mode 8 definition, `USB_WORK_MODE_COMPILES_BRIDGE_NCM` |
| `APP/usbd_desc.c` | target-port descriptors, `USBFS_RuntimeNcmBlock` (93 B) |
| `APP/ch32v20x_usbfs_device.c` | target-port endpoints, NCM class requests, EP5 OUT dispatch, MS OS descriptors |
| `APP/USBLIB/CONFIG/usb_desc.c` | host-port descriptors |
| `APP/USBLIB/CONFIG/usb_prop.c` | host-port endpoint setup, PMA addresses |
| `APP/USBLIB/CONFIG/usb_endp.c` | EP3 OUT → `NCM_Bridge_HostRxPacket`, EP4 IN → `NCM_Bridge_Poll` |
| `APP/ncm_bridge.c` | NTB build/parse, both frame handlers, both notification machines, TX streaming |
| `APP/ble_eth_protocol.c` | the BLE-Ethernet tunnel the bridge hands frames to |

---

## 5. Execution model

There is no RTOS. Everything runs in one of three places: an ISR, the TMOS
dispatch inside the main loop, or the main loop itself.

### 5.1 The loop

`Main_Circulation()` (`APP/peripheral_main.c`) pumps `TMOS_SystemProcess()` at
its tail, which is where GATT write callbacks — and therefore every CH9329
frame from BLE — are dispatched. The bridge is polled once per pass
(`NCM_Bridge_Poll()`). At 8 000 USB interrupts/s the main context is chopped
into slices of roughly 120 µs, so one pass is short but not atomic
([ncm-tmos-scheduling.md](ncm-tmos-scheduling.md)).

The BLE stack ticks at 1600 Hz (0.625 ms) and the connection interval is 15 ms
with slave latency 0 (`DEFAULT_DESIRED_MIN/MAX_CONN_INTERVAL = 12`), so the
stack cannot skip an event: **15 ms is a hard floor** on how often input
reports can leave the radio.

Do not expect a shorter interval to help. `peripheral.c` records the
measurement: a 12.5–15 ms range was tried and macOS did not shorten the
interval, so the single 15 ms value that both hosts accept is kept.

### 5.2 Interrupt priorities

Programmed in three places, all under `NVIC_PriorityGroup_1` (1 bit preemption,
2 bits sub) which yields exactly **two** preemption levels:

| Source | IRQ | Level | Set in |
|---|---|---|---|
| BLE radio (BB, LLE) | 63, 64 | **0** (reset value) | `HAL/MCU.c` — `NVIC_EnableIRQ` only |
| USBFS — target port | 59 | **1**, sub 0 | `USBFS_Device_Init()`, `ch32v20x_usbfs_device.c` |
| USBD — host port | 36 (`USB_LP_CAN1_RX0`) | **1**, sub 0 | `USB_LP_CAN1_RX0_IRQHandler` setup, `hw_config.c` |
| 1 ms tick / RGB | TIM2 | **1**, sub 0 | `Systick_Init()`, `peripheral_main.c` |

Consequences, in the order they matter:

* **The radio preempts every USB handler.** It never waits for USB work, however
  long that work gets.
* The three level-1 sources do **not** preempt each other: a long USBFS handler
  delays the 1 ms tick, and vice versa. Their ISR times add.
* Nesting is enabled in the startup code (`SRC/Startup/startup_ch32v20x_D8W.S`
  writes `CSR 0x804 = 0x3`: hardware stacking + nesting), so level 0 really does
  interrupt level 1 mid-handler.

### 5.3 What actually runs in the ISRs

This is the part that is easy to get wrong, because the bridge is not confined
to the main loop:

| Context | Work |
|---|---|
| `USBFS_IRQHandler` (level 1) | EP0 enumeration; EP1..EP4 IN completion; **EP5 OUT → `NCM_Bridge_TargetRxDone()` — reassembly plus a full NTB parse and frame routing, inline**; EP6/EP7 completion |
| `USB_LP_CAN1_RX0_IRQHandler` (level 1) | EP3 OUT → `NCM_Bridge_HostRxPacket()` (same reassembly + parse); EP4 IN → `NCM_Bridge_Poll()` |
| main loop | `NCM_Bridge_Poll()`, TMOS dispatch, HID queue flush |

`NCM_Bridge_Poll()` is therefore called from both an ISR and the main loop. It
carries a one-byte test-and-set guard (`s_poll_busy`) claimed with interrupts
masked for two instructions: without it, an EP4 completion landing inside
`host_tx_feed()` would see a not-yet-advanced offset and queue the same chunk
twice, which the peer sees as a duplicated Ethernet frame. The loser of the race
skips work the winner is doing, so a non-zero skip counter is not a fault.

### 5.4 Why the USBFS handler had to become preemptible

Before `f4e1536`, USBFS sat at level 0 next to the radio. The target-side NTB
parse above is the longest thing at that level, and a host that is chatting —
mDNS, ARP, DHCP, SSDP — hits it continuously. A radio event arriving inside it
waited for the whole parse, and if the wait crossed a connection-event window
the event was missed outright: one lost 15 ms interval, felt as a stutter in
mouse and trackpad movement.

Moving USBFS to level 1 fixes that, but it was not safe until the same commit
fixed a latent bug in `USBFS_IRQHandler`: it acknowledged `INT_FG` at the *tail*
of the branch it had serviced, and `INT_FG` is write-one-to-clear. A transfer
completing inside the handler had its flag cleared by that trailing write
without ever being processed — the endpoint stayed in `USBFS_Endp_Busy`, was
never re-armed, and that HID endpoint went silent permanently. At level 0
nothing preempted the handler, so the window was only as wide as the code
between the last endpoint re-arm and the clear; making it preemptible turned the
bug from theoretical to fatal (keyboard and mouse both dead, NCM and BLE still
fine). Each branch now claims its own flag on entry, so an event arriving
mid-handler stays pending and the controller re-enters on return.

Both changes are in `977b042` and built clean, but **not yet confirmed on a
bench**. If a build ever shows keyboard and mouse dead while NCM still works,
the first thing to check is the flag-claim order, not the priority.

---

## 6. Memory cost

Mode 8 is the most expensive composition. Sizes from `./build.sh all` at
`977b042`, RAM = `.data + .bss` of a 64 KB region, FLASH of a 440 KB region:

| Product | text | data | bss | RAM | FLASH |
|---|---|---|---|---|---|
| `keymod-plus` | 238 428 | 1 180 | 60 572 | 61 752 B — **94.2 %** | 239 608 B — 53.2 % |
| `keymod-plus-beta` | 238 328 | 1 180 | 60 572 | 61 752 B — **94.2 %** | 239 508 B — 53.2 % |
| `keymod-mini` | 238 328 | 1 180 | 60 572 | 61 752 B — **94.2 %** | 239 508 B — 53.2 % |

94 % is the number to respect: the BLE heap is down to roughly 3.7 KB, so a new
static buffer of a few hundred bytes is enough to fail the link. Two earlier
decisions are what keep it there:

* the target-port EP5/EP7 buffers are **64 bytes**, one packet, not one NTB —
  `dwNtbOutMaxSize = 2048` is a negotiated limit on the NTB the peer may build,
  never a DMA size. Reading it as a buffer size cost 3 968 bytes of `.bss`
  (see [usb-endpoint-map-mode8.md](usb-endpoint-map-mode8.md) §2.3);
* `USB_WORK_MODE_RUNTIME_PROFILES` is pinned to 0 in CI **and** in `build.sh`.
  Set to 1 it compiles every descriptor variant of the mode into the image and
  overflows RAM on every board — including `minikvm`, which is not a bridge mode
  and was the board that actually broke when the NCM code landed (`977b042`).

`docs/internal-memory-usage.md` tracks the budget per configuration.

---

## 7. Build and verify

```sh
./build.sh keymod-plus          # mode 9 (HID + ACM + NCM), static, RUNTIME_PROFILES=0 — default
./build.sh --ncm keymod-plus    # mode 8, NCM only, static — the NCM-only bench image
./build.sh --ecm keymod-plus    # mode 7, CDC-ECM instead
./build.sh all                  # all five products
```

Then, with the device in ISP mode (`4348:55e0`):

```sh
wchisp flash output/openterface-km-firmware-keymod-plus.bin   # expect "Verify OK"
```

Check both ports — a single-port check has hidden every NCM bug so far:

```sh
lsusb -t                              # one NCM function per controller
ip -br addr show | grep 192.168.20    # host side holds .1/24
ip neigh show  | grep 192.168.20      # peer at .2, MAC 02:xx:xx:xx:xx:32
```

On the target, `ipconfig /all` must show an address in `192.168.20.0/24`, an
**empty** default gateway, a 300 s lease, and adapter state `Up` — not
`Media disconnected`, which means the link notifications did not arrive.

Firmware-side counters are read with the `0x33/0x10` diagnostics frame
(`NCM_Bridge_GetHostDiagnostics`, 64 B): `ep3_rx_pkts`, `ntb_sig_ok`,
`ntb_sig_bad`, `ntb_parsed`, `host_frames`, `tx_sent`, `poll_calls`. A rising
`ntb_sig_bad` means the reassembly is out of step with the peer; a rising
`poll_skipped` alone means nothing. Field list and decoding:
[ncm-bridge.md](ncm-bridge.md) §8.

The regression suite that covers this path is `tests/regression/`
([README](../tests/regression/README.md)); `test_ncm_link.py` and
`test_ncm_data.py` exercise the link and the data path.

---

## 8. Limits worth knowing

1. **One datagram per NTB.** `NCM_NDP_MAX_DATAGRAMS` is 4, the builder emits 1.
   Aggregating would cut interrupts per frame but changes the TX accounting in
   both ports at once.
2. **2048-byte NTB ceiling.** Larger transfers are dropped silently (§2.2).
3. **2-deep TX queue.** Overflow drops; nothing retries (§2.3).
4. **No CRC.** `GET_CRC_MODE` answers 0, so a corrupted frame is caught by the
   Ethernet FCS above us or not at all.
5. **Alt 0/1 toggling loses a partial NTB.** The data interface stays "active"
   in both alts by design — hosts toggle quickly and ARP/DHCP must keep flowing
   — but a frame mid-transfer during the toggle is discarded.
6. **The host port's NIC is configured statically** in the current deployment,
   which is why the host-side DHCP-before-relay bug (`0a8e4c1`) went unnoticed
   for so long.
7. **The radio cannot be preempted by anything we control.** Level 0 is the
   stack's; the only lever left on HID latency is how much work we put inside
   the level-1 handlers.

---

## 9. Where to read next

| Question | Document |
|---|---|
| what the link does with a frame (DHCP, DNS greeting, portal, forwarding) | [ncm-bridge.md](ncm-bridge.md) — canonical |
| which endpoint, which buffer, which descriptor byte | [usb-endpoint-map-mode8.md](usb-endpoint-map-mode8.md) |
| how the bridge and the BLE stack share the main loop, and why loss appears with the radio on | [ncm-tmos-scheduling.md](ncm-tmos-scheduling.md) |
| reaching files on the target through this link | [portal-and-file-access.md](portal-and-file-access.md) |
| ECM instead of NCM, and the trade | [cdc-ecm-vs-cdc-ncm.md](cdc-ecm-vs-cdc-ncm.md) |
| the mode model behind mode 8 | [controllable-usb-endpoint-modes.md](controllable-usb-endpoint-modes.md) |
| RAM/flash budget per configuration | [internal-memory-usage.md](internal-memory-usage.md) |
