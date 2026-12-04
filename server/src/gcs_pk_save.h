/* SPDX-License-Identifier: MIT */
#ifndef GCS_PK_SAVE_H
#define GCS_PK_SAVE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GCS_PK_SAVE_ARCHIVE_MAX (1024u * 1024u)
#define GCS_PK_SAVE_UNIT_SLOTS  50
#define GCS_PK_SAVE_EQUIP_SLOTS 100

typedef struct gcs_pk_save_equip
{
    uint8_t kind; /* 5 weapon, 6 armour, 7 accessory; 0xff means empty */
    uint8_t id;   /* record in the kind's section of itemdata.dat */
    uint8_t rank;
} gcs_pk_save_equip;

typedef struct gcs_pk_save_unit
{
    uint8_t type; /* 0xff means empty */
    uint8_t rank;
    uint16_t name_index; /* record in name.dat */
} gcs_pk_save_unit;

typedef struct gcs_pk_save
{
    uint32_t vp;   /* called fame in the game; 24-bit big endian */
    uint32_t loot; /* 24-bit big endian */
    uint8_t unit_count, item_count, equipment_count;
    uint8_t unit_level; /* game-calculated kingdom unit level, not a skill rating */
    uint8_t current_area, progress, field_background;
    uint16_t kingdom_name_index;
    uint8_t player_name[21]; /* 20 saved bytes plus a terminating zero */
    gcs_pk_save_unit units[GCS_PK_SAVE_UNIT_SLOTS];
    gcs_pk_save_equip equip[GCS_PK_SAVE_EQUIP_SLOTS];
} gcs_pk_save;

typedef enum gcs_pk_save_result
{
    GCS_PK_SAVE_OK = 0,
    GCS_PK_SAVE_INVALID_ARGUMENT,
    GCS_PK_SAVE_INVALID_ARCHIVE,
    GCS_PK_SAVE_INVALID_IDENTITY,
    GCS_PK_SAVE_INVALID_SAVE,
    GCS_PK_SAVE_PHONE_UNSUPPORTED,
    GCS_PK_SAVE_ZLIB_ERROR
} gcs_pk_save_result;

/* Parses exactly one raw ZIP archive, without the sync revision prefix.
 * Requires zlib. Output is replaced only on success; neither the identity
 * nor any pointers into the archive are returned. ZIP and save checksums,
 * sizes, both entry headers and the identity's IMEI are validated. Phone
 * saves (encrypted, 0x295c bytes) are detected but not decrypted. */
gcs_pk_save_result gcs_pk_save_parse(const void *archive, size_t archive_len, gcs_pk_save *out);

#ifdef __cplusplus
}
#endif
#endif
