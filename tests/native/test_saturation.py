"""Bounded keyboard admission, including dispatcher and launcher callers.

Run directly: CC=cc python3 tests/native/test_saturation.py. Source extraction
keeps the native fixture free of copied vendor drivers. No hardware is opened.
"""
import os
import re
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

from test_keyboard import ROOT, PREAMBLE, function


GLOBALS = r'''
#include "keyboard_handler.h"
#define STATUS_SUCCESS 0
#define STATUS_ERR_PARAM 0xe5
#define STATUS_ERR_FRAME 0xe6
#define CMD_GET_INFO 1
static uint8_t kb_last_data[8];
volatile uint8_t KB_Scan_Done, KB_LED_Last_Status, KB_LED_Cur_Status;
volatile uint16_t KB_Scan_Result, KB_Scan_Last_Result;
uint8_t KB_Data_Pack[8], mod_keys, normal_keys[6];
static uint8_t g_ecm_bridge_processing_ch9329;
static uint8_t g_ecm_ch9329_resp_buf[64], g_ecm_ch9329_resp_len;
static void CH9329_Cmd_GetInfo_Reply(uint8_t addr) { (void)addr; }
'''

CASES = r'''
static void dispatch(uint8_t *report, uint8_t expected) {
    CH9329_DispatchCommand(0, 2, report, 8);
    Resp_Report_t reply;
    assert(Queue_Pop_Response(&reply));
    assert(reply.len == 7 && reply.data[0] == 0x57 && reply.data[1] == 0xab);
    assert(reply.data[2] == 0 && reply.data[3] == (expected ? 0xc2 : 0x82));
    assert(reply.data[4] == 1 && reply.data[5] == expected);
    uint8_t sum = 0;
    for (int i = 0; i < 6; i++) sum += reply.data[i];
    assert(reply.data[6] == sum);
}
static void fill(void) {
    for (int i = 0; i < KB_QUEUE_SIZE - 2; i++) {
        uint8_t report[8] = {0, 0, (uint8_t)(4 + i % 2)};
        dispatch(report, 0);
    }
}
int main(int argc, char **argv) {
    assert(argc == 2);
    Queue_Init(); Keyboard_Init();
    if (!strcmp(argv[1], "queue")) {
        uint8_t rejected[8] = {2, 0, 6}, release[8] = {0};
        fill();
        dispatch(rejected, 0xe6);
        dispatch(rejected, 0xe6); /* Refusal must not update deduplication. */
        assert(mod_keys == 0 && normal_keys[0] == 5);
        dispatch(release, 0);    /* Reserved capacity admits all-zero release. */
        dispatch(release, 0);    /* Duplicate release needs no extra slot. */
        dispatch(rejected, 0xe6);
        for (int i = 0; i < KB_QUEUE_SIZE - 1; i++) {
            KB_Report_t report;
            assert(Queue_Pop_Keyboard(&report));
            assert(report.data[2] == (i == KB_QUEUE_SIZE - 2 ? 0 : 4 + i % 2));
        }
        assert(kb_queue.head == kb_queue.tail);
        dispatch(rejected, 0);  /* Explicit fresh request after capacity returns. */
        assert(mod_keys == 2 && normal_keys[0] == 6);
        KB_Report_t accepted;
        assert(Queue_Pop_Keyboard(&accepted));
        assert(!memcmp(accepted.data, rejected, 8));
        assert(kb_queue.head == kb_queue.tail); /* Ring wrapped without eviction. */
    } else if (!strcmp(argv[1], "duplicate")) {
        uint8_t press[8] = {0, 0, 4}, release[8] = {0};
        dispatch(release, 0);
        dispatch(press, 0); dispatch(press, 0);
        assert(kb_queue.tail == 1);
        dispatch(release, 0); dispatch(press, 0);
        assert(kb_queue.tail == 3);
        Queue_Init(); Keyboard_Init();
        dispatch(press, 0); /* Initialization cannot keep stale dedup state. */
        assert(kb_queue.tail == 1);
    } else if (!strcmp(argv[1], "response")) {
        uint8_t press[8] = {0, 0, 4};
        uint8_t marker[7] = {0x57, 0xab, 0, 0x81, 1, 0, 0x84};
        for (int i = 0; i < RESP_QUEUE_SIZE - 1; i++) Queue_Push_Response(marker, 7);
        CH9329_DispatchCommand(0, 2, press, 8);
        assert(kb_queue.tail == 1);
        /* Response saturation retains upstream drop-oldest behavior. A
         * missing reply remains ambiguous: admission is not host confirmation. */
        assert(resp_queue.head == 1 && resp_queue.tail == 0);
        CH9329_DispatchCommand(0, 2, press, 8);
        assert(kb_queue.tail == 1); /* Dedup follows admission, not reply draining. */
    } else if (!strcmp(argv[1], "mixed")) {
        uint8_t press[8] = {0, 0, 4}, release[8] = {0};
        Keyboard_SendDataToUSB(press); /* Launcher press, then CH9329 release. */
        dispatch(release, 0);
        assert(kb_queue.tail == 2);
        dispatch(press, 0);
        Keyboard_SendDataToUSB(release); /* Launcher release, then same CH9329 key. */
        dispatch(press, 0);
        assert(kb_queue.tail == 5);
    } else if (!strcmp(argv[1], "launcher")) {
        fill();
        HIDLauncher_Init();
        uint8_t url[] = "a";
        assert(HIDLauncher_SetUrl(url, 1) == 0);
        assert(HIDLauncher_SetEnabled(1) == 0);
        HIDLauncher_Poll();
        assert(s_state == ST_WIN_DOWN && s_triggers == 0);
        KB_Report_t report;
        assert(Queue_Pop_Keyboard(&report));
        HIDLauncher_Poll();
        assert(s_state == ST_WIN_UP);
        /* Full even for release: do not advance or count completion. */
        uint8_t release[8] = {0};
        Queue_Push_Keyboard(release);
        systick_ms += HID_STEP_MS;
        HIDLauncher_Poll();
        assert(s_state == ST_WIN_UP && s_triggers == 0);
    } else assert(0);
    return 0;
}
'''


class SaturationNativeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory(prefix="km-saturation-")
        directory = Path(cls.temp.name)
        definitions = (ROOT / "APP/include/usbd_composite_km.h").read_text()
        for name, value in re.findall(r"^#define (STATUS_\w+) (\w+)$", GLOBALS, re.M):
            original = re.search(r"^#define " + name + r"\s+(0x[0-9A-Fa-f]+|\d+)\b",
                                 definitions, re.M)
            assert original and int(original[1], 0) == int(value, 0), name
        source = PREAMBLE + GLOBALS
        for path, names in (
            ("APP/km_ring.c", ("Queue_Init", "Queue_Push_Keyboard", "Queue_Pop_Keyboard",
                               "Queue_Push_Response", "Queue_Pop_Response")),
            ("APP/keyboard_handler.c", ("Keyboard_Init", "Keyboard_SendDataToUSB", "Keyboard_HandleData")),
            ("APP/usbd_compostie_km.c", ("CH9329_SendResponse",)),
        ):
            source += "".join(function(path, name) for name in names)
        # Keep the exact keyboard dispatcher branches; other commands are not
        # part of this queue-admission regression.
        dispatch = function("APP/usbd_compostie_km.c", "CH9329_DispatchCommand")
        source += dispatch[:dispatch.index("        //cmd=03")] + "default: assert(0); }}\n"
        launcher = (ROOT / "APP/hid_launcher.c").read_text()
        source += "#define HID_URL_MAX 128\n"
        source += launcher[launcher.index("#define HID_STEP_MS"):launcher.index("\n#else  /* !USB_WORK_MODE_COMPILES_BRIDGE_NCM */")]
        (directory / "test.c").write_text(source + CASES)
        cls.binary = directory / "test"
        subprocess.run(shlex.split(os.environ.get("CC", "cc")) + [
            "-std=c11", "-O0", "-Wall", "-Wextra", "-Wno-unused-function",
            "-Wno-unused-variable", "-Wno-unused-parameter", "-Dversion=2",
            "-DUSB_WORK_MODE=1", "-DUSB_WORK_MODE_RUNTIME_PROFILES=0",
            "-I" + str(ROOT / "APP/include"),
            "-I" + str(ROOT / "APP/USBLIB/USB-Driver/inc"),
            str(directory / "test.c"), "-o", str(cls.binary)], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def test_refusal_reserves_release_and_preserves_order(self):
        subprocess.run([self.binary, "queue"], check=True)

    def test_duplicate_and_repeated_keys_after_release_and_reset(self):
        subprocess.run([self.binary, "duplicate"], check=True)

    def test_response_saturation_does_not_change_admission_dedup(self):
        subprocess.run([self.binary, "response"], check=True)

    def test_mixed_launcher_and_ch9329_producers_share_dedup(self):
        subprocess.run([self.binary, "mixed"], check=True)

    def test_launcher_waits_when_report_is_not_admitted(self):
        subprocess.run([self.binary, "launcher"], check=True)


if __name__ == "__main__":
    unittest.main()
