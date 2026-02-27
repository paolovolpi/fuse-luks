#include "crypto_io.h"
#include "luks.h"

#include <ext2fs/ext2fs.h>
#include <openssl/evp.h>
#include <openssl/err.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <endian.h>
#include <errno.h>

/* ── Retry wrappers for partial reads/writes ──────────────────── */

static ssize_t pread_full(int fd, void *buf, size_t count, off_t offset)
{
    ssize_t total = 0;
    while ((size_t)total < count) {
        ssize_t n = pread(fd, (uint8_t *)buf + total,
                          count - (size_t)total, offset + total);
        if (n <= 0) return -1;
        total += n;
    }
    return total;
}

static ssize_t pwrite_full(int fd, const void *buf, size_t count, off_t offset)
{
    ssize_t total = 0;
    while ((size_t)total < count) {
        ssize_t n = pwrite(fd, (const uint8_t *)buf + total,
                           count - (size_t)total, offset + total);
        if (n <= 0) return -1;
        total += n;
    }
    return total;
}

/* ── Per-channel private state ────────────────────────────────── */

struct luks_io_private {
    int                fd;
    struct luks_params params;      /* owned copy — volume_key must outlive the channel */
    int                block_size;
    const EVP_CIPHER  *cipher_evp;
};

/* Global set before ext2fs_open() — safe in single-threaded context */
static struct luks_params *g_luks_params = NULL;

void luks_io_set_params(struct luks_params *params)
{
    g_luks_params = params;
}

/* ── Cipher selection ─────────────────────────────────────────── */

static const EVP_CIPHER *select_cipher(const struct luks_params *p)
{
    /* Only aes-xts-plain64 is supported */
    if (strncmp(p->cipher, "aes", 3) != 0) {
        fprintf(stderr, "Unsupported cipher: %s\n", p->cipher);
        return NULL;
    }
    if (strncmp(p->cipher_mode, "xts-plain64", 11) != 0) {
        fprintf(stderr, "Unsupported cipher mode: %s\n", p->cipher_mode);
        return NULL;
    }

    /* AES-128-XTS: 32-byte key (2×16)
     * AES-256-XTS: 64-byte key (2×32) */
    switch (p->volume_key_size) {
    case 32: return EVP_aes_128_xts();
    case 64: return EVP_aes_256_xts();
    default:
        fprintf(stderr, "Unsupported AES-XTS key size: %zu bytes\n",
                p->volume_key_size);
        return NULL;
    }
}

/* ── Sector encrypt/decrypt ───────────────────────────────────── */

/* Process one sector (sector_size bytes).
 * sector_num: 0-based crypto-sector index within the data area.
 * The XTS IV is sector_num * (sector_size / 512), i.e. the 512-byte sector
 * number — matching dm-crypt xts-plain64 regardless of sector_size.
 * in/out may be the same pointer only if they're actually the same buffer.
 * Returns 0 on success, -1 on error. */
static int crypt_sector(const struct luks_io_private *priv,
                        uint64_t sector_num,
                        const uint8_t *in, uint8_t *out,
                        int encrypt)
{
    /* XTS IV: 64-bit 512-byte sector number in little-endian, zero-padded to 16 bytes */
    uint8_t iv[16] = {0};
    uint64_t iv_sector = sector_num * (priv->params.sector_size / 512ULL);
    uint64_t le_num = htole64(iv_sector);
    memcpy(iv, &le_num, sizeof(le_num));

    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    if (!ctx)
        return -1;

    EVP_CIPHER_CTX_set_padding(ctx, 0);

    int ok;
    if (encrypt)
        ok = EVP_EncryptInit_ex(ctx, priv->cipher_evp, NULL,
                                priv->params.volume_key, iv);
    else
        ok = EVP_DecryptInit_ex(ctx, priv->cipher_evp, NULL,
                                priv->params.volume_key, iv);

    if (!ok) {
        EVP_CIPHER_CTX_free(ctx);
        return -1;
    }

    int outlen = 0;
    if (encrypt)
        ok = EVP_EncryptUpdate(ctx, out, &outlen, in,
                               (int)priv->params.sector_size);
    else
        ok = EVP_DecryptUpdate(ctx, out, &outlen, in,
                               (int)priv->params.sector_size);

    EVP_CIPHER_CTX_free(ctx);
    return (ok && (uint32_t)outlen == priv->params.sector_size) ? 0 : -1;
}

/* ── Core read/write ──────────────────────────────────────────── */

/* block: ext2fs logical block number
 * count: if positive, number of blocks; if negative, number of bytes
 * Returns 0 on success, ext2 error code on failure. */
static errcode_t do_io(struct luks_io_private *priv,
                       unsigned long long block, int count,
                       void *buf, int write_op)
{
    uint32_t sector_size = priv->params.sector_size;
    size_t size;
    off_t logical_offset; /* byte offset within the data area */

    if (count >= 0) {
        size           = (size_t)count * (size_t)priv->block_size;
        logical_offset = (off_t)block  * (off_t)priv->block_size;
    } else {
        size           = (size_t)(-(long)count);
        logical_offset = (off_t)block  * (off_t)priv->block_size;
    }

    if (size == 0)
        return 0;

    uint8_t *sector_buf = malloc(sector_size);
    uint8_t *plain_buf  = malloc(sector_size);
    if (!sector_buf || !plain_buf) {
        free(sector_buf);
        free(plain_buf);
        return EXT2_ET_NO_MEMORY;
    }

    errcode_t ret = 0;
    size_t done = 0;

    while (done < size) {
        /* Current logical byte position within the data area */
        off_t    cur_logical  = logical_offset + (off_t)done;
        uint64_t sector_num   = (uint64_t)cur_logical / sector_size;
        uint32_t in_sec_off   = (uint32_t)((uint64_t)cur_logical % sector_size);
        /* How many bytes to consume from this sector */
        size_t   chunk        = (size_t)sector_size - in_sec_off;
        if (chunk > size - done) chunk = size - done;
        /* File offset of the sector boundary in the LUKS container */
        off_t    sec_file_off = (off_t)priv->params.data_offset_bytes
                              + (off_t)sector_num * (off_t)sector_size;

        if (write_op) {
            int partial = (in_sec_off != 0) || (chunk < sector_size);
            if (partial) {
                /* Read-modify-write: preserve bytes outside [in_sec_off, in_sec_off+chunk) */
                if (pread_full(priv->fd, sector_buf, sector_size, sec_file_off)
                        != (ssize_t)sector_size) { ret = EIO; break; }
                if (crypt_sector(priv, sector_num, sector_buf, plain_buf, 0) < 0)
                    { ret = EIO; break; }
                memcpy(plain_buf + in_sec_off, (const uint8_t *)buf + done, chunk);
                if (crypt_sector(priv, sector_num, plain_buf, sector_buf, 1) < 0)
                    { ret = EIO; break; }
            } else {
                /* Full sector: encrypt directly from caller's buffer */
                if (crypt_sector(priv, sector_num,
                                 (const uint8_t *)buf + done, sector_buf, 1) < 0)
                    { ret = EIO; break; }
            }
            if (pwrite_full(priv->fd, sector_buf, sector_size, sec_file_off)
                    != (ssize_t)sector_size) { ret = EIO; break; }
        } else {
            /* Read: decrypt sector, copy relevant bytes to caller's buffer */
            if (pread_full(priv->fd, sector_buf, sector_size, sec_file_off)
                    != (ssize_t)sector_size) { ret = EIO; break; }
            if (crypt_sector(priv, sector_num, sector_buf, plain_buf, 0) < 0)
                { ret = EIO; break; }
            memcpy((uint8_t *)buf + done, plain_buf + in_sec_off, chunk);
        }

        done += chunk;
    }

    free(sector_buf);
    free(plain_buf);
    return ret;
}

/* ── io_manager callbacks ─────────────────────────────────────── */

static struct struct_io_manager luks_io_manager_struct; /* forward decl */

static errcode_t luks_io_open(const char *name, int flags,
                               io_channel *channel_out)
{
    if (!g_luks_params) {
        fprintf(stderr, "crypto_io: luks_params not set\n");
        return EIO;
    }

    const EVP_CIPHER *cipher = select_cipher(g_luks_params);
    if (!cipher)
        return EIO;

    io_channel ch;
    if (ext2fs_get_mem(sizeof(struct struct_io_channel), &ch))
        return EXT2_ET_NO_MEMORY;
    memset(ch, 0, sizeof(struct struct_io_channel));

    ch->magic      = EXT2_ET_MAGIC_IO_CHANNEL;
    ch->manager    = &luks_io_manager_struct;
    ch->name       = strdup(name); /* BUG-6: checked below */
    ch->block_size = 1024;
    ch->refcount   = 1;

    if (!ch->name) {
        ext2fs_free_mem(&ch);
        return EXT2_ET_NO_MEMORY;
    }

    struct luks_io_private *priv;
    if (ext2fs_get_mem(sizeof(*priv), &priv)) {
        free(ch->name);
        ext2fs_free_mem(&ch);
        return EXT2_ET_NO_MEMORY;
    }
    memset(priv, 0, sizeof(*priv));

    int open_flags = ((flags & IO_FLAG_RW) ? O_RDWR : O_RDONLY) | O_CLOEXEC; /* BUG-7 */
    priv->fd = open(name, open_flags);
    if (priv->fd < 0) {
        fprintf(stderr, "crypto_io: open(%s): %s\n", name, strerror(errno));
        ext2fs_free_mem(&priv);
        free(ch->name);
        ext2fs_free_mem(&ch);
        return EIO; /* BUG-12: was EXT2_ET_NO_MEMORY, open() failed, not malloc */
    }

    /* Deep-copy params so the channel owns the key — caller can free theirs */
    priv->params           = *g_luks_params;
    priv->params.volume_key = malloc(g_luks_params->volume_key_size);
    if (!priv->params.volume_key) {
        close(priv->fd);
        ext2fs_free_mem(&priv);
        free(ch->name);
        ext2fs_free_mem(&ch);
        return EXT2_ET_NO_MEMORY;
    }
    memcpy(priv->params.volume_key, g_luks_params->volume_key,
           g_luks_params->volume_key_size);

    priv->block_size = 1024;
    priv->cipher_evp = cipher;
    ch->private_data = priv;

    *channel_out = ch;
    return 0;
}

static errcode_t luks_io_close(io_channel channel)
{
    struct luks_io_private *priv = channel->private_data;
    if (priv) {
        if (priv->fd >= 0)
            close(priv->fd);
        if (priv->params.volume_key) {
            explicit_bzero(priv->params.volume_key, priv->params.volume_key_size);
            free(priv->params.volume_key);
        }
        ext2fs_free_mem(&priv);
    }
    if (channel->name)
        free(channel->name);
    ext2fs_free_mem(&channel);
    return 0;
}

static errcode_t luks_io_set_blksize(io_channel channel, int blksize)
{
    struct luks_io_private *priv = channel->private_data;
    priv->block_size = blksize;
    channel->block_size = blksize;
    return 0;
}

static errcode_t luks_io_read_blk(io_channel ch, unsigned long block,
                                   int count, void *buf)
{
    return do_io(ch->private_data, block, count, buf, 0);
}

static errcode_t luks_io_write_blk(io_channel ch, unsigned long block,
                                    int count, const void *buf)
{
    return do_io(ch->private_data, block, count, (void *)buf, 1);
}

static errcode_t luks_io_read_blk64(io_channel ch, unsigned long long block,
                                     int count, void *buf)
{
    return do_io(ch->private_data, block, count, buf, 0);
}

static errcode_t luks_io_write_blk64(io_channel ch, unsigned long long block,
                                      int count, const void *buf)
{
    return do_io(ch->private_data, block, count, (void *)buf, 1);
}

static errcode_t luks_io_write_byte(io_channel ch, unsigned long offset,
                                     int size, const void *buf)
{
    /* write_byte uses byte-level offset, not block offset.
     * For each sector touched: read-decrypt-modify-encrypt-write. */
    struct luks_io_private *priv = ch->private_data;
    uint32_t sector_size = priv->params.sector_size;
    uint64_t sec_start   = (uint64_t)offset / sector_size;

    uint8_t *sector_buf = malloc(sector_size);
    uint8_t *plain      = malloc(sector_size);
    if (!sector_buf || !plain) {
        free(sector_buf);
        free(plain);
        return EXT2_ET_NO_MEMORY;
    }

    const uint8_t *src = (const uint8_t *)buf;
    size_t remaining   = (size_t)size;
    size_t done        = 0;
    uint64_t sec       = sec_start;
    errcode_t ret      = 0;

    while (remaining > 0) {
        off_t sec_off        = (off_t)sec * sector_size;
        size_t in_sec_offset = (offset + done) % sector_size;
        size_t chunk         = sector_size - in_sec_offset;
        if (chunk > remaining) chunk = remaining;

        /* Read-modify-write */
        if (pread_full(priv->fd, sector_buf, sector_size,
                       (off_t)priv->params.data_offset_bytes + sec_off)
                != (ssize_t)sector_size) { ret = EIO; break; }
        if (crypt_sector(priv, sec, sector_buf, plain, 0) < 0)
            { ret = EIO; break; }
        memcpy(plain + in_sec_offset, src + done, chunk);
        if (crypt_sector(priv, sec, plain, sector_buf, 1) < 0)
            { ret = EIO; break; }
        if (pwrite_full(priv->fd, sector_buf, sector_size,
                        (off_t)priv->params.data_offset_bytes + sec_off)
                != (ssize_t)sector_size) { ret = EIO; break; }

        done      += chunk;
        remaining -= chunk;
        sec++;
    }

    free(sector_buf);
    free(plain);
    return ret;
}

static errcode_t luks_io_flush(io_channel channel)
{
    struct luks_io_private *priv = channel->private_data;
    return (fsync(priv->fd) == 0) ? 0 : EIO;
}

/* ── io_manager struct ────────────────────────────────────────── */

static struct struct_io_manager luks_io_manager_struct = {
    .magic        = EXT2_ET_MAGIC_IO_MANAGER,
    .name         = "LUKS AES-XTS decrypting I/O manager",
    .open         = luks_io_open,
    .close        = luks_io_close,
    .set_blksize  = luks_io_set_blksize,
    .read_blk     = luks_io_read_blk,
    .write_blk    = luks_io_write_blk,
    .flush        = luks_io_flush,
    .write_byte   = luks_io_write_byte,
    .read_blk64   = luks_io_read_blk64,
    .write_blk64  = luks_io_write_blk64,
};

io_manager luks_io_manager_get(void)
{
    return &luks_io_manager_struct;
}
