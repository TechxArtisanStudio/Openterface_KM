# Tools

Scripting CH9329 over the USB CDC port — read this before writing a probe

Two behaviours will make a correct firmware look broken:

1. **The first frame after opening the port is always lost.** 100 % reproducible
   on macOS with `/dev/cu.usbmodem*`: open the port, send one frame, get nothing;
   send the same frame again, it answers. Always send a throwaway warm-up frame
   right after opening the port and discard whatever comes back — including for
   port auto-detection, otherwise `find()` concludes the device is not on USB.
2. **`serial.read(n)` blocks until timeout, and a rename reboots the device.**
   `0x23` answers `0x00` and then calls `Peripheral_ScheduleSystemReset(500)`, so
   about 500 ms later the port disappears and an in-flight read raises
   `OSError: [Errno 6] Device not configured`. Poll `in_waiting` instead of
   blocking on `read()`, and treat "port vanished" as success for that command.

Minimal working shape:

```python
import serial, time
ser = serial.Serial(PORT, 115200, timeout=0.2)
ser.write(frame(0x01, b""))          # warm-up: this one is swallowed
time.sleep(0.3); ser.reset_input_buffer()

def ask(cmd, payload=b"", wait=1.0):
    ser.write(frame(cmd, payload))
    end, buf = time.time() + wait, bytearray()
    while time.time() < end:                  # never a blocking read()
        n = ser.in_waiting
        if n:
            buf += ser.read(n)
        else:
            time.sleep(0.02)
    return bytes(buf)
```

Frame format is `57 AB <addr> <cmd> <len> <payload...> <sum>` with
`sum = (addr + cmd + len + payload) & 0xFF`. See
[docs/ch9329-communication-protocol.md](../docs/ch9329-communication-protocol.md).

If a command answers `0xE5`, re-check the payload layout before blaming the
firmware: `0x19` takes `[sub_cmd, param_type]` (so "set channel map" is
`0x19 0x00 0x01`, not `0x19 0x01 0x00`) — sending the pair reversed returns
`0xE5` because `param_type = 0x00` does not exist.

BLE-Eth SSH usage

See [docs/ble-eth-ssh-usage.md](../docs/ble-eth-ssh-usage.md) for:

- starting the BLE-Eth proxy
- interactive SSH login
- scripted SSH login through the local forwarded port

BLE-Eth tunnel library examples

See [docs/ble-eth-tunnel-examples.md](../docs/ble-eth-tunnel-examples.md) for
`tools/ble_eth_tunnel.py` usage:

- minimal tunnel (read SSH banner)
- local TCP proxy for stock clients (`ssh`, `scp`)
- automated SSH command execution from Python
- INFO/PING link health checks
- message size / MSS constraints

CDC-ACM mode switch helper

Install dependencies:

```bash
python3 -m pip install -r tools/requirements.txt
```

List candidate ports:

```bash
python3 tools/cdc_acm_switch.py --list
```

Read current USB work mode status (auto-detect port):

```bash
python3 tools/cdc_acm_switch.py --read
```

Set stored mode to 3 and request reboot:

```bash
python3 tools/cdc_acm_switch.py --write 3 --reboot
```

If auto-detect fails, pass `--port /dev/tty.usbmodemXXX` explicitly.

Remote build + local flash helper

This automates the flow from `docs/build-flash-cycle.md`:

- zip and upload project to Windows builder
- run `tools/build_firmware.sh` remotely (MSYS2)
- download `/tmp/openterface-km-firmware.bin`
- enter ISP mode and flash with local `wchisp`
- release BOOT pin, power-cycle, and verify USB enumeration

Examples:

```bash
bash tools/build_flash_cycle.sh
```

```bash
bash tools/build_flash_cycle.sh --control-port /dev/cu.usbmodem212101
```

```bash
bash tools/build_flash_cycle.sh --no-build --local-bin /tmp/openterface-km-firmware.bin
```
