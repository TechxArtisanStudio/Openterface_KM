"""Single source of truth for the Openterface KM BLE GATT UUIDs.

One 128-bit family is shared by every BLE product (KVM-GO and the KeyMod
family). The fixed tail ``e3ec-4c1b-96b1-29195b8d5096`` identifies "this class
of device"; the top 32 bits are a function slot:

    00000001-...  primary service (replaces 0xFFF0)
    00000002-...  TX characteristic, notify device -> host  (replaces 0xFFF1)
    00000003-...  RX characteristic, write host -> device   (replaces 0xFFF2)
    00000004-...  DFU_CTRL  (reserved, OTA plan)
    00000005-...  DFU_DATA  (reserved, OTA plan)

The firmware mirror lives in ``APP/include/ble_uuids.h``; keep both in sync.
The legacy 16-bit UUIDs stay accepted while the dual-service transition is in
progress (see ``docs/ble-gatt-uuid-migration-plan.md``).
"""

from __future__ import annotations

from typing import Iterable, Optional, Tuple

# Shared 128-bit family (new firmware).
SERVICE_UUID = "00000001-e3ec-4c1b-96b1-29195b8d5096"
NOTIFY_UUID = "00000002-e3ec-4c1b-96b1-29195b8d5096"   # device -> host (notify)
WRITE_UUID = "00000003-e3ec-4c1b-96b1-29195b8d5096"    # host -> device (write)

# Legacy WCH rawpass 16-bit UUIDs (firmware built before the migration).
LEGACY_SERVICE_UUID = "0000fff0-0000-1000-8000-00805f9b34fb"
LEGACY_NOTIFY_UUID = "0000fff1-0000-1000-8000-00805f9b34fb"
LEGACY_WRITE_UUID = "0000fff2-0000-1000-8000-00805f9b34fb"

SERVICE_UUIDS = (SERVICE_UUID, LEGACY_SERVICE_UUID)
NOTIFY_UUIDS = (NOTIFY_UUID, LEGACY_NOTIFY_UUID)
WRITE_UUIDS = (WRITE_UUID, LEGACY_WRITE_UUID)

# Ordered by preference: the 128-bit service first, legacy fallback second.
PROFILES = (
    (SERVICE_UUID, NOTIFY_UUID, WRITE_UUID),
    (LEGACY_SERVICE_UUID, LEGACY_NOTIFY_UUID, LEGACY_WRITE_UUID),
)


def normalize_uuid(value) -> str:
    """Lower-case string form of a UUID (accepts str or CBUUID-like objects)."""
    return str(value).strip().lower()


def is_our_service(advertised_uuids: Iterable) -> bool:
    """True when any advertised UUID is one of our service UUIDs."""
    wanted = set(SERVICE_UUIDS)
    return any(normalize_uuid(u) in wanted for u in (advertised_uuids or ()))


def resolve_characteristics(services) -> Tuple[Optional[str], Optional[str]]:
    """Pick ``(notify_uuid, write_uuid)`` from a discovered GATT service list.

    ``services`` is any iterable of objects with ``.uuid`` and
    ``.characteristics`` (bleak exposes them as ``client.services``). The
    128-bit family is preferred; the legacy 16-bit service is used when the
    device runs pre-migration firmware. Returned UUID strings are exactly as
    the GATT stack reported them, so they can be handed straight to
    ``start_notify`` / ``write_gatt_char``.
    """
    by_uuid = {}
    for svc in services or ():
        by_uuid.setdefault(normalize_uuid(svc.uuid), svc)

    partial: Tuple[Optional[str], Optional[str]] = (None, None)
    for svc_uuid, notify_uuid, write_uuid in PROFILES:
        svc = by_uuid.get(svc_uuid)
        if svc is None:
            continue
        chars = {normalize_uuid(c.uuid): str(c.uuid) for c in svc.characteristics}
        notify = chars.get(notify_uuid)
        write = chars.get(write_uuid)
        if notify and write:
            return notify, write
        if partial == (None, None) and (notify or write):
            partial = (notify, write)
    return partial
