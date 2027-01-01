/*******************************************************************************
 * Route I: application-side DFU receiver (CH9329 commands 0x40..0x44).
 *
 * Receives a signed OTA package over the host ACM CH9329 channel and writes
 * it verbatim into the STAGING partition (0x43000-0x69FFF, 156K): [hdr 64]
 * [comp payload][sig 64], the exact layout the bootloader verifies.  Only
 * STAGING is ever erased or programmed here; BOOT (0x0000) and META (0x6000)
 * are out of reach for this writer, and META is only appended through
 * ota_meta_append() when the upload is complete and its CRC32 matches.
 *
 * Security model: the application cannot verify Ed25519 cheaply (2K stack),
 * so it does the transport checks - header validation, hw_id, anti-rollback
 * against the newest OK record, compressed-payload CRC32 - before appending
 * a PENDING record.  The bootloader re-verifies everything and is the
 * authority that checks the signature before it erases APP.
 *
 * All functions run in main-loop context (CH9329 parser), never an ISR.
 ******************************************************************************/
#include <string.h>

#include "ota.h"
#include "ch32v20x.h"
#include "ch32v20x_flash.h"
#include "usbd_composite_km.h"
#include "Version_selection.h"

#ifdef ENABLE_BLE
#include "peripheral.h"
#endif
#include "ecm_bridge.h"

#define OTA_HW_ID ((uint8_t)version)

typedef struct {
    uint8_t  active;
    uint16_t page_fill;   /* 0..OTA_PAGE_SIZE; uint8_t would wrap at 255 and
                           * never hit the == OTA_PAGE_SIZE flush test */
    ota_header_t hdr;
    uint32_t received;     /* payload bytes accepted so far */
    uint32_t crc;          /* running CRC32 of payload, init 0xFFFFFFFF */
    uint32_t page_addr;    /* flash address of the current STAGING page */
    uint8_t  page_buf[OTA_PAGE_SIZE] __attribute__((aligned(4)));
} ota_session_t;

static ota_session_t s_ota;

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void ota_reply(uint8_t addr, uint8_t cmd, const uint8_t *data, uint8_t len)
{
    CH9329_SendResponse(addr, cmd, (uint8_t *)data, len, (data[0] == OTA_STATUS_OK) ? 1 : 0);
}

static void ota_reply_status(uint8_t addr, uint8_t cmd, uint8_t st)
{
    ota_reply(addr, cmd, &st, 1);
}

uint8_t OTA_SourceAllowed(void)
{
#ifdef ENABLE_BLE
    /* USB is always allowed; a BLE link is allowed only once pairing has
     * made it encrypted and it is not a guest link (a bond created with a
     * one-time invite code). A frame whose link cannot be named - the
     * deferred ring path after the connection dropped - fails closed inside
     * Peripheral_AuthorityAllowed(). */
    if (!Peripheral_AuthorityAllowed())
        return 0;
#endif
    /* CH9329 commands tunnelled through the target-side network bridge are
     * keyboard/mouse traffic only; firmware updates stay on the host cable. */
    if (g_ecm_bridge_processing_ch9329)
        return 0;
    return 1;
}

uint32_t OTA_InstalledVersion(void)
{
    ota_meta_rec_t ok;

    if (ota_meta_load(NULL, &ok) && ok.state == OTA_STATE_OK)
        return ok.fw_version;
    return 0;
}

/* Flush the current 256-byte STAGING page (0xFF-padded).  On failure the
 * session is abandoned: the caller reports ERR_FLASH and the host restarts. */
static uint8_t stage_flush_page(void)
{
    uint32_t i;

    if (s_ota.page_fill == 0u)
        return OTA_STATUS_OK;

    for (i = s_ota.page_fill; i < OTA_PAGE_SIZE; i++)
        s_ota.page_buf[i] = 0xFFu;

    FLASH_Unlock_Fast();
    FLASH_ErasePage_Fast(OTA_FLASH_PHYS(s_ota.page_addr));
    FLASH_ProgramPage_Fast(OTA_FLASH_PHYS(s_ota.page_addr), (uint32_t *)(void *)s_ota.page_buf);
    FLASH_Lock_Fast();
    FLASH_Lock();

    if (memcmp((const void *)s_ota.page_addr, s_ota.page_buf, OTA_PAGE_SIZE) != 0u)
    {
        s_ota.active = 0;
        s_ota.page_fill = 0;
        return OTA_STATUS_ERR_FLASH;
    }
    s_ota.page_addr += OTA_PAGE_SIZE;
    s_ota.page_fill = 0;
    return OTA_STATUS_OK;
}

/* ---- 0x40 OTA_INFO ------------------------------------------------------ */
static void ota_cmd_info(uint8_t addr)
{
    uint8_t r[OTA_INFO_REPLY_LEN];
    ota_meta_rec_t latest, ok;
    int have;

    memset(r, 0, sizeof(r));
    memset(&latest, 0, sizeof(latest));
    memset(&ok, 0, sizeof(ok));
    latest.state = OTA_META_NONE;
    ok.state = OTA_META_NONE;
    have = ota_meta_load(&latest, &ok);

    r[0] = OTA_STATUS_OK;
    r[1] = OTA_PROTO_VERSION;
    r[2] = OTA_HW_ID;
    r[3] = s_ota.active ? 0x01u : 0x00u;
    put_le32(&r[4], (have && ok.state == OTA_STATE_OK) ? ok.fw_version : 0u);
    put_le32(&r[8], (have && ok.state == OTA_STATE_OK) ? ok.fw_version : 0u); /* floor */
    put_le32(&r[12], (uint32_t)OTA_MAX_COMP_SIZE);
    put_le32(&r[16], (uint32_t)OTA_APP_SIZE);
    put_le32(&r[20], s_ota.active ? s_ota.received : 0u);
    /* META diagnostics: what the bootloader recorded last (PENDING=1, OK=2,
     * FAIL=3, 0xFF = no record).  flags bit0 = APP erased. */
    r[24] = have ? latest.state : (uint8_t)OTA_META_NONE;
    r[25] = have ? latest.flags : 0u;
    r[26] = ok.state;
    r[27] = 0u;
    put_le32(&r[28], have ? latest.seq : 0u);
    ota_reply(addr, CMD_OTA_INFO, r, OTA_INFO_REPLY_LEN);
}

/* ---- 0x41 OTA_START ----------------------------------------------------- */
static void ota_cmd_start(uint8_t addr, uint8_t *pdata, uint8_t data_len)
{
    ota_header_t hdr;
    ota_meta_rec_t ok;
    uint32_t floor = 0;
    uint8_t st;

    if (s_ota.active)
    {
        st = OTA_STATUS_ERR_STATE;
        goto out;
    }
    if (data_len != OTA_HDR_SIZE)
    {
        st = OTA_STATUS_ERR_PARAM;
        goto out;
    }
    memcpy(&hdr, pdata, OTA_HDR_SIZE);
    st = ota_header_validate(&hdr);
    if (st != OTA_STATUS_OK)
        goto out;
    if (hdr.hw_id != OTA_HW_ID)
    {
        st = OTA_STATUS_ERR_HW;
        goto out;
    }
    if (hdr.fw_version == 0u)
    {
        st = OTA_STATUS_ERR_PARAM;
        goto out;
    }
    if (ota_meta_load(NULL, &ok) && ok.state == OTA_STATE_OK)
        floor = ok.fw_version;
    if (hdr.fw_version < floor)
    {
        st = OTA_STATUS_ERR_ROLLBACK;
        goto out;
    }

    memset(&s_ota, 0, sizeof(s_ota));
    s_ota.hdr = hdr;
    s_ota.active = 1u;
    s_ota.crc = 0xFFFFFFFFUL;
    s_ota.page_addr = OTA_STAGING_BASE;
    st = OTA_STATUS_OK;

out:
    ota_reply_status(addr, CMD_OTA_START, st);
}

/* ---- 0x42 OTA_DATA ------------------------------------------------------ */
/* offset is relative to the start of the package in STAGING, which is filled
 * verbatim: [hdr 64][comp comp_size][sig 64].  The header therefore also has
 * to travel through DATA (after OTA_START carried it for early validation).
 * The running CRC32 covers only the compressed payload range. */
static uint32_t ota_pkg_size(void)
{
    return OTA_HDR_SIZE + s_ota.hdr.comp_size + OTA_SIG_SIZE;
}

static void ota_cmd_data(uint8_t addr, uint8_t *pdata, uint8_t data_len)
{
    uint8_t r[OTA_DATA_REPLY_LEN];
    uint32_t offset, n, i, comp_lo, comp_hi;
    uint8_t st = OTA_STATUS_OK;

    if (!s_ota.active)
    {
        st = OTA_STATUS_ERR_STATE;
        goto out;
    }
    if (data_len <= OTA_DATA_HDR_LEN)
    {
        st = OTA_STATUS_ERR_PARAM;
        goto out;
    }
    offset = le32(pdata);
    n = (uint32_t)data_len - OTA_DATA_HDR_LEN;
    if (n > OTA_DATA_MAX)
    {
        st = OTA_STATUS_ERR_PARAM;
        goto out;
    }
    if (offset != s_ota.received)
    {
        st = OTA_STATUS_ERR_OFFSET;
        goto out;
    }
    if (offset + n > ota_pkg_size())
    {
        st = OTA_STATUS_ERR_SIZE;
        goto out;
    }

    for (i = 0; i < n; i++)
    {
        s_ota.page_buf[s_ota.page_fill++] = pdata[OTA_DATA_HDR_LEN + i];
        if (s_ota.page_fill == OTA_PAGE_SIZE)
        {
            st = stage_flush_page();
            if (st != OTA_STATUS_OK)
                goto out;
        }
    }

    /* CRC32 of the compressed payload bytes inside this frame. */
    comp_lo = OTA_HDR_SIZE;
    comp_hi = OTA_HDR_SIZE + s_ota.hdr.comp_size;
    {
        uint32_t lo = (offset > comp_lo) ? offset : comp_lo;
        uint32_t hi = (offset + n < comp_hi) ? (offset + n) : comp_hi;
        if (hi > lo)
            s_ota.crc = ota_crc32_update(s_ota.crc,
                                         pdata + OTA_DATA_HDR_LEN + (lo - offset),
                                         hi - lo);
    }
    s_ota.received += n;

out:
    r[0] = st;
    put_le32(&r[1], s_ota.active ? s_ota.received : 0u);
    CH9329_SendResponse(addr, CMD_OTA_DATA, r, OTA_DATA_REPLY_LEN, (st == OTA_STATUS_OK) ? 1 : 0);
}

/* ---- 0x43 OTA_APPLY ----------------------------------------------------- */
static void ota_cmd_apply(uint8_t addr)
{
    uint8_t st;

    if (!s_ota.active)
    {
        st = OTA_STATUS_ERR_STATE;
        goto out;
    }
    if (s_ota.received != ota_pkg_size())
    {
        st = OTA_STATUS_ERR_SIZE;       /* upload incomplete */
        goto out;
    }
    st = stage_flush_page();
    if (st != OTA_STATUS_OK)
        goto out;
    if ((s_ota.crc ^ 0xFFFFFFFFUL) != s_ota.hdr.comp_crc32)
    {
        /* Staged bytes do not match the signed header: drop the session so
         * the host starts a clean upload. */
        s_ota.active = 0;
        st = OTA_STATUS_ERR_CRC;
        goto out;
    }

    /* The bootloader checks the Ed25519 signature of this header and the
     * payload hash before it touches APP. */
    st = ota_meta_append(OTA_STATE_PENDING, 0, OTA_HW_ID, &s_ota.hdr);
    if (st != OTA_STATUS_OK)
    {
        st = OTA_STATUS_ERR_STATE_META;     /* session stays active: retry APPLY */
        goto out;
    }
    s_ota.active = 0;
    st = OTA_STATUS_OK;

out:
    ota_reply_status(addr, CMD_OTA_APPLY, st);
    if (st == OTA_STATUS_OK)
    {
#ifdef ENABLE_BLE
        /* Let the response drain, then reset into the bootloader's apply path. */
        Peripheral_ScheduleSystemReset(500);
#else
        NVIC_SystemReset();
#endif
    }
}

/* ---- 0x44 OTA_ABORT ----------------------------------------------------- */
static void ota_cmd_abort(uint8_t addr)
{
    s_ota.active = 0;
    s_ota.received = 0;
    s_ota.page_fill = 0;
    ota_reply_status(addr, CMD_OTA_ABORT, OTA_STATUS_OK);
}

void OTA_HandleCommand(uint8_t addr, uint8_t cmd_code, uint8_t *pdata, uint8_t data_len)
{
    switch (cmd_code)
    {
        case CMD_OTA_INFO:
            ota_cmd_info(addr);
            break;
        case CMD_OTA_START:
            ota_cmd_start(addr, pdata, data_len);
            break;
        case CMD_OTA_DATA:
            ota_cmd_data(addr, pdata, data_len);
            break;
        case CMD_OTA_APPLY:
            ota_cmd_apply(addr);
            break;
        case CMD_OTA_ABORT:
            ota_cmd_abort(addr);
            break;
        default:
        {
            uint8_t st = STATUS_ERR_CMD;
            CH9329_SendResponse(addr, cmd_code, &st, 1, 0);
            break;
        }
    }
}
