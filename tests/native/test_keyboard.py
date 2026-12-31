"""Software-only regressions; run directly with Python and a host C compiler.

The generated translation unit uses the source functions with synthetic register
arrays. It never links an MCU driver or opens a USB/serial device. Interrupt
concurrency, physical delivery and real USB scheduling are outside this test.
"""
import os
import re
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


def function(path, name):
    """Extract a file-scope function without copying vendor code into fixtures."""
    source = (ROOT / path).read_text()
    start = re.search(r"^\w+ " + re.escape(name) + r"\(", source, re.M).start()
    end = source.index("\n}", start) + 2
    return source[start:end] + "\n"


PREAMBLE = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "km_ring.h"
#define DEF_UEP_NUM 8
#define DEF_UEP1 1
#define DEF_UEP2 2
#define DEF_UEP3 3
#define DEF_UEP4 4
#define DEF_UEP5 5
#define DEF_UEP6 6
#define DEF_UEP7 7
#define DEF_UEP_DMA_LOAD 0
#define DEF_UEP_CPY_LOAD 1
#define READY 1
#define NoREADY 0
#define USBFSD_UEP_TX_EN 4
#define USBFSD_UEP_RX_EN 8
#define USBFSD_UEP_BUF_MOD 1
#define USBFS_UEP_T_TOG 4
#define USBFS_UEP_T_RES_MASK 3
#define USBFS_UEP_T_RES_ACK 0
#define USBFS_UEP_T_RES_NONE 1
#define USBFS_UEP_T_RES_NAK 2
#define USBFS_UEP_T_RES_STALL 3
#define USB_ENDPOINT_BUSY_TIMEOUT_MS 20
#define USBFS_TARGET_SOF_LIVENESS 0
#define DEF_USBD_MAX_PACK_SIZE 16
#define ENDP3 3
#define EP_TX_DIS 0
#define EP_TX_NAK 32
#define USBFSD_UEP_MOD(ep) modes[ep]
#define USBFSD_UEP_TX_CTRL(ep) controls[ep]
#define USBFSD_UEP_DMA(ep) dmas[ep]
#define USBFSD_UEP_BUF(ep) buffers[ep]
#define USBFSD_UEP_TLEN(ep) lengths[ep]
static uint8_t modes[4] = {0x44, 0x44, 0x44, 4};
static uint8_t controls[8], buffers[8][256];
static uint16_t lengths[8];
static uintptr_t dmas[8];
static uint32_t systick_ms;
static uint8_t USBFS_Endp_Busy[8], USBD_Endp3_Busy;
static uint32_t USBFS_Endp_Busy_StartTime[8], USBFS_Endp_Timeout_Count[8];
KB_Queue_t kb_queue;
MS_Rel_Queue_t ms_rel_queue;
MS_Abs_Queue_t ms_abs_queue;
Resp_Queue_t resp_queue;
Media_Queue_t media_queue;
static uint8_t resp_tx_len, resp_tx_off, resp_tx_zlp, resp_tx_buf[64];
static int USB_ModeConfig_ActiveModeHasHostCdcAcm(void) { return 0; }
static int USB_ModeConfig_ActiveModeBridgeEcm(void) { return 1; }
static int USB_ModeConfig_ActiveModeHasHostCdcEcm(void) { return 1; }
static uint16_t _GetEPTxStatus(int ep) { (void)ep; return EP_TX_NAK; }
static void _ClearDTOG_TX(int ep) { (void)ep; }
static void SetEPTxStatus(int ep, int state) { (void)ep; (void)state; }
static int USBD_ENDPx_DataUp(int ep, uint8_t *data, int len) {
    (void)ep; (void)data; (void)len; return 1;
}
'''

CASES = r'''
static uint8_t press[8] = {0, 0, 4}, release[8];
static void enqueue_pair(void) {
    Queue_Init();
    Queue_Push_Keyboard(press);
    Queue_Push_Keyboard(release);
    USB_SendFromQueues();
    assert(USBFS_Endp_Busy[1] && kb_queue.head != kb_queue.tail);
    assert(memcmp(buffers[1], press, 8) == 0);
}
static void complete(int ep) {
    controls[ep] = USBFS_UEP_T_RES_NAK;
    USBFS_Endp_Busy[ep] = 0;
}
static void preserved(void) {
    assert(USBFS_Endp_Busy[1]);
    assert(memcmp(buffers[1], press, 8) == 0);
    assert(USBFS_Endp_Timeout_Count[1] == 0);
    assert(kb_queue.head != kb_queue.tail);
}
int main(int argc, char **argv) {
    assert(argc == 2);
    if (!strcmp(argv[1], "wrap")) systick_ms = UINT32_MAX - 10;
    enqueue_pair();
    if (!strcmp(argv[1], "normal")) {
        systick_ms += 8;
        complete(1);
    } else {
        systick_ms += 20;
        USBFS_CheckEndpointBusyTimeout();
        USB_SendFromQueues();
        preserved();
        systick_ms += 1;
        USBFS_CheckEndpointBusyTimeout();
        USB_SendFromQueues();
        preserved();
        systick_ms += 104;
        if (!strcmp(argv[1], "stall")) controls[1] = USBFS_UEP_T_RES_STALL;
        if (!strcmp(argv[1], "none")) controls[1] = USBFS_UEP_T_RES_NONE;
        USBFS_CheckEndpointBusyTimeout();
        USB_SendFromQueues();
        preserved();
        if (!strcmp(argv[1], "missed")) {
            /* A completion ISR or CLEAR_FEATURE can leave hardware NAKed
             * while the software busy flag survives. This is not delivery. */
            controls[1] = USBFS_UEP_T_RES_NAK;
            assert(USBFS_CheckEndpointBusyTimeout() == 1);
            assert(USBFS_Endp_Timeout_Count[1] == 1);
        }
        /* Explicit endpoint recovery models cancellation, not completion.
         * Queued work survives; no delivery claim is made for the press. */
        if (strcmp(argv[1], "missed")) complete(1);
    }
    USB_SendFromQueues();
    assert(memcmp(buffers[1], release, 8) == 0);
    complete(1);
    USB_SendFromQueues();
    assert(!USBFS_Endp_Busy[1] && kb_queue.head == kb_queue.tail);
    /* Other endpoints keep the upstream timeout behavior. */
    assert(USBFS_Endp_DataUp(2, press, 5, DEF_UEP_CPY_LOAD) == READY);
    systick_ms += 21;
    assert(USBFS_CheckEndpointBusyTimeout() == 1);
    assert(!USBFS_Endp_Busy[2] && USBFS_Endp_Timeout_Count[2] == 1);
    return 0;
}
'''


class KeyboardNativeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory(prefix="km-native-")
        directory = Path(cls.temp.name)
        definitions = "\n".join((ROOT / p).read_text() for p in (
            "APP/include/ch32v20x_usbfs_device.h",
            "SRC/Peripheral/inc/ch32v20x_usb.h"))
        for name, value in re.findall(
                r"^#define ((?:DEF_UEP\w*|USBFS_UEP_T_\w*)) (\w+)$",
                PREAMBLE, re.M):
            original = re.search(r"^#define " + name + r"\s+(0x[0-9A-Fa-f]+|\d+)\b",
                                 definitions, re.M)
            assert original and int(original[1], 0) == int(value, 0), name
        source = PREAMBLE
        for path, names in (
            ("APP/km_ring.c", ("Queue_Init", "Queue_Push_Keyboard")),
            ("APP/ch32v20x_usbfs_device.c", (
                "USBFS_Endp_DataUp", "USBFS_CheckEndpointBusyTimeout")),
            ("APP/km_ring.c", ("USB_SendFromQueues",)),
        ):
            source += "".join(function(path, name) for name in names)
        (directory / "test.c").write_text(source + CASES)
        cls.binary = directory / "test"
        subprocess.run(shlex.split(os.environ.get("CC", "cc")) + [
            "-std=c11", "-O0", "-Wall", "-Wextra", "-Dversion=2",
            "-DUSB_WORK_MODE=1", "-DUSB_WORK_MODE_RUNTIME_PROFILES=0",
            "-I" + str(ROOT / "APP/include"), str(directory / "test.c"),
            "-o", str(cls.binary)], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def test_normal_completion(self):
        subprocess.run([self.binary, "normal"], check=True)

    def test_polling_gap_preserves_armed_press_and_queue_order(self):
        subprocess.run([self.binary, "gap"], check=True)

    def test_timer_wrap_preserves_armed_press(self):
        subprocess.run([self.binary, "wrap"], check=True)

    def test_missed_completion_nak_allows_recovery(self):
        subprocess.run([self.binary, "missed"], check=True)

    def test_no_response_endpoint_requires_explicit_recovery(self):
        subprocess.run([self.binary, "none"], check=True)

    def test_stalled_endpoint_requires_explicit_recovery(self):
        subprocess.run([self.binary, "stall"], check=True)


if __name__ == "__main__":
    unittest.main()
