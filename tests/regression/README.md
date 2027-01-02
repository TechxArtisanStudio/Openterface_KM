# Regression suite: BLE-ETH, USB-CDC-NCM and OTA

Three hardware paths, one bench, one entry point. The suite exists to keep the
2026-11-27 fixes fixed — the MSS the target advertises and the receive window
priced from it — to keep the NCM bridge from regressing while the BLE side is
being changed, and to pin the OTA state machine (header validation, STAGING
receive path, bootloader fallback) that signed updates rely on.

```
python tests/run_regression.py                          # all hardware paths, ~3 min
python tests/run_regression.py --layer ble              # BLE-ETH only
python tests/run_regression.py --layer ncm              # CDC-NCM only
python tests/run_regression.py --layer ota              # OTA protocol over USB CDC
python tests/run_regression.py --with-legacy            # + tests/test_tunnel_full.py
python tests/run_regression.py --list                   # what would run
```

The entry point wraps pytest: it sets `KM_*` from the flags, prints a per-layer
summary, and writes two reports to `tests/logs/` — `regression-<stamp>.md` to
read (§6), `regression-<stamp>.json` to diff. `--report` / `--report-md` put
them elsewhere, `--no-report` keeps the run console-only. pytest directly is
fine too:

```
./.venv/bin/pip install -r tests/requirements.txt
./.venv/bin/python -m pytest tests/regression -m ble -v
./.venv/bin/python -m pytest tests/regression -m formula -q     # no hardware
```

---

## 1. Layers

`formula` needs nothing. Everything else needs the bench: the board on air for
`ble`, the host NCM interface up for `ncm`, the board's host-side ACM port for
`ota` (the fixture skips when the port is absent), and all of them for `all`.

| Layer | File | Tests | What it proves |
|---|---|---|---|
| `formula` | `test_window_tables.py` | 11 | `docs/ble-eth-receive-window.md` Tables A/B/C and `win_for_free_chunks()` agree at every free-chunk count and every segment size the bench has produced. No board, no ssh — runs in CI. |
| `formula` | `test_ncm_link.py` (tail) | 4 | the DHCP lease parsers: an option that *is* present is seen, one that is absent reads as absent, on both the macOS `ipconfig` parser and the Linux NetworkManager (`nmcli`) reader (which also drops the client's `requested_*` echo). Keeps the "no gateway" assertion below from passing vacuously. |
| `formula` | `test_ota_contract.py` | 20 | `APP/include/ota.h` constants equal the host tools' (partition map, 64 B header, CH9329 OTA command bytes, status codes, reply sizes); APP ends where STAGING starts and STAGING stays below the 0x6A000 pair-config page; package round trip + tamper rejection (header CRC, payload CRC32/SHA-512, Ed25519, signed flag, truncation); the committed dev seed is not the release pubkey in `boot/ota_pubkey.h`, and `keycheck` accepts a matching header while rejecting that one. No board, no ssh — runs in CI. |
| `formula` | `test_build_config.py` | 17 | the product table resolves the way the promise says: keymod-plus/-beta default to ACM+NCM (mode 9) and keymod-mini to CDC-NCM (mode 8), `USB_TRANSPORT=ncm` picks mode 8 on keymod-plus, `ecm` selects mode 7/4, keymod-mini refuses `acm-ncm`, kvmgo and minikvm ignore the switch, kvmgo resolves to HID + CDC-ACM + CDC-NCM (mode 9) and minikvm to HID + CDC-ACM only (mode 1), a typo is a hard error, and `build.sh` refuses inapplicable flags. Static — `make show-config`, no compiler. |
| `ble` A | `test_bleeth_link.py` | 5 | Control channel answers (`0x01 → 0x81`, checksum), `get_info()` round trip, no stale slots, three connect/disconnect cycles, and an unanswered CONNECT frees its slot. |
| `ble` D | `test_bleeth_tunnel.py` | 10 | Byte-exact echo at 1 / 235 / 236 / 1 023 / 1 476 / 4 096 B, repeated tunnels, slot released on close, write-after-close does not wedge, 16 KiB round trip. |
| `ble` E | `test_bleeth_mss_window.py` | 8 | The invariants that would have caught both fixes: snapshot MSS is the peer's, `win_max` prices the whole queue at *that* MSS, `(free_now, win_now)` re-derives from the formula, `push_fail`/`drop` stay 0, and a 3 × MSS send is not truncated. |
| `ncm` link | `test_ncm_link.py` | 10 | Host `.1/24` up with a standard MTU, target `.2/24`, no default route over the bridge, ICMP through the target, ARP resolves to the firmware MAC, and the host's DHCP lease (address `.1` from server `.3`, 1 h, /24, **no router option**) — the last four are the DHCP server's own contract, read from the client side because the bench target is pinned static. |
| `ncm` data | `test_ncm_data.py` | 5 | Handshake latency, 1 MiB and 8 MiB echo integrity, MTU-sized segments not fragmented, 200 × 1 B writes neither coalesced nor lost. |
| `ota` | `test_ota_protocol.py` | 21 + 2 opt-in | Over the board's ACM port: `OTA_INFO` reports the contract (proto 1, STAGING 159616, APP 245760, installed == floor, no stale session); `OTA_START` rejects each malformed-header class with its documented code and never opens a session; `OTA_DATA` refuses offset gaps, empty, oversize and past-the-end frames without advancing `received`; `OTA_APPLY` refuses an incomplete upload (session kept) and a CRC mismatch (session dropped, META and APP untouched); `OTA_ABORT` resets. Opt-in: bootloader rejects a dummy signature and boots the installed APP (`KM_OTA_BOOT_REJECT=1`), or a full signed update comes back on the package version (`KM_OTA_PKG=...`). |
| `legacy` | `test_bleeth_full_suite.py` | 1 | Runs `tests/test_tunnel_full.py` unchanged as a subprocess, so the behaviour suite from 2026-11-24 stays a single source of truth instead of being re-implemented. `--with-legacy` only. |

Markers: `ble`, `ncm`, `ota`, `formula`, `slow` (> a few seconds), `full` (the
legacy script, minutes). Deselect the slowest with `-m "not slow"` or
`-m "ble and not full"`.

The `ota` layer drives the real state machine over the board's host-side ACM
port and needs no firmware build. Two tests are opt-in because they reset the
board:

* `KM_OTA_BOOT_REJECT=1` uploads a package with a dummy signature. APP accepts
  it (length + CRC32), BOOT must refuse the signature, append `FAIL` to META
  and boot the installed APP. Run-side effect: one `PENDING` and one `FAIL`
  record are appended to META; the installed firmware is untouched, and the
  next successful update writes an `OK` record past them.
* `KM_OTA_PKG=/path/signed.ota` runs the real update through
  `tools/ota_upload.py`: the device reboots into the package's `fw_version` and
  META ends `OK`.

Set `KM_OTA_XHCI_REBIND=0000:00:15.0` on a host whose xHCI controller needs the
rebind after a device reset (the Fedora bench does).

## 2. Environment

All optional; the defaults are this bench.

| Variable | Default | Meaning |
|---|---|---|
| `KM_BLE_ADDR` | — | BLE address. Omit to discover by advertised name — slower and occasionally flaky on macOS, so pin it for a repeatable run. |
| `KM_BLE_NAME` | `KeyMod` | Advertised name used when no address is given. |
| `KM_TARGET` | `192.168.20.2` | Target IPv4, reached through the tunnel (BLE) or the bridge (NCM). |
| `KM_ECHO_PORT` | `9000` | TCP echo port on the target. |
| `KM_SSH` | `admin@192.168.20.2` | ssh destination for target-side checks and for starting the echo server. |
| `KM_EXPECT_MSS` | `0` | Pin the expected peer MSS, e.g. `536` after lowering the target interface MTU to 576. `0` = read it from the connection snapshot. |
| `KM_NCM_IFACE` | auto | Host interface on the `192.168.20.0/24` link. |
| `KM_REFUSE_PORT` | `9099` | A target port with no listener, used by the unanswered-CONNECT test. |
| `KM_OTA_PORT` | auto | Serial port of the OTA-capable ACM interface; omit to scan `/dev/ttyACM*` for the one answering `OTA_INFO`. |
| `KM_OTA_BOOT_REJECT` | — | `1` enables the bootloader bad-signature fallback test (resets the board, appends FAIL to META). |
| `KM_OTA_PKG` | — | Signed `.ota` package for the end-to-end update test (resets the board, changes installed_version). |
| `KM_OTA_XHCI_REBIND` | — | PCI address (e.g. `0000:00:15.0`) to unbind/bind xHCI if the device does not re-enumerate after a reset. |

## 3. The echo server contract

`echo_server` (session scope) guarantees a listener on `KM_TARGET:KM_ECHO_PORT`
and starts one over ssh when nothing is listening:

1. kill leftover `km_bench_echo.py` processes on the target (`wmic`) — Windows
   `SO_REUSEADDR` lets several instances bind the same port, and whichever the
   stack picks serves the run;
2. if somebody is already listening, use it as-is and say so;
3. otherwise add a firewall allow rule (`km-regression-<port>`), `scp`
   `support/target_echo.py` to the target, and run it as a child of an `ssh -T`
   session that the fixture keeps open (`Start-Process` children are killed with
   the ssh session on Windows);
4. on teardown, terminate that session, kill strays, delete the firewall rule.

`support/target_echo.py` is stdlib only. It writes a 23-byte banner
(`OPENTERFACE-BLE-ETH-TUNNEL-ECHO-OK`) and then echoes in **512 B** writes with
`TCP_NODELAY`. Both details matter: 512 B segments are what the window
measurements were taken against (`ble-eth-receive-window.md` §5), and without
`NODELAY` Nagle caps the echo at one 512 B chunk per round trip, which reads as
a throughput regression.

Tests that use `tunnel` do not open a listener of their own.

## 4. Bench facts the assertions encode

Measured on this bench; they are assumptions, not preferences, so a test that
fails after a bench change should be checked against this list first.

| Fact | Value | Consequence |
|---|---|---|
| Target interface MTU | 1 500 → peer MSS 1 460 | `win_max` = 2 920 B, exactly two segments. Lowering the target MTU to 576 is how the 536 B path is exercised (`KM_EXPECT_MSS=536`). |
| Host lease | `.1` from server `.3`, 1 h, /24, no option 3 | Read with `ipconfig getpacket` on macOS or `nmcli -f DHCP4 device show` on Linux; the target side is pinned static, so this is where the DHCP option set is actually tested. Target-side lease is 300 s from `.5` (docs/ncm-bridge.md §4). |
| Connection slots | 2 (`BLE_ETH_MAX_CONNECTIONS`) | One stuck slot is half the device. Any test that leaves one breaks everything after it. |
| SYN window | 5 retries × 10 s | A CONNECT nobody answers holds a slot for ~50 s, then reports TIMEOUT and frees it. That is why `test_unanswered_connect_times_out_and_frees_the_slot` is `slow`, and why the suite never opens a tunnel it does not close. |
| Unbound target port | SYN **dropped**, not reset | Windows drops it even with an allow rule, so the RST-during-connect branch is not reachable from this bench. |
| USB full-speed bus ceiling | 19 packets × 64 B/ms ≈ 1.22 MB/s one way (NCM) | The bus is *not* the limit: measured one way is ~0.53 MiB/s, roughly half of it, and an echo pays both directions so it lands near 0.3 MB/s. `MIN_THROUGHPUT_MBPS = 0.2` is a floor against a bridge that stopped aggregating or fell back to 32 B packets, not a target. ECM's 32 B MPS is the one that halves the ceiling (docs/cdc-ecm-vs-cdc-ncm.md §4.4). |
| Host `/24` | `192.168.20.1` on `en23` | NCM link tests parse `ifconfig` for the interface holding it. |

## 5. Two rules that are not style

**One event loop.** `pytest.ini` sets both `asyncio_default_fixture_loop_scope`
and `asyncio_default_test_loop_scope` to `session`, and the `ble` fixture is
session-scoped to match. bleak dispatches notifications on the loop the client
was built on; if a fixture lives on another loop, that loop is parked while the
test body runs and every `0x33` read comes back empty — the failure looks like
"the diagnostics channel is dead" and is not.

**One connection at a time.** Advertising stops while a connection is up, and a
second connection to the same peripheral cannot be created. Tests that need
their own client (`test_reconnect_cycles`, the legacy script) take the `ble`
fixture, disconnect it, and re-establish it in a `finally`.

## 6. Reading a run

The console gives one line per layer; the report has the detail.

```
formula 13 passed   0 skipped   0 failed
ble     23 passed   0 skipped   0 failed
ncm     14 passed   1 skipped   0 failed
  skip test_target_dhcp_identity: target bridge address is static here; see
       test_host_lease_* for the DHCP option set

total 51  passed 50  skipped 1  failed 0  (153.5 s)
report: tests/logs/regression-20261127-190151.md
        tests/logs/regression-20261127-190151.json
```

Recorded 2026-11-27, before `test_build_config.py` existed; `ble` and `ncm` runs
pull the `formula` tests in too, so their counts grow when that file does.

`regression-<stamp>.md` is the one to read, attach to a ticket, or paste into a
review:

| Section | What it is for |
|---|---|
| verdict | `PASS` / `FAIL`, the counts, and every parameter the run used — board address, target, pinned MSS, host versions. A report without those cannot be reproduced. |
| Per layer | where the time went. `ble` is roughly two thirds of the run, and one test in it is the 50 s SYN window. |
| Against the previous run | new failures, still failing, fixed, added, not run. "Did that change break anything" becomes a number instead of an impression. The baseline is the newest earlier report of the **same layer**: comparing an `ncm` run against an `all` run only reports the missing tests. A `-k` run skips this section, because a slice compared against a whole is noise. |
| Failures | the assertion the test wrote, verbatim — the numbers the device reported, not a stack trace. |
| Skips | each with its reason. |
| Slowest | five tests. A sudden shift there is the bench or the radio, not the firmware. |
| All tests | every name and outcome, so a report greps as well as reads. |
| Reproduce | the exact command line. |

The `.json` next to it carries the same facts as data — `tests`, each with
`classname`, `name`, `status`, `time` and the full `detail` — which is what the
delta section is computed from; anything else that wants to graph the bench can
read it without importing pytest.

Both land in `tests/logs/`, which is gitignored: a report is a per-run artefact,
not history. Keep one by moving it, or write it outside the tree with
`--report-md path` (and `--report path` for the JSON). `--no-report` keeps a
quick iteration console-only.

A skip is not a pass: the reasons above are bench configuration, and each one
says which knob to turn. The one standing skip is the target-side DHCP check —
the bench target is pinned static for the MSS experiments, so the option set is
asserted from the host's own lease instead (see §1, `ncm` link). Failures print
the device's own numbers in the assertion message (`win_max=…, expected …`), so
two reports can be diffed instead of re-arguing what the counters said.

## 7. CI

`.github/workflows/build.yml` runs the `formula` layer on every push: it is the
only part of the suite with no hardware dependency, and it catches the change
that silently re-prices the window (a table edited without the formula, or a
formula edited without the table). `ble` and `ncm` are run by hand on the bench;
splitting them out is exactly why the markers exist.

## 8. Adding a test

* Put it in the layer file that owns the behaviour, not in a new file per fix.
* Read the device's counters (`Diag.sub()`) rather than inferring state from
  timing. `docs/ble-eth-receive-window.md` §12 lists what each sub-command
  returns and what a healthy reading looks like.
* If it needs a tunnel, take `tunnel` (opened and closed around one test) and
  never leave one open.
* If it asserts arithmetic, assert it twice: once from the wire, once from
  `benchkit.window_for_free_chunks()`, which is deliberately a second
  implementation of the firmware's formula.
* Mark it. `slow` if it takes more than a few seconds, `ble`/`ncm` by path; a
  test with no marker will be collected by `--layer all` only.

## 9. Deliberately not covered

* Pairing (no automated bench for it). The OTA protocol and its bootloader
  fallback are covered by the `ota` layer above; BLE OTA is not, because the
  firmware does not open the OTA command whitelist to BLE yet.
* HID / serial paths (`tests/test_serial_hid.py`, `test_keymod_firmware.py`
  remain script-style).
* The ECM bridge (mode 7). The NCM path is the one this branch ships; ECM is
  validated by hand.
* Firmware flashing. The suite tests whatever image is on the board and does not
  know which commit that is — record it in the run notes when it matters.
