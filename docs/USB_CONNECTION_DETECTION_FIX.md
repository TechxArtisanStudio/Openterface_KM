# USB Connection Detection Fix for 0x01 Command

## Problem Description

The `0x01` (Get Info) command was reporting inaccurate USB target connection status due to several issues:

1. **Stale Connection State**: The `USBFS_Connect` flag was only set during USB enumeration (`USB_SET_CONFIGURATION`) but never cleared unless a BUS_RESET occurred. This meant that if the host physically disconnected without triggering a reset, the device would still report "connected".

2. **No Activity Timeout**: There was no mechanism to detect when the USB bus became inactive, so the connection state could remain stuck indefinitely.

3. **Suspend Handling**: When the device entered suspend mode, it was still reported as connected even though the host might have disconnected.

4. **Hardcoded Firmware Version**: The firmware version byte was hardcoded as `0x06` instead of using a proper version macro.

## Solution Overview

The fix implements activity-based timeout detection and improves USB state management:

### 1. Added USB Activity Tracking

```c
// In ch32v20x_usbfs_device.c
volatile uint32_t USBFS_LastActivityTime;

#define USB_CONNECT_TIMEOUT_MS 5000  // 5 seconds timeout
```

Every USB transfer now updates the last activity timestamp:

```c
void USBFS_IRQHandler(void) {
    if(intflag & USBFS_UIF_TRANSFER) {
        /* Update last activity time on any USB transfer */
        USBFS_LastActivityTime = systick_ms;
        // ... rest of handler
    }
}
```

### 2. Implemented Connection Timeout Check

The existing `USBFS_CheckEndpointBusyTimeout()` function (called from main loop) now also checks for USB connection timeout:

```c
uint32_t USBFS_CheckEndpointBusyTimeout(void) {
    // ... endpoint busy recovery code ...

    /* Check USB connection timeout: if no activity for too long, mark as disconnected.
     * This handles cases where the host physically disconnects without BUS_RESET. */
    if(USBFS_Connect && (now - USBFS_LastActivityTime > USB_CONNECT_TIMEOUT_MS)) {
        USBFS_Connect = 0;
        USBFS_DevEnumStatus = 0;
    }

    return recovered;
}
```

### 3. Improved Suspend Handling

When entering suspend mode, we immediately set the last activity time to trigger timeout:

```c
else if(intflag & USBFS_UIF_SUSPEND) {
    if(USBFSD->MIS_ST & USBFS_UMS_SUSPEND) {
        USBFS_DevSleepStatus |= 0x02;
        /* When entering suspend, mark as disconnected after timeout.
         * The host may have physically disconnected without BUS_RESET. */
        USBFS_LastActivityTime = systick_ms - USB_CONNECT_TIMEOUT_MS;
        // ... rest of suspend handling
    }
}
```

### 4. Fixed Firmware Version

Changed from hardcoded value to proper macro:

```c
// In usbd_compostie_km.c
data[3] = FIRMWARE_VERSION;  // Was: 0x06

// In Version_selection.h
#ifndef FIRMWARE_VERSION
#define FIRMWARE_VERSION 0x06
#endif
```

## Files Modified

1. **APP/ch32v20x_usbfs_device.c**
   - Added `USBFS_LastActivityTime` variable
   - Added `USB_CONNECT_TIMEOUT_MS` constant
   - Updated `USBFS_IRQHandler()` to track activity
   - Updated suspend handler to trigger timeout
   - Enhanced `USBFS_CheckEndpointBusyTimeout()` with connection check

2. **APP/include/ch32v20x_usbfs_device.h**
   - Added extern declaration for `USBFS_LastActivityTime`

3. **APP/usbd_compostie_km.c**
   - Changed firmware version from hardcoded `0x06` to `FIRMWARE_VERSION` macro
   - Improved comments explaining connection detection

4. **APP/include/Version_selection.h**
   - Added `FIRMWARE_VERSION` macro definition

5. **check_firmware_version.py**
   - Updated expected version from `0x05` to `0x06`

6. **check_firmware_tcp.py**
   - Updated expected version from `0x05` to `0x06`

7. **docs/ch9329-communication-protocol.md**
   - Updated firmware version documentation
   - Added explanation of USB connection detection mechanism

## Testing

A test script has been provided to verify the fix:

```bash
python3 test_usb_connection_detection.py
```

This script tests:
- Firmware version is correctly reported as `0x06`
- Connection status format is valid (0x00 or 0x01)
- Hardware version is valid (1, 2, or 3)

## Behavior Changes

### Before Fix
- `USBFS_Connect` stayed at 1 until BUS_RESET
- Physical disconnection without reset caused stale "connected" state
- No way to detect actual connection loss
- Hardcoded firmware version made tracking difficult

### After Fix
- `USBFS_Connect` automatically clears after 5 seconds of inactivity
- Physical disconnection is detected within 5 seconds
- Suspend triggers immediate timeout countdown
- Firmware version uses proper macro for easy updates

## Impact on Existing Code

This fix is backward compatible:
- The 0x01 command response format remains unchanged
- Only the accuracy of the connection status field improves
- Existing clients will see more accurate connection reporting
- No API changes required

## Configuration

The timeout can be adjusted by modifying `USB_CONNECT_TIMEOUT_MS` in `ch32v20x_usbfs_device.c`:

```c
#define USB_CONNECT_TIMEOUT_MS 5000  // Default: 5 seconds
```

Recommended values:
- **3000 ms**: Fast detection for responsive applications
- **5000 ms**: Balanced (default)
- **10000 ms**: Conservative, avoids false positives on slow systems

## Related Issues

This fix addresses:
- Stale USB connection state reporting
- Inaccurate target device status in Get Info command
- Missing physical disconnection detection
- Hardcoded firmware version maintenance burden

## Future Improvements

Potential enhancements:
1. Make timeout configurable via command (e.g., 0x22 sub-command)
2. Add separate "enumerated" vs "active" states
3. Implement USB suspend/resume event callbacks
4. Add diagnostic counters for timeout events
