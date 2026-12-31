/*******************************************************************************
 * Route I: IAP bootloader (CH32V208, BOOT partition 0x0000-0x5FFF, 24K).
 *
 * Runs before the application on every reset.  Responsibilities:
 *
 *   1. Read the append-only META log (0x6000).
 *   2. If the latest record is PENDING (app uploaded and verified a package
 *      into STAGING and reset) - or FAIL(APP_ERASED) from an interrupted
 *      apply - re-verify the staged package from scratch: header CRC, hw_id,
 *      Ed25519 signature over the header, SHA-512 and CRC32 of the compressed
 *      payload, anti-rollback against the newest OK record.  Only then erase
 *      and inflate APP (0x7000, 240K) with raw DEFLATE, verify the raw CRC32
 *      twice (streaming + read-back), append an OK record and jump.
 *   3. Otherwise boot the installed APP if its CRC32 matches the newest OK
 *      record.  With an erased META page (factory / ROM ISP flash) the APP is
 *      trusted if its reset entry looks like a JAL.
 *
 * Power loss anywhere during (2) leaves PENDING (or FAIL(APP_ERASED)) as the
 * newest record; the next boot repeats the whole verification and copy from
 * STAGING.  The bootloader never writes BOOT or META code, only appends META
 * records and writes APP.
 ******************************************************************************/
#include <stdint.h>
#include <string.h>

#include "ch32v20x.h"
#include "ch32v20x_flash.h"
#include "ota.h"
#include "inflate.h"
#include "monocypher-ed25519.h"
#include "ota_pubkey.h"

#ifndef BOOT_HW_ID
#define BOOT_HW_ID 3u   /* BOARD_VERSION: 1 KVM-GO, 2 Mini-KVM, 3 KeyMod */
#endif

#define BOOT_STAGING_HDR ((const ota_header_t *)OTA_STAGING_BASE)

/* ------------------------------------------------------------------------- */
/* Helpers                                                                    */
/* ------------------------------------------------------------------------- */
static void boot_halt(void)
{
    for (;;)
    {
        /* WFI with interrupts masked: low power until the watchdog or a
         * reset (BOOT button + ROM ISP) rescues the unit. */
        __asm__ volatile("wfi");
    }
}

static int app_entry_sane(void)
{
    uint32_t w = *(volatile uint32_t *)OTA_APP_BASE;
    /* .init is `j handle_reset` (JAL opcode 0x6F); erased flash reads all 1s. */
    return (w != 0xFFFFFFFFUL) && (w != 0u) && ((w & 0x7Fu) == 0x6Fu);
}

static void __attribute__((noreturn)) boot_jump_app(void)
{
    void (*app_reset)(void) = (void (*)(void))OTA_APP_BASE;

    __asm__ volatile("csrci mstatus, 8" ::: "memory"); /* MIE = 0 */
    __asm__ volatile("fence.i" ::: "memory");          /* drop stale fetch state */
    app_reset();
    for (;;)
    {
    }
}

/* ------------------------------------------------------------------------- */
/* Staged package verification                                                */
/* ------------------------------------------------------------------------- */
/* Returns OTA_STATUS_OK and sets *payload_out when the package in STAGING is
 * complete, signed by the production key and intact. */
static uint8_t staging_verify(const ota_header_t *hdr, const uint8_t **payload_out)
{
    const uint8_t *base = (const uint8_t *)OTA_STAGING_BASE;
    const uint8_t *comp = base + OTA_HDR_SIZE;
    const uint8_t *sig;
    uint8_t hash[64];
    uint8_t st;

    st = ota_header_validate(hdr);
    if (st != OTA_STATUS_OK)
        return st;
    if (hdr->hw_id != (uint8_t)BOOT_HW_ID)
        return OTA_STATUS_ERR_HW;

    /* Signature is mandatory and covers the 64-byte header (which carries
     * the payload SHA-512, CRCs, sizes, version and hw_id). */
    sig = comp + hdr->comp_size;
    if (crypto_ed25519_check(sig, ota_pubkey, (const uint8_t *)hdr, OTA_HDR_SIZE) != 0)
        return OTA_STATUS_ERR_SIG;

    crypto_sha512(hash, comp, hdr->comp_size);
    if (memcmp(hash, hdr->payload_hash, 32u) != 0)
        return OTA_STATUS_ERR_HASH;

    if (ota_crc32(comp, hdr->comp_size) != hdr->comp_crc32)
        return OTA_STATUS_ERR_CRC;

    if (payload_out != NULL)
        *payload_out = comp;
    return OTA_STATUS_OK;
}

/* ------------------------------------------------------------------------- */
/* Apply: inflate STAGING payload into APP, streaming into 256-byte pages     */
/* ------------------------------------------------------------------------- */
typedef struct {
    uint32_t page_addr;
    uint32_t fill;
    uint32_t total;
    uint32_t crc;        /* running CRC32, init 0xFFFFFFFF */
    uint8_t  failed;
    uint8_t  buf[OTA_PAGE_SIZE] __attribute__((aligned(4)));
} apply_ctx_t;

static apply_ctx_t s_apply;

static int apply_flush(apply_ctx_t *c)
{
    uint32_t i;

    if (c->fill == 0u)
        return 0;

    /* CRC covers only real output bytes, not the 0xFF padding of a short
     * final page. */
    c->crc = ota_crc32_update(c->crc, c->buf, c->fill);
    for (i = c->fill; i < OTA_PAGE_SIZE; i++)
        c->buf[i] = 0xFFu;

    FLASH_Unlock_Fast();
    FLASH_ErasePage_Fast(OTA_FLASH_PHYS(c->page_addr));
    FLASH_ProgramPage_Fast(OTA_FLASH_PHYS(c->page_addr), (uint32_t *)(void *)c->buf);
    FLASH_Lock_Fast();
    FLASH_Lock();

    if (memcmp((const void *)c->page_addr, c->buf, OTA_PAGE_SIZE) != 0u)
    {
        c->failed = 1u;
        return -1;
    }
    c->page_addr += OTA_PAGE_SIZE;
    c->fill = 0;
    return 0;
}

static int apply_emit(void *vctx, uint8_t byte)
{
    apply_ctx_t *c = (apply_ctx_t *)vctx;

    if (c->failed)
        return -1;
    c->buf[c->fill++] = byte;
    c->total++;
    if (c->total > OTA_APP_SIZE)
    {
        c->failed = 1u;
        return -1;
    }
    if (c->fill == OTA_PAGE_SIZE)
        return apply_flush(c);
    return 0;
}

static uint8_t boot_apply(const ota_header_t *hdr)
{
    const uint8_t *comp = (const uint8_t *)OTA_STAGING_BASE + OTA_HDR_SIZE;
    apply_ctx_t *c = &s_apply;
    int r;

    memset(c, 0, sizeof(*c));
    c->page_addr = OTA_APP_BASE;
    c->crc = 0xFFFFFFFFUL;

    r = inflate_raw(comp, hdr->comp_size, hdr->raw_size, apply_emit, c);
    if (r == 0 && !c->failed)
    {
        if (apply_flush(c) != 0)
            r = -1;
    }
    if (c->failed || r != 0)
        return (r == -5) ? OTA_STATUS_ERR_SIZE : OTA_STATUS_ERR_CRC;
    if (c->total != hdr->raw_size)
        return OTA_STATUS_ERR_SIZE;
    if ((c->crc ^ 0xFFFFFFFFUL) != hdr->raw_crc32)
        return OTA_STATUS_ERR_CRC;

    /* Read the image back from flash and check it again. */
    if (ota_crc32((const void *)OTA_APP_BASE, hdr->raw_size) != hdr->raw_crc32)
        return OTA_STATUS_ERR_FLASH;

    return OTA_STATUS_OK;
}

/* ------------------------------------------------------------------------- */
/* main                                                                       */
/* ------------------------------------------------------------------------- */
void main(void)
{
    ota_meta_rec_t latest, latest_ok;
    const ota_header_t *shdr = BOOT_STAGING_HDR;
    uint32_t floor = 0;
    int have_meta;
    uint8_t st;

    have_meta = ota_meta_load(&latest, &latest_ok);
    if (have_meta && latest_ok.state == OTA_STATE_OK)
        floor = latest_ok.fw_version;

    /* 1. Complete a staged update. */
    if (have_meta &&
        (latest.state == OTA_STATE_PENDING ||
         (latest.state == OTA_STATE_FAIL && (latest.flags & OTA_META_FLAG_APP_ERASED) != 0u)))
    {
        const uint8_t *payload = NULL;

        st = staging_verify(shdr, &payload);
        if (st == OTA_STATUS_OK && shdr->fw_version < floor)
            st = OTA_STATUS_ERR_ROLLBACK;

        if (st == OTA_STATUS_OK)
        {
            st = boot_apply(shdr);
            if (st == OTA_STATUS_OK)
            {
                /* APP is valid.  Even if recording OK fails here the new app
                 * is booted; the next reset simply applies again. */
                (void)ota_meta_append(OTA_STATE_OK, 0, BOOT_HW_ID, shdr);
                boot_jump_app();
            }
            /* APP has been (partly) rewritten and did not verify.  Record it;
             * the next boot retries from STAGING for as long as it verifies. */
            (void)ota_meta_append(OTA_STATE_FAIL, OTA_META_FLAG_APP_ERASED, BOOT_HW_ID, shdr);
            boot_halt();
        }

        if (latest.state == OTA_STATE_PENDING)
        {
            /* The package never passed verification, so APP was not touched.
             * Drop it and fall through to boot the installed image. */
            (void)ota_meta_append(OTA_STATE_FAIL, 0, BOOT_HW_ID, NULL);
        }
        else
        {
            /* FAIL(APP_ERASED) and STAGING no longer verifies: APP is gone. */
            boot_halt();
        }
    }

    /* 2. Boot the installed application, CRC-checked against the newest OK. */
    if (have_meta && latest_ok.state == OTA_STATE_OK)
    {
        if (latest_ok.raw_size != 0u && latest_ok.raw_size <= OTA_APP_SIZE &&
            ota_crc32((const void *)OTA_APP_BASE, latest_ok.raw_size) == latest_ok.raw_crc32)
            boot_jump_app();
        boot_halt();
    }

    /* 3. Factory state: META holds no valid record (ROM ISP flashed the full
     *    image).  Trust the APP region as long as its reset entry is sane. */
    if (app_entry_sane())
        boot_jump_app();

    boot_halt();
}
