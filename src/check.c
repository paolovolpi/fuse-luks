/* fuse-luks-fsck: verify an encrypted ext2/3/4 filesystem
 *
 * Uses the same LUKS io_manager as fuse-luks.  No root required.
 * Exit codes: 0=clean, 1=errors found, 2=fatal (could not open). */

#include "luks.h"
#include "crypto_io.h"

#include <ext2fs/ext2fs.h>
#include <et/com_err.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int errors = 0;

static void report(const char *tag, errcode_t err)
{
    if (err) {
        fprintf(stderr, "  FAIL  %s: %s\n", tag, error_message(err));
        errors++;
    } else {
        printf("  OK    %s\n", tag);
    }
}

/* ── Inode scan ────────────────────────────────────────────────── */

static void check_inode_scan(ext2_filsys fs)
{
    printf("\nInode scan:\n");

    ext2_inode_scan scan;
    errcode_t err = ext2fs_open_inode_scan(fs, 0, &scan);
    if (err) {
        fprintf(stderr, "  FAIL  ext2fs_open_inode_scan: %s\n",
                error_message(err));
        errors++;
        return;
    }

    ext2_ino_t ino;
    struct ext2_inode inode;
    unsigned long scanned = 0, orphans = 0, bad_mode = 0, bad_dirs = 0;

    while ((err = ext2fs_get_next_inode(scan, &ino, &inode)) == 0) {
        if (ino == 0)
            break;

        /* skip inodes not marked allocated in the inode bitmap */
        if (!ext2fs_test_inode_bitmap2(fs->inode_map, ino))
            continue;

        scanned++;

        /* reserved inodes (below s_first_ino, except root) legitimately
         * have mode=0 — skip them to avoid false positives */
        if (ino != EXT2_ROOT_INO && ino < fs->super->s_first_ino)
            continue;

        /* allocated inode must have a nonzero mode */
        if (inode.i_mode == 0) {
            fprintf(stderr, "  WARN  inode #%u: allocated but mode=0\n",
                    (unsigned)ino);
            bad_mode++;
            continue;
        }

        /* orphan: allocated but no hard links */
        if (inode.i_links_count == 0) {
            fprintf(stderr, "  WARN  inode #%u: allocated, i_links_count=0 (orphan)\n",
                    (unsigned)ino);
            orphans++;
        }

        /* directory structural check */
        if (LINUX_S_ISDIR(inode.i_mode)) {
            errcode_t derr = ext2fs_check_directory(fs, ino);
            if (derr) {
                fprintf(stderr, "  FAIL  inode #%u (dir): %s\n",
                        (unsigned)ino, error_message(derr));
                bad_dirs++;
            }
        }
    }

    if (err && err != EXT2_ET_BAD_BLOCK_IN_INODE_TABLE) {
        fprintf(stderr, "  FAIL  inode scan error: %s\n", error_message(err));
        errors++;
    }

    ext2fs_close_inode_scan(scan);

    printf("  scanned %lu allocated inodes\n", scanned);

    if (orphans)  { fprintf(stderr, "  WARN  orphaned inodes: %lu\n", orphans);   errors++; }
    if (bad_mode) { fprintf(stderr, "  FAIL  zero-mode inodes: %lu\n", bad_mode); errors++; }
    if (bad_dirs) { fprintf(stderr, "  FAIL  corrupt directories: %lu\n", bad_dirs); errors++; }
    if (!orphans && !bad_mode && !bad_dirs)
        printf("  OK    inode scan\n");
}

/* ── main ──────────────────────────────────────────────────────── */

int main(int argc, char *argv[])
{
    if (argc < 3) {
        fprintf(stderr, "Usage: fuse-luks-fsck <image> <passphrase>\n");
        return 2;
    }

    initialize_ext2_error_table();

    struct luks_params p;
    printf("Opening LUKS container …\n");
    if (luks_get_params(argv[1], argv[2], &p) < 0) {
        fprintf(stderr, "Failed to open LUKS container\n");
        return 2;
    }
    printf("  cipher: %s-%s, key=%zu bytes, sector=%u bytes, data@+%llu bytes\n",
           p.cipher, p.cipher_mode, p.volume_key_size, p.sector_size,
           (unsigned long long)p.data_offset_bytes);

    luks_io_set_params(&p);

    int flags = EXT2_FLAG_64BITS | EXT2_FLAG_SKIP_MMP;
    ext2_filsys fs = NULL;
    printf("Opening filesystem …\n");
    errcode_t err = ext2fs_open(argv[1], flags, 0, 0, luks_io_manager_get(), &fs);
    if (err) {
        /* First attempt failed — retry with checksum errors suppressed.
         * If this second attempt succeeds, the failure was due to checksum
         * corruption in the superblock or block-group descriptors. */
        errcode_t err2 = ext2fs_open(argv[1],
                                     flags | EXT2_FLAG_IGNORE_CSUM_ERRORS,
                                     0, 0, luks_io_manager_get(), &fs);
        if (err2) {
            fprintf(stderr, "ext2fs_open: %s\n", error_message(err));
            luks_params_free(&p);
            return 2;
        }
        fprintf(stderr, "  FAIL  metadata checksum invalid: %s\n",
                error_message(err));
        errors++;
    } else {
        /* First open succeeded: superblock is structurally sound.
         * Re-enable checksum tolerance on the opened handle so that
         * subsequent inode scans don't fail on reserved/uninitialized
         * inodes (e.g. inode #1, the bad-blocks inode) whose checksums
         * may never have been written by mkfs. */
        fs->flags |= EXT2_FLAG_IGNORE_CSUM_ERRORS;
    }

    /* ── Superblock sanity ─────────────────────────────────────── */
    printf("\nSuperblock:\n");
    printf("  magic       = 0x%04x (%s)\n",
           fs->super->s_magic,
           fs->super->s_magic == EXT2_SUPER_MAGIC ? "OK" : "BAD");
    if (fs->super->s_magic != EXT2_SUPER_MAGIC) errors++;

    printf("  block size  = %u bytes\n", fs->blocksize);
    printf("  inode count = %u\n", fs->super->s_inodes_count);
    printf("  block count = %llu\n",
           (unsigned long long)ext2fs_blocks_count(fs->super));
    printf("  free inodes = %u\n", fs->super->s_free_inodes_count);
    printf("  free blocks = %llu\n",
           (unsigned long long)ext2fs_free_blocks_count(fs->super));

    const char *label = (const char *)fs->super->s_volume_name;
    if (label[0])
        printf("  label       = %.16s\n", label);

    printf("  uuid        = %02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x"
           "-%02x%02x%02x%02x%02x%02x\n",
           fs->super->s_uuid[0],  fs->super->s_uuid[1],
           fs->super->s_uuid[2],  fs->super->s_uuid[3],
           fs->super->s_uuid[4],  fs->super->s_uuid[5],
           fs->super->s_uuid[6],  fs->super->s_uuid[7],
           fs->super->s_uuid[8],  fs->super->s_uuid[9],
           fs->super->s_uuid[10], fs->super->s_uuid[11],
           fs->super->s_uuid[12], fs->super->s_uuid[13],
           fs->super->s_uuid[14], fs->super->s_uuid[15]);

    /* ── Block group descriptors ───────────────────────────────── */
    printf("\nBlock group descriptors:\n");
    report("ext2fs_check_desc", ext2fs_check_desc(fs));

    /* ── Bitmaps ───────────────────────────────────────────────── */
    printf("\nBitmaps:\n");
    report("ext2fs_read_inode_bitmap", ext2fs_read_inode_bitmap(fs));
    report("ext2fs_read_block_bitmap", ext2fs_read_block_bitmap(fs));

    /* ── Root inode ────────────────────────────────────────────── */
    printf("\nRoot inode (#2):\n");
    struct ext2_inode root_inode;
    err = ext2fs_read_inode(fs, EXT2_ROOT_INO, &root_inode);
    report("ext2fs_read_inode(root)", err);
    if (!err) {
        printf("  mode  = 0%o (%s)\n", root_inode.i_mode,
               LINUX_S_ISDIR(root_inode.i_mode) ? "dir" : "NOT A DIR — corrupt!");
        if (!LINUX_S_ISDIR(root_inode.i_mode)) errors++;
        printf("  links = %u\n", root_inode.i_links_count);
    }

    /* ── Journal (if present) ──────────────────────────────────── */
    if (ext2fs_has_feature_journal(fs->super)) {
        printf("\nJournal inode: #%u\n", fs->super->s_journal_inum);
        struct ext2_inode jino;
        err = ext2fs_read_inode(fs, fs->super->s_journal_inum, &jino);
        report("ext2fs_read_inode(journal)", err);
    } else {
        printf("\nJournal: none\n");
    }

    /* ── Inode scan ────────────────────────────────────────────── */
    check_inode_scan(fs);

    /* ── Summary ───────────────────────────────────────────────── */
    ext2fs_close(fs);
    luks_params_free(&p);

    printf("\n%s\n", errors ? "*** ERRORS FOUND ***" : "Filesystem appears clean.");
    return errors ? 1 : 0;
}
