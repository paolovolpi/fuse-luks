/* fuse-luks-mkfs: create an ext4 filesystem inside a LUKS container
 *
 * Uses the same LUKS io_manager as fuse-luks.  No root required.
 *
 * Usage: fuse-luks-mkfs <image> <passphrase> [-b block_size] [-L label] [-N inodes]
 *   -b  block size in bytes: 1024, 2048, or 4096 (default: 4096)
 *   -L  volume label (up to 16 chars)
 *   -N  total number of inodes (default: auto — 1 inode per 16 KiB) */

#include "luks.h"
#include "crypto_io.h"

#include <ext2fs/ext2fs.h>
#include <et/com_err.h>
#include <uuid/uuid.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include <getopt.h>

static void die(const char *msg, errcode_t err)
{
    if (err)
        fprintf(stderr, "fuse-luks-mkfs: %s: %s\n", msg, error_message(err));
    else
        fprintf(stderr, "fuse-luks-mkfs: %s\n", msg);
    exit(2);
}

/* Calculate a sensible inode count: 1 inode per ratio bytes of data */
static unsigned long calc_inodes(uint64_t data_bytes, unsigned int block_size)
{
    uint64_t ratio = 16384; /* 16 KiB per inode — same default as mke2fs */
    uint64_t inodes = data_bytes / ratio;
    if (inodes < 16) inodes = 16;
    /* round up to a multiple of block_size / sizeof(ext2_inode) */
    unsigned long inodes_per_block = block_size / sizeof(struct ext2_inode);
    if (inodes_per_block < 1) inodes_per_block = 1;
    inodes = ((inodes + inodes_per_block - 1) / inodes_per_block)
             * inodes_per_block;
    return (unsigned long)inodes;
}

int main(int argc, char *argv[])
{
    if (argc < 3) {
        fprintf(stderr,
            "Usage: fuse-luks-mkfs <image> <passphrase> "
            "[-b 1024|2048|4096] [-L label] [-N inodes]\n");
        return 2;
    }

    const char *device     = argv[1];
    const char *passphrase = argv[2];
    unsigned int block_size = 4096;
    const char  *label      = "";
    unsigned long n_inodes  = 0; /* 0 = auto */

    /* shift past device and passphrase before getopt */
    optind = 3;
    int opt;
    while ((opt = getopt(argc, argv, "b:L:N:")) != -1) {
        switch (opt) {
        case 'b':
            block_size = (unsigned)atoi(optarg);
            if (block_size != 1024 && block_size != 2048 && block_size != 4096)
                die("block size must be 1024, 2048, or 4096", 0);
            break;
        case 'L':
            label = optarg;
            if (strlen(label) > 16)
                die("label must be ≤16 characters", 0);
            break;
        case 'N':
            n_inodes = (unsigned long)atol(optarg);
            break;
        default:
            fprintf(stderr,
                "Usage: fuse-luks-mkfs <image> <passphrase> "
                "[-b 1024|2048|4096] [-L label] [-N inodes]\n");
            return 2;
        }
    }

    initialize_ext2_error_table();

    /* ── Open LUKS ──────────────────────────────────────────────── */
    struct luks_params p;
    printf("Opening LUKS container …\n");
    if (luks_get_params(device, passphrase, &p) < 0)
        die("failed to open LUKS container", 0);

    printf("  cipher: %s-%s, key=%zu bytes, sector=%u, data@+%llu bytes\n",
           p.cipher, p.cipher_mode, p.volume_key_size, p.sector_size,
           (unsigned long long)p.data_offset_bytes);

    /* ── Detect data area size ──────────────────────────────────── */
    struct stat st;
    if (stat(device, &st) < 0)
        die("stat failed", 0);

    if ((uint64_t)st.st_size <= p.data_offset_bytes)
        die("image file is smaller than LUKS data offset", 0);

    uint64_t data_bytes = (uint64_t)st.st_size - p.data_offset_bytes;
    uint64_t num_blocks = data_bytes / block_size;

    if (num_blocks < 64)
        die("data area too small (need at least 64 blocks)", 0);

    if (n_inodes == 0)
        n_inodes = calc_inodes(data_bytes, block_size);

    printf("  data area: %llu bytes → %llu blocks of %u bytes\n",
           (unsigned long long)data_bytes,
           (unsigned long long)num_blocks,
           block_size);
    printf("  inodes: %lu\n", n_inodes);

    /* ── Set up superblock parameters ──────────────────────────── */
    struct ext2_super_block param;
    memset(&param, 0, sizeof(param));

    ext2fs_blocks_count_set(&param, num_blocks);
    param.s_log_block_size = (block_size == 1024) ? 0
                           : (block_size == 2048) ? 1 : 2;
    param.s_blocks_per_group  = 8 * block_size;
    /* inodes_per_group must be a multiple of inodes-per-block and ≥16 */
    unsigned long ipb = block_size / 256; /* 256-byte inodes */
    if (ipb < 1) ipb = 1;
    unsigned long groups = (num_blocks + param.s_blocks_per_group - 1)
                           / param.s_blocks_per_group;
    if (groups < 1) groups = 1;
    unsigned long ipg = (n_inodes + groups - 1) / groups;
    ipg = ((ipg + ipb - 1) / ipb) * ipb;
    if (ipg < 16) ipg = 16;
    param.s_inodes_per_group = (unsigned)ipg;

    param.s_inode_size = 256;  /* 256-byte inodes — must be set before ext2fs_initialize */

    if (label[0])
        strncpy((char *)param.s_volume_name, label, 16);

    /* Set modern ext4 features in param BEFORE ext2fs_initialize.
     * ext2fs_initialize inspects the feature bits to set up s_checksum_type,
     * generate a UUID, seed the CRC32c checksum, and configure metadata_csum
     * infrastructure.  Setting features on fs->super after the call leaves
     * s_checksum_type = 0 and an all-zero UUID, which the kernel rejects. */
    ext2fs_set_feature_extents(&param);
    ext2fs_set_feature_dir_index(&param);
    ext2fs_set_feature_large_file(&param);
    ext2fs_set_feature_metadata_csum(&param);
    ext2fs_set_feature_csum_seed(&param);   /* store seed in sb, decouple from UUID */
    ext2fs_set_feature_sparse_super(&param);
    ext2fs_set_feature_filetype(&param);
    ext2fs_set_feature_extra_isize(&param);

    /* ── Initialize filesystem ──────────────────────────────────── */
    luks_io_set_params(&p);

    ext2_filsys fs = NULL;
    errcode_t err = ext2fs_initialize(device,
                                      EXT2_FLAG_SKIP_MMP,
                                      &param,
                                      luks_io_manager_get(), &fs);
    if (err) die("ext2fs_initialize", err);

    /* ext2fs_initialize does not copy s_volume_name or honour s_inodes_per_group
     * from param — set them directly on fs->super before allocate_tables. */
    if (label[0]) {
        memset(fs->super->s_volume_name, 0, EXT2_LABEL_LEN);
        memcpy(fs->super->s_volume_name, label,
               strlen(label) < EXT2_LABEL_LEN ? strlen(label) : EXT2_LABEL_LEN);
    }
    if (n_inodes > 0) {
        unsigned long ipb2  = block_size / 256;
        if (ipb2 < 1) ipb2 = 1;
        unsigned long g2    = (num_blocks + param.s_blocks_per_group - 1)
                              / param.s_blocks_per_group;
        if (g2 < 1) g2 = 1;
        unsigned long ipg2  = (n_inodes + g2 - 1) / g2;
        ipg2 = ((ipg2 + ipb2 - 1) / ipb2) * ipb2;
        if (ipg2 < 16) ipg2 = 16;
        fs->super->s_inodes_per_group = (unsigned)ipg2;
        fs->super->s_inodes_count     = (unsigned)(ipg2 * g2);
    }
    /* Explicitly bootstrap metadata_csum: some libext2fs versions do not
     * call ext2fs_init_csum_seed() inside ext2fs_initialize() even when the
     * feature is present in param.  We must set s_checksum_type and seed the
     * CRC32c before ext2fs_allocate_tables() writes checksummed metadata.
     * With csum_seed enabled, s_checksum_seed stores the seed explicitly so
     * UUID changes never invalidate existing checksums. */
    if (ext2fs_has_feature_metadata_csum(fs->super)) {
        if (uuid_is_null(fs->super->s_uuid))
            uuid_generate(fs->super->s_uuid);
        fs->super->s_checksum_type = EXT2_CRC32C_CHKSUM;
        if (ext2fs_has_feature_csum_seed(fs->super))
            fs->super->s_checksum_seed = ext2fs_crc32c_le(~0,
                                             fs->super->s_uuid,
                                             sizeof(fs->super->s_uuid));
        ext2fs_init_csum_seed(fs);
    }
    ext2fs_mark_super_dirty(fs);

    /* extra_isize min/want fields are not in the param prototype */
    fs->super->s_min_extra_isize  = 28;
    fs->super->s_want_extra_isize = 28;

    /* Timestamps */
    uint32_t now = (uint32_t)time(NULL);
    fs->super->s_mkfs_time = now;
    fs->super->s_wtime     = now;

    /* Creator */
    fs->super->s_creator_os  = EXT2_OS_LINUX;
    fs->super->s_rev_level   = EXT2_DYNAMIC_REV;
    fs->super->s_first_ino   = EXT2_GOOD_OLD_FIRST_INO;

    printf("Allocating group tables …\n");
    err = ext2fs_allocate_tables(fs);
    if (err) { ext2fs_close(fs); die("ext2fs_allocate_tables", err); }

    printf("Writing bitmaps …\n");
    err = ext2fs_write_bitmaps(fs);
    if (err) { ext2fs_close(fs); die("ext2fs_write_bitmaps", err); }

    /* ── Zero reserved inodes (3 … s_first_ino-1) ───────────────── */
    /* The inode table blocks are allocated but not zeroed by ext2fs_allocate_tables,
     * so reserved inodes may contain LUKS-decrypted garbage.  Inode 8 (journal slot)
     * must have i_blocks=0 for ext2fs_add_journal_inode to succeed later. */
    {
        struct ext2_inode zero_inode;
        memset(&zero_inode, 0, sizeof(zero_inode));
        for (ext2_ino_t ino = EXT2_ROOT_INO + 1;
             ino < (ext2_ino_t)fs->super->s_first_ino; ino++) {
            ext2fs_write_inode(fs, ino, &zero_inode);
        }
    }

    /* ── Create root directory (inode #2) ───────────────────────── */
    printf("Creating root directory …\n");
    err = ext2fs_mkdir(fs, EXT2_ROOT_INO, EXT2_ROOT_INO, 0);
    if (err) { ext2fs_close(fs); die("ext2fs_mkdir(root)", err); }

    struct ext2_inode root;
    memset(&root, 0, sizeof(root));
    err = ext2fs_read_inode(fs, EXT2_ROOT_INO, &root);
    if (err) { ext2fs_close(fs); die("ext2fs_read_inode(root)", err); }
    root.i_mode  = LINUX_S_IFDIR | 0755;
    root.i_uid   = 0;
    root.i_gid   = 0;
    root.i_atime = root.i_ctime = root.i_mtime = now;
    err = ext2fs_write_inode(fs, EXT2_ROOT_INO, &root);
    if (err) { ext2fs_close(fs); die("ext2fs_write_inode(root)", err); }

    /* ── Create lost+found ──────────────────────────────────────── */
    printf("Creating lost+found …\n");
    err = ext2fs_mkdir(fs, EXT2_ROOT_INO, 0, "lost+found");
    if (err) { ext2fs_close(fs); die("ext2fs_mkdir(lost+found)", err); }

    ext2_ino_t lf_ino;
    err = ext2fs_lookup(fs, EXT2_ROOT_INO, "lost+found", strlen("lost+found"), NULL, &lf_ino);
    if (err) { ext2fs_close(fs); die("ext2fs_lookup(lost+found)", err); }

    /* Expand lost+found to 16 blocks so there's room for salvaged files */
    for (int i = 0; i < 16; i++) {
        errcode_t e = ext2fs_expand_dir(fs, lf_ino);
        if (e) break; /* not fatal — just fewer preallocated blocks */
    }

    /* Fix lost+found inode timestamps */
    struct ext2_inode lf;
    memset(&lf, 0, sizeof(lf));
    ext2fs_read_inode(fs, lf_ino, &lf);
    lf.i_atime = lf.i_ctime = lf.i_mtime = now;
    ext2fs_write_inode(fs, lf_ino, &lf);

    /* ── Finalise ───────────────────────────────────────────────── */
    printf("Computing summary statistics …\n");
    err = ext2fs_calculate_summary_stats(fs, 0);
    if (err) fprintf(stderr, "  warning: %s\n", error_message(err));

    printf("Flushing …\n");
    err = ext2fs_flush(fs);
    if (err) { ext2fs_close(fs); die("ext2fs_flush", err); }

    ext2fs_close(fs);
    luks_params_free(&p);

    printf("Done. ext4 filesystem created");
    if (label[0]) printf(" (label: %.16s)", label);
    printf(", %llu blocks of %u bytes.\n",
           (unsigned long long)num_blocks, block_size);
    return 0;
}
