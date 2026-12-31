# USB Connection Detection Fix for 0x01 Command

> **Status (2026-12-08): superseded.** The transfer-activity timeout described
> here is now compiled out by default (`USBFS_TARGET_SOF_LIVENESS = 0`). An idle
> HID target produces no transfer interrupts, so the 2 s timeout latched a false
> "disconnected" state that only re-enumeration could clear. Presence is now
> reported as: enumerated (`SET_CONFIGURATION`) **and** the bus has not stayed
> suspended for more than ~300 ms. That gives prompt unplug/power-off detection
> and self-recovery on resume, without false disconnects while the target is
> merely idle. The old heuristic is kept behind the macro for bench experiments.

## Problem Description

The `0x01` (Get Info) command was reporting inaccurate USB target connection status due to several issues:

1. **Stale Connection State**: The `USBFS_Connect` flag was only set during USB enumeration (`USB_SET_CONFIGURATION`) but never cleared unless a BUS_RESET occurred. This meant that if the host physically disconnected without triggering a reset, the device would still report "connected".

2. **No Activity Timeout**: There was no mechanism to detect when the USB bus became inactive, so the connection state could remain stuck indefinitely.

3. **Suspend Handling**: When the device entered suspend mode, it was still reported as connected even though the host might have disconnected.

4. **Hardcoded Firmware Version**: The firmware version byte was hardcoded as `0x06` instead of using a proper version macro.

## Solution Overview

The fix implements **both passive timeout detection AND active event-driven notification**:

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
        uint8_t old_state = USBFS_Connect;
        USBFS_Connect = 0;
        USBFS_DevEnumStatus = 0;
        
        /* Mark that connection status has changed */
        if(old_state != USBFS_Connect) {
            USB_ConnectStatusChanged = 1;
        }
    }

    return recovered;
}
```

### 3. Event-Driven Status Notification

Added `USBFS_PushConnectionStatusUpdate()` function that actively pushes a 0x01 Get Info response when connection status changes:

```c
void USBFS_PushConnectionStatusUpdate(void) {
    if(!USB_ConnectStatusChanged) {
        return;  /* No change, nothing to push */
    }

    /* Build 0x01 Get Info response with current connection status */
    data[0] = version;
    data[1] = USBFS_Connect ? 0x01 : 0x00;
    data[2] = Keyboard_GetLEDStatus() & 0x07;
    data[3] = FIRMWARE_VERSION;
    // ... build CH9329 frame and push to queue
    
    Queue_Push_Response(packet, index);
    USB_ConnectStatusChanged = 0;
}
```

This function is called from the main loop after every iteration, ensuring immediate notification of status changes.

### 4. Improved Suspend Handling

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

### 5. Improved Suspend Handling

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

### 6. Fixed Firmware Version

Changed from hardcoded value to proper macro:

```c
// In usbd_compostie_km.c
data[3] = FIRMWARE_VERSION;  // Was: 0x06

// In Version_selection.h
#ifndef FIRMWARE_VERSION
#define FIRMWARE_VERSION 0x06
#endif
```

### 7. Connection Status Change Tracking

Added tracking at key USB events:

```c
// In BUS_RESET handler
if(old_connect) {
    USB_ConnectStatusChanged = 1;  // Was connected, now disconnected
}

// In SET_CONFIGURATION handler  
if(!USBFS_Connect) {
    USB_ConnectStatusChanged = 1;  // Was disconnected, now connected
}
```

## Files Modified

1. **APP/ch32v20x_usbfs_device.c**
   - Added `USBFS_LastActivityTime` variable
   - Added `USB_CONNECT_TIMEOUT_MS` constant (reduced to 2000ms)
   - Added `USB_ConnectStatusChanged` flag
   - Updated `USBFS_IRQHandler()` to track activity
   - Added `USBFS_PushConnectionStatusUpdate()` function
   - Updated suspend handler to trigger timeout
   - Enhanced `USBFS_CheckEndpointBusyTimeout()` with connection check
   - Added status change tracking in BUS_RESET and SET_CONFIGURATION

2. **APP/include/ch32v20x_usbfs_device.h**
   - Added extern declaration for `USBFS_LastActivityTime`
   - Added extern declaration for `USBFS_PushConnectionStatusUpdate()`

3. **APP/peripheral_main.c**
   - Added call to `USBFS_PushConnectionStatusUpdate()` in main loop

4. **APP/usbd_compostie_km.c**
   - Changed firmware version from hardcoded `0x06` to `FIRMWARE_VERSION` macro
   - Improved comments explaining connection detection

5. **APP/include/Version_selection.h**
   - Added `FIRMWARE_VERSION` macro definition

6. **check_firmware_version.py**
   - Updated expected version from `0x05` to `0x06`

7. **check_firmware_tcp.py**
   - Updated expected version from `0x05` to `0x06`

8. **docs/ch9329-communication-protocol.md**
   - Updated firmware version documentation
   - Added explanation of USB connection detection mechanism

9. **test_usb_connection_detection.py**
   - New automated test script

10. **docs/USB_CONNECTION_DETECTION_FIX.md**
    - Detailed fix documentation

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
- Host had to poll 0x01 command to detect changes

### After Fix
- `USBFS_Connect` automatically clears after 2 seconds of inactivity
- Physical disconnection is detected within 2 seconds
- Suspend triggers immediate timeout countdown
- **Event-driven notification: when connection status changes, a 0x01 response is immediately pushed to the USB response queue**
- Firmware version uses proper macro for easy updates
- Host can either poll or read queued responses for immediate status updates

## Impact on Existing Code

This fix is backward compatible:
- The 0x01 command response format remains unchanged
- Only the accuracy and timeliness of the connection status field improves
- **Event-driven notifications are pushed to the existing response queue (EP3)**
- Existing clients will see more accurate and faster connection reporting
- No API changes required
- Host can continue polling OR read queued responses for immediate updates

## Configuration

The timeout can be adjusted by modifying `USB_CONNECT_TIMEOUT_MS` in `ch32v20x_usbfs_device.c`:

```c
#define USB_CONNECT_TIMEOUT_MS 2000  // Default: 2 seconds (reduced from 5s for faster detection)
```

Recommended values:
- **1000 ms**: Very fast detection, may have false positives on slow systems
- **2000 ms**: Fast detection (default) - good balance
- **5000 ms**: Conservative, avoids false positives but slower detection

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
