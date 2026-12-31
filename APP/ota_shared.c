/*******************************************************************************
 * Route I: shared OTA helpers (CRC32, package header validation, META log).
 *
 * Compiled into both the bootloader and the application.  Only depends on
 * the WCH flash driver.
 *
 * META is written with the fast-program API (256-byte page erase/program),
 * the same path used for STAGING and APP.  Erase/program calls must use the
 * 0x08000000-based physical address (OTA_FLASH_PHYS): a page-program write
 * through the 0x00000000 fetch alias never reaches the controller and leaves
 * WR_BSY set forever (a half-word write through the alias faults).
 ******************************************************************************/
#include <string.h>
#include "ota.h"
#include "ch32v20x.h"
#include "ch32v20x_flash.h"

/* ------------------------------------------------------------------------- */
/* CRC32 (IEEE 802.3, reflected, poly 0xEDB88320), nibble-table variant.      */
/* ------------------------------------------------------------------------- */
static const uint32_t crc32_nibble[16] = {
    0x00000000UL, 0x1DB71064UL, 0x3B6E20C8UL, 0x26D930ACUL,
    0x76DC4190UL, 0x6B6B51F4UL, 0x4DB26158UL, 0x5005713CUL,
    0xEDB88320UL, 0xF00F9344UL, 0xD6D6A3E8UL, 0xCB61B38CUL,
    0x9B64C2B0UL, 0x86D3D2D4UL, 0xA00AE278UL, 0xBDBDF21CUL
};

uint32_t ota_crc32_update(uint32_t crc, const void *data, uint32_t len)
{
    const uint8_t *p = (const uint8_t *)data;

    while (len--)
    {
        crc ^= *p++;
        crc = (crc >> 4) ^ crc32_nibble[crc & 0x0Fu];
        crc = (crc >> 4) ^ crc32_nibble[crc & 0x0Fu];
    }
    return crc;
}

uint32_t ota_crc32(const void *data, uint32_t len)
{
    return ota_crc32_update(0xFFFFFFFFUL, data, len) ^ 0xFFFFFFFFUL;
}

/* ------------------------------------------------------------------------- */
/* Package header validation                                                  */
/* ------------------------------------------------------------------------- */
uint8_t ota_header_validate(const ota_header_t *hdr)
{
    if (hdr == NULL)
        return OTA_STATUS_ERR_PARAM;
    if (hdr->magic != OTA_HDR_MAGIC || hdr->hdr_ver != OTA_HDR_VERSION)
        return OTA_STATUS_ERR_HDR;
    if (ota_crc32(hdr, 28u) != hdr->hdr_crc32)
        return OTA_STATUS_ERR_HDR;
    if ((hdr->flags & OTA_HDR_FLAG_SIGNED) == 0u)
        return OTA_STATUS_ERR_SIG;
    if (hdr->comp_size == 0u || hdr->comp_size > OTA_MAX_COMP_SIZE)
        return OTA_STATUS_ERR_SIZE;
    if (hdr->raw_size == 0u || hdr->raw_size > OTA_APP_SIZE)
        return OTA_STATUS_ERR_SIZE;
    if (hdr->comp_size > hdr->raw_size)
        return OTA_STATUS_ERR_SIZE;
    return OTA_STATUS_OK;
}

/* ------------------------------------------------------------------------- */
/* META log                                                                   */
/* ------------------------------------------------------------------------- */
static int meta_rec_valid(const ota_meta_rec_t *r)
{
    if (r->magic != OTA_META_MAGIC)
        return 0;
    if (r->rec_crc32 != ota_crc32(r, 28u))
        return 0;
    if (r->seq == 0u)
        return 0;
    if (r->state > OTA_STATE_FAIL)
        return 0;
    return 1;
}

static int meta_slot_erased(const ota_meta_rec_t *r)
{
    const uint32_t *p = (const uint32_t *)r;
    uint32_t i;

    for (i = 0; i < (OTA_META_REC_SIZE / 4u); i++)
    {
        if (p[i] != 0xFFFFFFFFUL)
            return 0;
    }
    return 1;
}

int ota_meta_load(ota_meta_rec_t *latest, ota_meta_rec_t *latest_ok)
{
    const ota_meta_rec_t *page = (const ota_meta_rec_t *)OTA_META_BASE;
    ota_meta_rec_t best, best_ok;
    uint32_t i;

    memset(&best, 0, sizeof(best));
    memset(&best_ok, 0, sizeof(best_ok));
    best.state = OTA_META_NONE;
    best_ok.state = OTA_META_NONE;

    for (i = 0; i < OTA_META_MAX_RECS; i++)
    {
        const ota_meta_rec_t *r = &page[i];
        if (!meta_rec_valid(r))
            continue;
        if (best.state == OTA_META_NONE || r->seq > best.seq)
            best = *r;
        if (r->state == OTA_STATE_OK &&
            (best_ok.state == OTA_META_NONE || r->seq > best_ok.seq))
            best_ok = *r;
    }

    if (latest != NULL)
        *latest = best;
    if (latest_ok != NULL)
        *latest_ok = best_ok;
    return (best.state != OTA_META_NONE) ? 1 : 0;
}

/* One 256-byte fast-program page (8 META records) is read-modify-written on
 * every append: copy the page, patch the record slot, erase the page, program
 * it back.  Power loss inside the window loses at most the 8 records of that
 * page; the bootloader re-verifies STAGING from scratch, so a lost OK/PENDING
 * record only means "apply again" or "keep booting the installed image". */
static uint8_t s_meta_page[OTA_PAGE_SIZE] __attribute__((aligned(4)));

uint8_t ota_meta_append(uint8_t state, uint8_t flags, uint16_t hw_id,
                        const ota_header_t *hdr)
{
    ota_meta_rec_t latest, rec;
    uint32_t i, slot = OTA_META_MAX_RECS;
    uint32_t per_page = OTA_PAGE_SIZE / OTA_META_REC_SIZE;
    uint32_t page_base, in_page;

    ota_meta_load(&latest, NULL);

    memset(&rec, 0, sizeof(rec));
    rec.magic = OTA_META_MAGIC;
    rec.seq = (latest.state != OTA_META_NONE) ? (latest.seq + 1u) : 1u;
    rec.state = state;
    rec.flags = flags;
    rec.hw_id = hw_id;
    if (hdr != NULL)
    {
        rec.fw_version = hdr->fw_version;
        rec.comp_size = hdr->comp_size;
        rec.raw_size = hdr->raw_size;
        rec.raw_crc32 = hdr->raw_crc32;
    }
    rec.rec_crc32 = ota_crc32(&rec, 28u);

    for (i = 0; i < OTA_META_MAX_RECS; i++)
    {
        if (meta_slot_erased((const ota_meta_rec_t *)OTA_META_BASE + i))
        {
            slot = i;
            break;
        }
    }
    if (slot == OTA_META_MAX_RECS)
        slot = 0u;   /* log full: recycle the first 256-byte page */

    page_base = OTA_META_BASE + (slot / per_page) * OTA_PAGE_SIZE;
    in_page = slot % per_page;

    if (slot == 0u)
        memset(s_meta_page, 0xFF, OTA_PAGE_SIZE);   /* erasing this page next */
    else
        memcpy(s_meta_page, (const void *)page_base, OTA_PAGE_SIZE);
    memcpy(s_meta_page + in_page * OTA_META_REC_SIZE, &rec, OTA_META_REC_SIZE);

    FLASH_Unlock_Fast();
    FLASH_ErasePage_Fast(OTA_FLASH_PHYS(page_base));
    FLASH_ProgramPage_Fast(OTA_FLASH_PHYS(page_base), (uint32_t *)(void *)s_meta_page);
    FLASH_Lock_Fast();
    FLASH_Lock();

    if (memcmp((const void *)page_base, s_meta_page, OTA_PAGE_SIZE) != 0)
        return OTA_STATUS_ERR_FLASH;
    return OTA_STATUS_OK;
}
