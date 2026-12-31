/* bleslim_stubs.c — link-time cut-outs for libwchble.a features that the
 * KeyMod product never uses (peripheral + broadcaster role, bonded GATT
 * server, no central/observer/scanner, no periodic advertising / PAwR,
 * no HCI test modes, no CTE, no controller privacy).
 *
 * Enabled by BLE_SLIM=1 in build/makefile, which compiles this file and adds
 * -Wl,--wrap=<name> for each symbol below.  References from inside
 * libwchble.a then resolve to the stub here; the original implementation has
 * no remaining references and --gc-sections drops it (and, for the members
 * marked "whole", every function of that archive member).
 *
 * Measured on main@943dc82 + float/debug-gating (keymod-plus mode 9,
 * MRS GCC 8.2.0): image 222,432 -> 203,368 B (-19,064 B, -8.6%); retained
 * libwchble.a 134,782 -> 116,557 B.  Six archive members disappear whole:
 * gap_central.o, ll_master.o, ll_periodic .o, ll_scan.o, ll_sync.o,
 * sm_initiator.o.  Dev-kit regression (--layer all): 61 passed / 5 skipped /
 * 2 failed, same as the non-slim baseline (the two NCM throughput-floor
 * tests).
 *
 * All stubs return 0 (WCH "SUCCESS"); none of these paths executes in
 * peripheral-only operation.  Re-run the BLE regression after any
 * libwchble.a update or new GAPRole API use.
 */
#include <stdint.h>

#define SLIM_STUB(name) uint8_t __wrap_##name(void) { return 0; }

/* --- GAP central / observer (drops gap_central.o whole) ------------------ */
SLIM_STUB(GAP_CentConnRegister)
SLIM_STUB(GAP_CentDevMgrInit)
SLIM_STUB(GAP_CentralParamInit)
SLIM_STUB(gapProcessPeriodicAdvertisingSyncEstablishedEvt)
SLIM_STUB(gapProcessPeriodicAdvertisingSyncLostEvt)
SLIM_STUB(gapSendDevDiscEvent)

/* --- SMP initiator role (drops sm_initiator.o whole) --------------------- */
SLIM_STUB(smpInitiatorProcessIncoming)
SLIM_STUB(smInitiatorSendNextKeyInfo)

/* --- Scanner / periodic sync residual (drops ll_scan/ll_sync/ll_master) -- */
SLIM_STUB(LL_ScanSetRF)
SLIM_STUB(LL_ScanToStandby)
SLIM_STUB(ll_scan_start_periodic_advertising)

/* --- Periodic advertising / PAwR entry points (drops ll_periodic .o) ----- */
SLIM_STUB(LL_SetPeriodicAdvertisingEnable)
SLIM_STUB(LL_SetPeriodicAdvertisingData)
SLIM_STUB(LL_SetPeriodicAdvertisingParameters)

/* --- HCI LE test modes (also drops CreatePRBS* helpers) ------------------ */
SLIM_STUB(LL_TransmitterTest)
SLIM_STUB(LL_TransmitterTestV3)
SLIM_STUB(LL_TestEnd)
SLIM_STUB(CreatePRBS9)
SLIM_STUB(CreatePRBS15)

/* --- Connectionless CTE (direction finding) ------------------------------ */
SLIM_STUB(LL_SetConnectionlessCTETransmitParameters)
SLIM_STUB(LL_SetConnectionlessCTETransmitEnable)

/* --- Controller resolving-list commands (no RPA in this product) --------- */
SLIM_STUB(LL_AddDeviceToResolvingList)
SLIM_STUB(LL_SetAddressResolvableEnable)
SLIM_STUB(LL_ClearResolvingList)
SLIM_STUB(LL_SetResolvableAddressTimeout)
