/* SPDX-License-Identifier: MIT */
#include "gcs_pk_save.h"

#include <string.h>
#include <zlib.h>

#define SAVE_SIZE    0x2958u
#define PHONE_SIZE   0x295cu
#define IDENTITY_MAX 4096u
#define LOCAL_SIG    0x04034b50u
#define CENTRAL_SIG  0x02014b50u
#define END_SIG      0x06054b50u
#define DESC_SIG     0x08074b50u

static uint16_t le16(const unsigned char *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t le32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t be24(const unsigned char *p)
{
    return ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
}

static int in_range(size_t off, size_t n, size_t end)
{
    return off <= end && n <= end - off;
}

static int extra_valid(const unsigned char *p, size_t n)
{
    size_t pos = 0;
    while (pos < n) {
        size_t size;
        if (!in_range(pos, 4, n) || le16(p + pos) == 1) {
            return 0;
        }
        size = le16(p + pos + 2);
        pos += 4;
        if (!in_range(pos, size, n)) {
            return 0;
        }
        pos += size;
    }
    return 1;
}

static int identity_valid(const unsigned char *p, size_t n)
{
    size_t pos = 0;
    int found = 0;
    while (pos < n) {
        size_t start = pos, i;
        int sum = 0;
        while (pos < n && p[pos] != '\n' && p[pos] != '\r') {
            ++pos;
        }
        if (pos - start >= 5 && memcmp(p + start, "imei=", 5) == 0) {
            if (++found != 1 || pos - start != 20) {
                return 0;
            }
            for (i = 0; i < 15; ++i) {
                int d = p[start + 5 + i] - '0';
                if (d < 0 || d > 9) {
                    return 0;
                }
                if (i < 14) {
                    if (i & 1) {
                        d *= 2;
                        if (d > 9) {
                            d -= 9;
                        }
                    }
                    sum += d;
                } else if (d != (10 - sum % 10) % 10) {
                    return 0;
                }
            }
        }
        if (pos < n) {
            ++pos;
        }
    }
    return found == 1;
}

/* The two permitted entries are fully validated, including their descriptors;
 * no data from the identity is returned to the caller. */
gcs_pk_save_result gcs_pk_save_parse(const void *archive, size_t len, gcs_pk_save *out)
{
    const unsigned char *z = (const unsigned char *)archive, *end;
    unsigned char save[PHONE_SIZE], identity[IDENTITY_MAX], empty;
    size_t eocd, cd, cd_end, pos, i, starts[2], ends[2], save_len = 0, id_len = 0;
    int seen = 0;
    gcs_pk_save result;

    if (!z || !out) {
        return GCS_PK_SAVE_INVALID_ARGUMENT;
    }
    if (len < 22 || len > GCS_PK_SAVE_ARCHIVE_MAX) {
        return GCS_PK_SAVE_INVALID_ARCHIVE;
    }
    eocd = len - 22;
    for (;;) {
        if (le32(z + eocd) == END_SIG && le16(z + eocd + 20) == len - eocd - 22) {
            break;
        }
        if (eocd == 0 || len - eocd >= 22u + 65535u) {
            return GCS_PK_SAVE_INVALID_ARCHIVE;
        }
        --eocd;
    }
    end = z + eocd;
    cd = le32(end + 16);
    if (le16(end + 4) || le16(end + 6) || le16(end + 8) != 2 || le16(end + 10) != 2 ||
        !in_range(cd, le32(end + 12), eocd) || cd + le32(end + 12) != eocd) {
        return GCS_PK_SAVE_INVALID_ARCHIVE;
    }
    cd_end = eocd;
    pos = cd;
    for (i = 0; i < 2; ++i) {
        const unsigned char *c, *l, *data;
        unsigned char *dst;
        size_t nlen, extra, comment, loff, data_off, entry_end, usize, csize, limit;
        uint32_t checksum;
        uint16_t flags, method;
        int which;
        if (!in_range(pos, 46, cd_end) || le32(z + pos) != CENTRAL_SIG) {
            return GCS_PK_SAVE_INVALID_ARCHIVE;
        }
        c = z + pos;
        flags = le16(c + 8);
        method = le16(c + 10);
        checksum = le32(c + 16);
        csize = le32(c + 20);
        usize = le32(c + 24);
        nlen = le16(c + 28);
        extra = le16(c + 30);
        comment = le16(c + 32);
        if (!in_range(pos + 46, nlen + extra + comment, cd_end) || le16(c + 34) != 0 ||
            (flags & ~0x080eu) || (method != 0 && method != 8) ||
            (method == 0 && (flags & 6)) || !extra_valid(c + 46 + nlen, extra)) {
            return GCS_PK_SAVE_INVALID_ARCHIVE;
        }
        if (nlen == 8 && memcmp(c + 46, "save.dat", 8) == 0) {
            which = 1;
            dst = save;
            limit = PHONE_SIZE;
            save_len = usize;
        } else if (nlen == 12 && memcmp(c + 46, "identity.cfg", 12) == 0) {
            which = 2;
            dst = identity;
            limit = IDENTITY_MAX;
            id_len = usize;
        } else {
            return GCS_PK_SAVE_INVALID_ARCHIVE;
        }
        if ((seen & which) || usize > limit) {
            return GCS_PK_SAVE_INVALID_ARCHIVE;
        }
        seen |= which;
        loff = le32(c + 42);
        if (!in_range(loff, 30, cd) || le32(z + loff) != LOCAL_SIG) {
            return GCS_PK_SAVE_INVALID_ARCHIVE;
        }
        l = z + loff;
        if (le16(l + 4) != le16(c + 6) || le16(l + 6) != flags || le16(l + 8) != method ||
            le32(l + 10) != le32(c + 12) || le16(l + 26) != nlen ||
            !in_range(loff + 30, nlen + le16(l + 28), cd) || memcmp(l + 30, c + 46, nlen) != 0 ||
            !extra_valid(l + 30 + nlen, le16(l + 28))) {
            return GCS_PK_SAVE_INVALID_ARCHIVE;
        }
        if (!(flags & 8)) {
            if (le32(l + 14) != checksum || le32(l + 18) != csize || le32(l + 22) != usize) {
                return GCS_PK_SAVE_INVALID_ARCHIVE;
            }
        } else if ((le32(l + 14) && le32(l + 14) != checksum) ||
                   (le32(l + 18) && le32(l + 18) != csize) ||
                   (le32(l + 22) && le32(l + 22) != usize)) {
            return GCS_PK_SAVE_INVALID_ARCHIVE;
        }
        data_off = loff + 30 + nlen + le16(l + 28);
        if (!in_range(data_off, csize, cd) || (method == 0 && csize != usize)) {
            return GCS_PK_SAVE_INVALID_ARCHIVE;
        }
        data = z + data_off;
        entry_end = data_off + csize;
        if (flags & 8) {
            size_t d = entry_end;
            if (!in_range(d, 12, cd)) {
                return GCS_PK_SAVE_INVALID_ARCHIVE;
            }
            if (!(le32(z + d) == checksum && le32(z + d + 4) == csize && le32(z + d + 8) == usize)) {
                if (le32(z + d) != DESC_SIG || !in_range(d, 16, cd)) {
                    return GCS_PK_SAVE_INVALID_ARCHIVE;
                }
                d += 4;
                if (le32(z + d) != checksum || le32(z + d + 4) != csize || le32(z + d + 8) != usize) {
                    return GCS_PK_SAVE_INVALID_ARCHIVE;
                }
            }
            entry_end = d + 12;
        }
        starts[i] = loff;
        ends[i] = entry_end;
        if (i && starts[0] < ends[1] && starts[1] < ends[0]) {
            return GCS_PK_SAVE_INVALID_ARCHIVE;
        }
        if (method == 0) {
            memcpy(dst, data, usize);
        } else {
            z_stream stream;
            int rc;
            memset(&stream, 0, sizeof(stream));
            rc = inflateInit2(&stream, -MAX_WBITS);
            if (rc != Z_OK) {
                return GCS_PK_SAVE_ZLIB_ERROR;
            }
            stream.next_in = (Bytef *)data;
            stream.avail_in = (uInt)csize;
            stream.next_out = usize ? dst : &empty;
            stream.avail_out = (uInt)(usize ? usize : 1);
            rc = inflate(&stream, Z_FINISH);
            if (rc != Z_STREAM_END || stream.total_in != csize || stream.total_out != usize) {
                inflateEnd(&stream);
                return rc == Z_MEM_ERROR ? GCS_PK_SAVE_ZLIB_ERROR : GCS_PK_SAVE_INVALID_ARCHIVE;
            }
            inflateEnd(&stream);
        }
        if ((uint32_t)crc32(0, dst, (uInt)usize) != checksum) {
            return GCS_PK_SAVE_INVALID_ARCHIVE;
        }
        pos += 46 + nlen + extra + comment;
    }
    if (pos != cd_end || seen != 3) {
        return GCS_PK_SAVE_INVALID_ARCHIVE;
    }
    if (!identity_valid(identity, id_len)) {
        return GCS_PK_SAVE_INVALID_IDENTITY;
    }
    if (save_len == PHONE_SIZE) {
        return GCS_PK_SAVE_PHONE_UNSUPPORTED;
    }
    if (save_len != SAVE_SIZE || (uint32_t)crc32(0, save, SAVE_SIZE - 4) != le32(save + SAVE_SIZE - 4) ||
        save[0] > GCS_PK_SAVE_UNIT_SLOTS) {
        return GCS_PK_SAVE_INVALID_SAVE;
    }
    memset(&result, 0, sizeof(result));
    result.unit_count = save[0];
    result.item_count = save[1];
    result.equipment_count = save[2];
    result.unit_level = save[3];
    result.current_area = save[7];
    result.vp = be24(save + 9);
    result.loot = be24(save + 12);
    result.progress = save[16];
    result.field_background = save[22];
    result.kingdom_name_index = le16(save + 23);
    memcpy(result.player_name, save + 0x20, 20);
    for (i = 0; i < GCS_PK_SAVE_UNIT_SLOTS; ++i) {
        const unsigned char *u = save + 0x34 + i * 0x20;
        result.units[i].type = u[0];
        result.units[i].rank = u[14];
        result.units[i].name_index = (uint16_t)(u[19] | ((uint16_t)u[23] << 8));
    }
    for (i = 0; i < GCS_PK_SAVE_EQUIP_SLOTS; ++i) {
        const unsigned char *e = save + 0x1694 + i * 0x10;
        result.equip[i].kind = e[0];
        result.equip[i].id = e[1];
        result.equip[i].rank = e[5];
    }
    *out = result;
    return GCS_PK_SAVE_OK;
}
