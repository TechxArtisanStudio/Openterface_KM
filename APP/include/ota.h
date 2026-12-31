/*******************************************************************************
 * Route I: in-application programming (IAP) bootloader + signed OTA updates.
 *
 * Shared definitions for the bootloader (BOOT, 0x0000) and the application
 * (APP, 0x7000).  Pure C, no MCU dependencies, so both sides and the host
 * tooling (tools/ota_pack.py) agree on one layout.
 *
 * Flash partition (CH32V208, 448K code region 0x00000-0x6CFFF):
 *
 *   0x00000 - 0x05FFF  24K   BOOT      never written at runtime
 *   0x06000 - 0x06FFF   4K   META      append-only update log
 *   0x07000 - 0x42FFF 240K   APP       linked at OTA_APP_BASE
 *   0x43000 - 0x69FFF 156K   STAGING   OTA package (header|comp|sig)
 *   0x6A000            4K    BLE pair config page (ble_pair_config.c)
 *   0x6B000 - 0x6CFFF   8K   ECM IP config pages A/B (ecm_ip_config.c)
 *   0x6D000..         12K    config pages (BLENAMECFG/DEFTCFG/USBMODECFG)
 *   0x70000 - 0x77FFF  32K   data region (SNV bond record at 0x77C00)
 *
 * OTA package (= what is written to STAGING):
 *
 *   [ 64B header ][ comp_size bytes raw DEFLATE ][ 64B Ed25519 signature ]
 *
 * The signature covers the 64-byte header only; the header carries
 * SHA-512(compressed payload)[0..31], CRC32 of the compressed payload, CRC32
 * and size of the decompressed image and the monotonic fw_version.  The
 * bootloader verifies signature -> payload SHA-512 -> compressed CRC32 ->
 * (after decompression) raw CRC32 before it ever jumps to the new image.
 ******************************************************************************/
#ifndef OTA_H
#define OTA_H

#include <stdint.h>

/* ------------------------------------------------------------------------- */
/* Partition map (bytes)                                                      */
/* ------------------------------------------------------------------------- */
#define OTA_BOOT_BASE        0x00000000UL
#define OTA_BOOT_SIZE        0x00006000UL   /* 24K (Ed25519 + inflate + flash) */
#define OTA_META_BASE        0x00006000UL
#define OTA_META_SIZE        0x00001000UL   /* 4K  */
#define OTA_APP_BASE         0x00007000UL
#define OTA_APP_SIZE         0x0003C000UL   /* 240K */
#define OTA_STAGING_BASE     0x00043000UL
/* 156K, ending at 0x69FFF: 0x6A000 is the BLE pair config page and
 * 0x6B000/0x6C000 are the ECM IP config dual pages.  STAGING must never
 * reach them - an earlier 168K map (to 0x6BFFF) was wrong. */
#define OTA_STAGING_SIZE     0x00027000UL   /* 156K */

/* Fast-program/erase page (FLASH_ErasePage_Fast / FLASH_ProgramPage_Fast) */
#define OTA_PAGE_SIZE        256UL

/* CH32V20x flash programming: the partition map above uses the 0x00000000
 * fetch alias the firmware is linked at, but FLASH_ErasePage_Fast /
 * FLASH_ProgramPage_Fast MUST be given the 0x08000000 physical address.
 * Erase passes the address through FLASH->ADDR so the alias happens to work;
 * page programming writes through the CPU bus, and a write to the alias
 * never reaches the controller (WR_BSY stays set forever).  Reads work
 * through either mapping, so verification keeps using the alias pointer. */
#define OTA_FLASH_PHYS_BASE  0x08000000UL
#define OTA_FLASH_PHYS(addr) ((uint32_t)(addr) | OTA_FLASH_PHYS_BASE)

/* ------------------------------------------------------------------------- */
/* OTA package header (64 bytes, little-endian)                               */
/* ------------------------------------------------------------------------- */
#define OTA_HDR_MAGIC        0x544F4D4BUL   /* "KMOT" */
#define OTA_HDR_VERSION      1u
#define OTA_HDR_FLAG_SIGNED  0x0001u
#define OTA_HDR_SIZE         64UL
#define OTA_SIG_SIZE         64UL
#define OTA_MAX_COMP_SIZE    (OTA_STAGING_SIZE - OTA_HDR_SIZE - OTA_SIG_SIZE)

/* Payload compression (fixed for hdr_ver 1): raw DEFLATE bitstream
 * (RFC 1951, no zlib/gzip wrapper), produced by zlib with wbits=-15 and
 * decoded by boot/inflate.c.  LZ-only formats were measured at 77-84% on the
 * 223K app image (too big for the staging area); DEFLATE gets ~67%. */
#define OTA_COMP_DEFLATE       1u

typedef struct {
    uint32_t magic;          /* 0   "KMOT" */
    uint8_t  hdr_ver;        /* 4   1 */
    uint8_t  hw_id;          /* 5   BOARD_VERSION of the target */
    uint16_t flags;          /* 6   bit0 = signature present (mandatory) */
    uint32_t fw_version;     /* 8   monotonic OTA version */
    uint32_t raw_size;       /* 12  decompressed image size */
    uint32_t comp_size;      /* 16  compressed payload size */
    uint32_t raw_crc32;      /* 20  CRC32 of decompressed image */
    uint32_t comp_crc32;     /* 24  CRC32 of compressed payload */
    uint32_t hdr_crc32;      /* 28  CRC32 of header bytes 0..27 */
    uint8_t  payload_hash[32]; /* 32 SHA-512(payload)[0..31] */
} ota_header_t;

/* ------------------------------------------------------------------------- */
/* META log (4K page, 32-byte append-only records)                            */
/* ------------------------------------------------------------------------- */
#define OTA_META_MAGIC       0x54454D4BUL   /* "KMET" */
#define OTA_META_REC_SIZE    32UL
#define OTA_META_MAX_RECS    (OTA_META_SIZE / OTA_META_REC_SIZE)
#define OTA_META_NONE        0xFFu

#define OTA_STATE_IDLE       0u
#define OTA_STATE_PENDING    1u
#define OTA_STATE_OK         2u
#define OTA_STATE_FAIL       3u

/* FAIL record flag: the apply stage had already started erasing APP */
#define OTA_META_FLAG_APP_ERASED 0x01u

typedef struct {
    uint32_t magic;          /* 0   "KMET" */
    uint32_t seq;            /* 4   monotonic, starts at 1 */
    uint8_t  state;          /* 8   OTA_STATE_* */
    uint8_t  flags;          /* 9   OTA_META_FLAG_* */
    uint16_t hw_id;          /* 10 */
    uint32_t fw_version;     /* 12 */
    uint32_t comp_size;      /* 16 */
    uint32_t raw_size;       /* 20 */
    uint32_t raw_crc32;      /* 24 */
    uint32_t rec_crc32;      /* 28  CRC32 of bytes 0..27 */
} ota_meta_rec_t;

/* ------------------------------------------------------------------------- */
/* CH9329 OTA command family (0x40..0x44)                                     */
/* ------------------------------------------------------------------------- */
#define CMD_OTA_INFO         0x40u
#define CMD_OTA_START        0x41u
#define CMD_OTA_DATA         0x42u
#define CMD_OTA_APPLY        0x43u
#define CMD_OTA_ABORT        0x44u

#define OTA_PROTO_VERSION    1u
#define OTA_DATA_MAX         128u   /* max payload bytes in one DATA frame */

/* OTA status codes: first payload byte of every OTA reply */
#define OTA_STATUS_OK          0x00u
#define OTA_STATUS_ERR_STATE   0x01u  /* no START in progress / wrong order */
#define OTA_STATUS_ERR_PARAM   0x02u  /* malformed request */
#define OTA_STATUS_ERR_HDR     0x03u  /* header magic/version/crc invalid */
#define OTA_STATUS_ERR_HW      0x04u  /* hw_id mismatch */
#define OTA_STATUS_ERR_ROLLBACK 0x05u /* fw_version below anti-rollback floor */
#define OTA_STATUS_ERR_SIZE    0x06u  /* comp/raw size out of range */
#define OTA_STATUS_ERR_OFFSET  0x07u  /* DATA offset out of sequence */
#define OTA_STATUS_ERR_FLASH   0x08u  /* flash erase/program failed */
#define OTA_STATUS_ERR_CRC     0x09u  /* staged data CRC mismatch */
#define OTA_STATUS_ERR_SIG     0x0Au  /* package not signed / bad signature */
#define OTA_STATUS_ERR_STATE_META 0x0Bu
#define OTA_STATUS_ERR_HASH    0x0Cu  /* payload SHA-512 mismatch (boot only) */

/* Compile-time size checks */
typedef char ota_header_size_check[(sizeof(ota_header_t) == OTA_HDR_SIZE) ? 1 : -1];
typedef char ota_meta_size_check[(sizeof(ota_meta_rec_t) == OTA_META_REC_SIZE) ? 1 : -1];

/* ------------------------------------------------------------------------- */
/* Shared helpers (APP/ota_shared.c)                                          */
/* ------------------------------------------------------------------------- */
uint32_t ota_crc32_update(uint32_t crc, const void *data, uint32_t len);
uint32_t ota_crc32(const void *data, uint32_t len);

/* Validate package header (magic, version, header CRC, signed flag, sizes).
 * Returns OTA_STATUS_OK or the specific error. */
uint8_t ota_header_validate(const ota_header_t *hdr);

/* Scan the META page.  *latest gets the highest-seq valid record (or state
 * OTA_META_NONE when the page holds no valid record); *latest_ok gets the
 * highest-seq valid record with state OK (or OTA_META_NONE).  Either pointer
 * may be NULL.  Returns 1 if a valid record exists. */
int ota_meta_load(ota_meta_rec_t *latest, ota_meta_rec_t *latest_ok);

/* Append a record to the META log (erases the page only when it is full).
 * Returns OTA_STATUS_OK or OTA_STATUS_ERR_FLASH. */
uint8_t ota_meta_append(uint8_t state, uint8_t flags, uint16_t hw_id,
                        const ota_header_t *hdr);

/* ------------------------------------------------------------------------- */
/* App-side DFU receiver (APP/ota.c)                                          */
/* ------------------------------------------------------------------------- */

/* CH9329 payload layouts (little-endian):
 *
 *   OTA_INFO  request: none
 *             reply:  [status][proto][hw_id][flags][installed_ver:4]
 *                     [rollback_floor:4][max_comp:4][max_raw:4][received:4]
 *                     [meta_state][meta_flags][ok_state][rsvd][meta_seq:4]
 *             flags bit0: an upload session is active
 *             meta_state / meta_flags / meta_seq: newest META record (the
 *             bootloader's verdict: PENDING/OK/FAIL, FAIL flags bit0 = APP
 *             was erased), ok_state: newest OK record or 0xFF.
 *
 *   OTA_START request: [hdr:64]   (the package header)
 *             reply:  [status]
 *
 *   OTA_DATA  request: [offset:4][data:N]   N = 1..OTA_DATA_MAX
 *             reply:  [status][received_after:4]
 *             offset counts from STAGING_BASE over the whole package
 *             (hdr|comp|sig); the host streams the package verbatim after
 *             OTA_START has carried the header once for early validation.
 *
 *   OTA_APPLY request: none (all hdr+comp+sig received, payload CRC32 ok)
 *             reply:  [status]   (OK -> PENDING recorded, device resets)
 *
 *   OTA_ABORT request: none
 *             reply:  [status]
 */
#define OTA_INFO_REPLY_LEN   32u
#define OTA_DATA_HDR_LEN     4u
#define OTA_DATA_REPLY_LEN   5u

/* Returns 1 when the current command originates from a trusted USB host
 * (host ACM), 0 for BLE / guest / network-bridge origins. */
uint8_t OTA_SourceAllowed(void);

/* Handle one CH9329 OTA command (0x40..0x44).  Sends its own reply. */
void OTA_HandleCommand(uint8_t addr, uint8_t cmd_code, uint8_t *pdata, uint8_t data_len);

/* OTA version installed per the META OK record (0 when none / factory). */
uint32_t OTA_InstalledVersion(void);

#endif /* OTA_H */
