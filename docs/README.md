# Firmware documentation

Index for the KeyMod / KVM-GO firmware docs. **English is the documentation
language**: every document in this folder is written in English. The set that was
translated from earlier Chinese drafts is recorded in §6.

Start with the document that matches your job, not with the folder listing.

---

## 1. Read this first

| If you want to… | Read |
|---|---|
| build and flash the firmware | [build-and-flash-guide.md](build-and-flash-guide.md), then [build-flash-cycle.md](build-flash-cycle.md) |
| understand the USB device the firmware presents | [controllable-usb-endpoint-modes.md](controllable-usb-endpoint-modes.md) |
| understand how the NCM bridge works end to end (two ports, data path, interrupts) | [ncm-architecture.md](ncm-architecture.md) |
| choose between the ECM (mode 7) and NCM (mode 8) bridges | [cdc-ecm-vs-cdc-ncm.md](cdc-ecm-vs-cdc-ncm.md) |
| work on the NCM side channel (DHCP, DNS, portal) | [ncm-bridge.md](ncm-bridge.md) |
| reach files from the target PC | [portal-and-file-access.md](portal-and-file-access.md) |
| check whether the dongle works on another OS, or whether a value is OS-bound | [cross-os-portability.md](cross-os-portability.md) |
| touch the CH9329 / HID path | [ch9329-communication-protocol.md](ch9329-communication-protocol.md), [ch9329-mouse-extension.md](ch9329-mouse-extension.md) |
| work on BLE (tunnel, pairing, OTA) | [ble-eth-protocol.md](ble-eth-protocol.md), [ble-pairing-design.md](ble-pairing-design.md) |
| understand or debug the TCP receive window (throughput, `0x16 push_fail`, `0x19`) | [ble-eth-receive-window.md](ble-eth-receive-window.md), then [ble-tx-timing-stats.md](ble-tx-timing-stats.md) |
| know whether a fix is already in the tree | §4, *Fix records* |
| verify the BLE-ETH and NCM paths after a change, or on a new bench | [../tests/regression/README.md](../tests/regression/README.md) |

Two documents are **canonical** and supersede a pile of older notes:
`ncm-bridge.md` (firmware side of the network link) and
`portal-and-file-access.md` (host services and the zero-install contract).
Everything they replace is still in the tree, marked *Superseded*, for history.
`ncm-architecture.md` sits above both on the NCM side: read it first for the
architecture, the data path and the interrupt model, then follow it down.

---

## 2. Conventions

* **One document per subsystem per question.** Behaviour goes in a reference,
  a session's investigation goes in a dated record. Do not grow a record into a
  reference; write the reference and link back.
* **Status** is declared in the first lines of each document:
  *Canonical* · *Design* · *Reference* · *Plan* · *Record* · *Superseded*.
* **Names**: lowercase with hyphens (`ncm-bridge.md`). Underscore/uppercase
  names are older files kept for link stability.
* **Dates** in records are `YYYY-MM-DD` and the firmware commit is quoted, so a
  claim can be re-checked with `git show`.
* **Verified on hardware** statements must name the firmware commit, the host
  OS and the target OS. Untested proposals belong in a *Plan*.

---

## 3. Build, flash, release

| Document | Status | Covers |
|---|---|---|
| [build-and-flash-guide.md](build-and-flash-guide.md) | Reference | toolchain, `make` flags, WCHISPStudio/MRS flashing, verification |
| [build-flash-cycle.md](build-flash-cycle.md) | Reference | scripted build → ISP → flash loop over the control board UART |
| [build-on-mac.md](build-on-mac.md) | Reference | macOS/Linux toolchain notes, xpack wrapper quirks, the control-board flash sequence on macOS, size-reporting traps |
| [software-isp-entry-design.md](software-isp-entry-design.md) | Design | entering the bootloader without touching the BOOT pin |
| [keymod-firmware-update-guide.md](keymod-firmware-update-guide.md) | Guide | end-user update procedure |
| [KEYMOD_PLUS_BETA_NOTICE.md](KEYMOD_PLUS_BETA_NOTICE.md) | Notice | beta firmware caveats for KeyMod Plus |

The repository root also carries `BUILD_README.md` and `TOOLCHAIN_GUIDE.md`
for the WCH MounRiver Studio flow.

---

## 4. Firmware internals

### USB device model

| Document | Status | Covers |
|---|---|---|
| [controllable-usb-endpoint-modes.md](controllable-usb-endpoint-modes.md) | Design | mode model (build-time and runtime profiles), endpoint policy, verification matrix |
| [cdc-ecm-vs-cdc-ncm.md](cdc-ecm-vs-cdc-ncm.md) | Design | ECM vs NCM: OS compatibility, mode 7/mode 8 endpoint comparison, runtime switching feasibility |
| [cross-os-portability.md](cross-os-portability.md) | Reference | driver matching keys per OS, what was OS-biased and fixed, what is still hardcoded, verified host/target matrix |
| [usb-endpoint-map-mode7.md](usb-endpoint-map-mode7.md) | Reference | Mode 7 endpoint map: HID + host ACM + host ECM + target ECM |
| [usb-endpoint-map-mode8.md](usb-endpoint-map-mode8.md) | Reference | Mode 8 endpoint map: HID + CDC-NCM on both ports (endpoints, descriptors, buffers) |
| [usb-endpoint-map-mode9.md](usb-endpoint-map-mode9.md) | Reference | Mode 9 endpoint map: HID + host CDC-ACM + CDC-NCM bridge |
| [acm-ncm-combo-plan.md](acm-ncm-combo-plan.md) | Plan | Mode 9 ACM+NCM combination plan (M1 implemented; kvmgo/keymod-plus default) |
| [usb-firmware-industrial-grade-optimization.md](usb-firmware-industrial-grade-optimization.md) | Plan | robustness backlog for the USB stack |
| [internal-memory-usage.md](internal-memory-usage.md) | Reference | RAM/flash budget per build configuration |

### Network side channel

| Document | Status | Covers |
|---|---|---|
| **[ncm-architecture.md](ncm-architecture.md)** | **Reference** | entry point: the two controllers, frame-to-NTB data path, identity/addresses, interrupt model and priority split, memory cost, limits |
| **[ncm-bridge.md](ncm-bridge.md)** | **Canonical** | address plan, data path, DHCP options, one-shot DNS greeting, diagnostics, limits |
| [ncm-tmos-scheduling.md](ncm-tmos-scheduling.md) | Reference | how the bridge and the BLE stack share the main loop, why loss appears with the radio on, fix options |
| **[portal-and-file-access.md](portal-and-file-access.md)** | **Canonical** | host services (nginx/dnsmasq/file manager/wsdd), WebDAV, SMB, zero-install contract |
| [cdc-ncm-implementation-plan.md](cdc-ncm-implementation-plan.md) | Superseded | original CDC-NCM port plan (descriptor, NTB, memory budget) |
| [ncm-descriptor-debug.md](ncm-descriptor-debug.md) | Superseded | NCM descriptor subtype, `GET_NTB_PARAMETERS`, MAC string fixes |
| [openterface-ncm-troubleshooting-2026-11-24.md](openterface-ncm-troubleshooting-2026-11-24.md) | Record | Windows bring-up session (Code 10, host-port descriptor) |
| [ecm-bridge-dhcp.md](ecm-bridge-dhcp.md) | Superseded | ECM predecessor; DHCP/ARP description still matches the NCM path |
| [ecm-ip-config-design.md](ecm-ip-config-design.md) | Design | flash layout, validation and migration of the IP config record |
| [FIRMWARE_DHCP_DEBUG_GUIDE.md](FIRMWARE_DHCP_DEBUG_GUIDE.md) | Superseded | field debugging recipes for the DHCP server |
| [target-host-file-access.md](target-host-file-access.md) | Superseded | HTTP + WebDAV + discovery notes for the target |
| [portal-host-served-page.md](portal-host-served-page.md) | Superseded | first write-up of the host-served portal page |

### HID, CH9329 and the target port

| Document | Status | Covers |
|---|---|---|
| [ch9329-communication-protocol.md](ch9329-communication-protocol.md) | Reference | frame format, command map, status codes, project extensions, `0x81` status push |
| [ch9329-mouse-extension.md](ch9329-mouse-extension.md) | Reference | Button 4/5 and horizontal pan (AC Pan) inside `0x04`/`0x05` frames: capability bit, HID descriptors, compatibility matrix |
| [CH9329_EP3_FIX_SUMMARY.md](CH9329_EP3_FIX_SUMMARY.md) | Record | EP3 enable fix |
| [bugfix-ch9329-command-response-failure.md](bugfix-ch9329-command-response-failure.md) | Record | missing command responses |
| [SET_COMMAND_TIMING_FIX.md](SET_COMMAND_TIMING_FIX.md) | Record | `SET` command timing |
| [HID_QUEUE_RELIABILITY_FIX.md](HID_QUEUE_RELIABILITY_FIX.md) | Record | queue redesign for reliable HID delivery |
| [h2t-ep2-double-buffer-fix.md](h2t-ep2-double-buffer-fix.md) | Record | host→target audio EP2 double buffer |
| [t2h-ep4-double-buffer-fix.md](t2h-ep4-double-buffer-fix.md) | Record | target→host audio EP4 double buffer |
| [serial_performance_test.md](serial_performance_test.md) | Record | CH9329 serial throughput measurements |

### BLE

| Document | Status | Covers |
|---|---|---|
| [ble-eth-protocol.md](ble-eth-protocol.md) | Reference | BLE-to-Ethernet tunnel protocol |
| [ble-eth-receive-window.md](ble-eth-receive-window.md) | Reference | receive-window pricing tables (free chunks → advertised bytes, per segment size) |
| [ble-eth-ssh-usage.md](ble-eth-ssh-usage.md) | Guide | running SSH over the tunnel |
| [ble-eth-tunnel-examples.md](ble-eth-tunnel-examples.md) | Guide | worked tunnel examples |
| [ble-eth-transport-plan.md](ble-eth-transport-plan.md) | Plan | transport improvements |
| [ble-eth-changelog-2026-11-25-pipeline-flowcontrol.md](ble-eth-changelog-2026-11-25-pipeline-flowcontrol.md) | Record | pipelined sends, download flow control, idempotent retransmits |
| [ble-eth-changelog-2026-11-27-mss-window.md](ble-eth-changelog-2026-11-27-mss-window.md) | Record | MSS option on the SYN, segment-aware receive window |
| [ble-eth-changelog-2026-11-27-uplink-mss.md](ble-eth-changelog-2026-11-27-uplink-mss.md) | Record | Target's MSS on the upload, silent segment drop, MSS-priced window |
| [ble-eth-tunnel-test-report-2026-11-24.md](ble-eth-tunnel-test-report-2026-11-24.md) | Record | tunnel test report and fixes |
| [ble-ip-tunnel-design.md](ble-ip-tunnel-design.md) | Design | generic IP-over-BLE tunnel |
| [ble-pairing-design.md](ble-pairing-design.md) | Design | pairing and security model |
| [ble-pairing-security-user-guide.md](ble-pairing-security-user-guide.md) | Guide | pairing code from the user's side |
| [ble-ota-design.md](ble-ota-design.md) | Design | BLE OTA update |
| [ble-gatt-uuid-migration-plan.md](ble-gatt-uuid-migration-plan.md) | Plan | one shared 128-bit GATT UUID family for all BLE products, dual-service transition, host constant centralisation |
| [BLE_ADV_PARAM_0x19_COMMAND_SPECIFICATION.md](BLE_ADV_PARAM_0x19_COMMAND_SPECIFICATION.md) | Reference | advertising-parameter command `0x19` |

### Performance, memory and stability

| Document | Status | Covers |
|---|---|---|
| [queue-performance-optimization-plan.md](queue-performance-optimization-plan.md) | Plan | queue send-path optimisation and expected gains |
| [STABILITY_FIX_PLAN.md](STABILITY_FIX_PLAN.md) | Plan | stability workstream |
| [usb-serial-recovery-issue.md](usb-serial-recovery-issue.md) | Analysis | serial recovery failure and fix checklist |

---

## 5. Record: fixes verified on hardware

These are dated investigations. Read them for *how a symptom was diagnosed*,
not for current behaviour — the canonical doc wins if they disagree.

| Document | Date | Subject |
|---|---|---|
| [openterface-ncm-troubleshooting-2026-11-24.md](openterface-ncm-troubleshooting-2026-11-24.md) | 2026-11-24 | NCM bring-up on Windows (Code 10, truncated host descriptor) |
| [ncm-macos-enumeration-fix.md](ncm-macos-enumeration-fix.md) | 2026-11-26 | macOS created no NCM interface (`bInterfaceProtocol`, functional descriptor, request codes) |
| [ble-eth-tunnel-test-report-2026-11-24.md](ble-eth-tunnel-test-report-2026-11-24.md) | 2026-11-24 | BLE tunnel throughput and reliability |
| [ble-eth-changelog-2026-11-25-pipeline-flowcontrol.md](ble-eth-changelog-2026-11-25-pipeline-flowcontrol.md) | 2026-11-25 | pipeline + flow control changes |
| [ble-eth-changelog-2026-11-27-mss-window.md](ble-eth-changelog-2026-11-27-mss-window.md) | 2026-11-27 | MSS 1460 + segment-aware window (download 15.3 s → 0.93 s) |
| [ble-eth-changelog-2026-11-27-uplink-mss.md](ble-eth-changelog-2026-11-27-uplink-mss.md) | 2026-11-27 | upload at the peer's MSS (1476 B: 1072 B / 5.2 s → 0.24 s), no silent drop |
| [target-usb-error-71-fix.md](target-usb-error-71-fix.md) | — | target suspend/resume `error -71` |
| [target-usb-host-esp32-flash.md](target-usb-host-esp32-flash.md) | — | flashing an ESP32 through the target port |

The NCM commits worth knowing by name: `d00646c` (NCSI QNAME length),
`e1566da` (one-shot greeting), `5b3aff4` (no gateway + DHCP before discovery
relay), `35e358c` / `d228068` (portal UI: clickable icons, `no-store`).

---

## 6. Translations

The documents below were originally written in Chinese and were translated on
2026-11-26. Identifiers, addresses, command bytes, tables and hex values were kept
verbatim; only the prose changed. Nothing else in the folder is in another
language, so no document needs a translation to be read.

| Document | Subject | Translation notes |
|---|---|---|
| [ble-ip-tunnel-design.md](ble-ip-tunnel-design.md) | generic IP-over-BLE tunnel | design rejected in §11; kept for the reasoning |
| [ble-pairing-design.md](ble-pairing-design.md) | pairing and security model | M1/M2/M3 status as of 2026-11-10 |
| [ble-ota-design.md](ble-ota-design.md) | BLE OTA update | route A adopted; M0 not started |
| [BLE_ADV_PARAM_0x19_COMMAND_SPECIFICATION.md](BLE_ADV_PARAM_0x19_COMMAND_SPECIFICATION.md) | advertising-parameter command `0x19` | all command codes and checksums reproduced exactly |
| [usb-endpoint-map-mode7.md](usb-endpoint-map-mode7.md) | endpoint map (mode 7) | tables are authoritative; endpoint/pin values unchanged |
| [ecm-ip-config-design.md](ecm-ip-config-design.md) | IP config flash record | struct layout and command codes unchanged |
| [FIRMWARE_DHCP_DEBUG_GUIDE.md](FIRMWARE_DHCP_DEBUG_GUIDE.md) | DHCP debugging recipes | superseded by [ncm-bridge.md](ncm-bridge.md) §4 and §10 |
| [STABILITY_FIX_PLAN.md](STABILITY_FIX_PLAN.md) | stability workstream | build sizes and test IDs unchanged |
| [bugfix-ch9329-command-response-failure.md](bugfix-ch9329-command-response-failure.md) | missing command responses | commit hashes unchanged |

When editing one of these, edit the English text directly; do not reintroduce a
parallel translation.

`usb-endpoint-map-mode8.md` was translated first and then **re-derived from the
firmware source** on 2026-11-26: the endpoint tables, descriptor lengths, buffer
layout and notification state machines now describe the implementation, not the
original draft. Treat it as a source-derived reference; the translation note no
longer applies to it.

---

## 7. Adding a document

1. Pick the section above; if none fits, the split is wrong — fix the split
   first.
2. Write the reference, not another record, unless the value is the
   investigation itself.
3. Put the status line and the verification date/commit at the top.
4. Link it from this index **and** from the nearest canonical document.
5. If it replaces something, add a one-line banner to the old file pointing
   here instead of deleting it — links from issues and commits must keep
   resolving.
