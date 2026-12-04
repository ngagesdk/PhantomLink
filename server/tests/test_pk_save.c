/* Standalone: cc -std=c99 -Wall -Wextra -Iserver/src server/tests/test_pk_save.c
 * server/src/gcs_pk_save.c -lz -o test_pk_save */
#include "gcs_pk_save.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <zlib.h>

#define SAVE_SIZE 0x2958
#define CAP       50000
static unsigned char zipbuf[CAP], save[SAVE_SIZE + 4];
static const unsigned char identity[] = "imei=000000000000000\n";
static size_t local[2], central[2], descriptor[2], data_pos[2], eocd, ziplen;

static void w16(size_t p, unsigned v)
{
    zipbuf[p] = (unsigned char)v;
    zipbuf[p + 1] = (unsigned char)(v >> 8);
}
static void w32(size_t p, unsigned long v)
{
    w16(p, (unsigned)v);
    w16(p + 2, (unsigned)(v >> 16));
}
static void s32(size_t p, unsigned long v)
{
    save[p] = (unsigned char)v;
    save[p + 1] = (unsigned char)(v >> 8);
    save[p + 2] = (unsigned char)(v >> 16);
    save[p + 3] = (unsigned char)(v >> 24);
}
static void checksum_save(void) { s32(SAVE_SIZE - 4, crc32(0, save, SAVE_SIZE - 4)); }

static void make_zip(int compressed, int descriptors, size_t save_len, const unsigned char *id, size_t id_len)
{
    const char *names[] = { "save.dat", "identity.cfg" };
    const unsigned char *contents[] = { save, id };
    size_t sizes[] = { save_len, id_len }, csizes[2], pos = 0, cd, i;
    unsigned long crcs[2];
    memset(zipbuf, 0, sizeof(zipbuf));
    for (i = 0; i < 2; ++i) {
        size_t n = strlen(names[i]);
        local[i] = pos;
        w32(pos, 0x04034b50);
        w16(pos + 4, 20);
        w16(pos + 6, descriptors ? 8 : 0);
        w16(pos + 8, compressed ? 8 : 0);
        w16(pos + 26, (unsigned)n);
        memcpy(zipbuf + pos + 30, names[i], n);
        pos += 30 + n;
        data_pos[i] = pos;
        crcs[i] = crc32(0, contents[i], (uInt)sizes[i]);
        if (compressed) {
            z_stream s;
            memset(&s, 0, sizeof(s));
            assert(deflateInit2(&s, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) == Z_OK);
            s.next_in = (Bytef *)contents[i];
            s.avail_in = (uInt)sizes[i];
            s.next_out = zipbuf + pos;
            s.avail_out = (uInt)(CAP - pos);
            assert(deflate(&s, Z_FINISH) == Z_STREAM_END);
            csizes[i] = s.total_out;
            deflateEnd(&s);
        } else {
            memcpy(zipbuf + pos, contents[i], sizes[i]);
            csizes[i] = sizes[i];
        }
        pos += csizes[i];
        descriptor[i] = pos;
        if (descriptors) {
            if (descriptors == 1) {
                w32(pos, 0x08074b50);
                pos += 4;
            }
            w32(pos, crcs[i]);
            w32(pos + 4, csizes[i]);
            w32(pos + 8, sizes[i]);
            pos += 12;
        } else {
            w32(local[i] + 14, crcs[i]);
            w32(local[i] + 18, csizes[i]);
            w32(local[i] + 22, sizes[i]);
        }
    }
    cd = pos;
    for (i = 0; i < 2; ++i) {
        size_t n = strlen(names[i]);
        central[i] = pos;
        w32(pos, 0x02014b50);
        w16(pos + 4, 20);
        w16(pos + 6, 20);
        w16(pos + 8, descriptors ? 8 : 0);
        w16(pos + 10, compressed ? 8 : 0);
        w32(pos + 16, crcs[i]);
        w32(pos + 20, csizes[i]);
        w32(pos + 24, sizes[i]);
        w16(pos + 28, (unsigned)n);
        w32(pos + 42, local[i]);
        memcpy(zipbuf + pos + 46, names[i], n);
        pos += 46 + n;
    }
    eocd = pos;
    w32(pos, 0x06054b50);
    w16(pos + 8, 2);
    w16(pos + 10, 2);
    w32(pos + 12, pos - cd);
    w32(pos + 16, cd);
    ziplen = pos + 22;
}

static void expect(gcs_pk_save_result code)
{
    gcs_pk_save out, old;
    memset(&out, 0xa5, sizeof(out));
    old = out;
    assert(gcs_pk_save_parse(zipbuf, ziplen, &out) == code);
    if (code != GCS_PK_SAVE_OK) {
        assert(memcmp(&out, &old, sizeof(out)) == 0);
    }
}

int main(void)
{
    gcs_pk_save out;
    size_t i;
    memset(save, 0, sizeof(save));
    save[0] = 2;
    save[1] = 3;
    save[2] = 4;
    save[3] = 9;
    save[7] = 17;
    save[9] = 0x12;
    save[10] = 0x34;
    save[11] = 0x56;
    save[12] = 0x65;
    save[13] = 0x43;
    save[14] = 0x21;
    save[16] = 7;
    save[22] = 8;
    save[23] = 0x34;
    save[24] = 0x12;
    memcpy(save + 0x20, "example", 7);
    save[0x34] = 12;
    save[0x34 + 14] = 5;
    save[0x34 + 19] = 0x67;
    save[0x34 + 23] = 0x45;
    save[0x1694 + 16 * 3] = 6;
    save[0x1694 + 16 * 3 + 1] = 9;
    save[0x1694 + 16 * 3 + 5] = 4;
    checksum_save();
    for (i = 0; i < 6; ++i) {
        make_zip((int)(i & 1), (int)(i / 2), SAVE_SIZE, identity, sizeof(identity) - 1);
        assert(gcs_pk_save_parse(zipbuf, ziplen, &out) == GCS_PK_SAVE_OK);
        assert(out.vp == 0x123456 && out.loot == 0x654321);
        assert(out.unit_count == 2 && out.item_count == 3 && out.equipment_count == 4 && out.unit_level == 9);
        assert(out.current_area == 17 && out.progress == 7 && out.field_background == 8);
        assert(out.kingdom_name_index == 0x1234 && !strcmp((char *)out.player_name, "example"));
        assert(out.units[0].type == 12 && out.units[0].rank == 5 && out.units[0].name_index == 0x4567);
        assert(out.equip[3].kind == 6 && out.equip[3].id == 9 && out.equip[3].rank == 4);
        assert(gcs_pk_save_parse(zipbuf, ziplen - 1, &out) == GCS_PK_SAVE_INVALID_ARCHIVE);
    }
    make_zip(1, 1, SAVE_SIZE, identity, sizeof(identity) - 1);
    zipbuf[descriptor[0] + 4] ^= 1;
    expect(GCS_PK_SAVE_INVALID_ARCHIVE);
    make_zip(1, 0, SAVE_SIZE, identity, sizeof(identity) - 1);
    zipbuf[local[0] + 30] ^= 1;
    expect(GCS_PK_SAVE_INVALID_ARCHIVE);
    make_zip(0, 0, SAVE_SIZE, identity, sizeof(identity) - 1);
    zipbuf[data_pos[0] + 100] ^= 1;
    expect(GCS_PK_SAVE_INVALID_ARCHIVE);
    make_zip(0, 0, SAVE_SIZE, identity, sizeof(identity) - 1);
    zipbuf[central[0] + 16] ^= 1;
    expect(GCS_PK_SAVE_INVALID_ARCHIVE);
    make_zip(0, 0, SAVE_SIZE, identity, sizeof(identity) - 1);
    w32(central[1] + 42, local[0]);
    expect(GCS_PK_SAVE_INVALID_ARCHIVE);
    make_zip(0, 0, SAVE_SIZE, identity, sizeof(identity) - 1);
    w16(central[0] + 8, 1);
    expect(GCS_PK_SAVE_INVALID_ARCHIVE);
    make_zip(0, 0, SAVE_SIZE, (const unsigned char *)"imei=123456789012345\n", 21);
    expect(GCS_PK_SAVE_INVALID_IDENTITY);
    make_zip(0, 0, SAVE_SIZE + 4, identity, sizeof(identity) - 1);
    expect(GCS_PK_SAVE_PHONE_UNSUPPORTED);
    save[200] ^= 1;
    make_zip(0, 0, SAVE_SIZE, identity, sizeof(identity) - 1);
    expect(GCS_PK_SAVE_INVALID_SAVE);
    save[0] = 51;
    checksum_save();
    make_zip(0, 0, SAVE_SIZE, identity, sizeof(identity) - 1);
    expect(GCS_PK_SAVE_INVALID_SAVE);
    assert(gcs_pk_save_parse(NULL, 0, &out) == GCS_PK_SAVE_INVALID_ARGUMENT);
    assert(gcs_pk_save_parse(zipbuf, ziplen, NULL) == GCS_PK_SAVE_INVALID_ARGUMENT);
    puts("pk save tests passed");
    return 0;
}
