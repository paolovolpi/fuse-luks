/* fuse-luks-tune: modify ext2/3/4 filesystem parameters inside a LUKS container
 *
 * Uses the same LUKS io_manager as fuse-luks.  No root required.
 *
 * Usage: fuse-luks-tune <image> <passphrase> [options...]
 *
 *   -L label          Set volume label (up to 16 chars)
 *   -U random|time|<uuid>
 *                     Set filesystem UUID
 *   -r count          Set reserved block count (absolute)
 *   -m percent        Set reserved blocks as percentage of total
 *   -c max_mounts     Set max mount count before fsck (-1 = disable)
 *   -i interval       Set check interval in days (0 = disable)
 *   -e continue|remount-ro|panic
 *                     Set error behaviour
 *   -j                Add journal (ext2 → ext3/4)
 *   -J remove         Remove journal
 *   -O features       Enable/disable feature flags (comma-separated;
 *                     prefix ^ to clear, e.g. "extents,^metadata_csum")
 */

#include "luks.h"
#include "crypto_io.h"

#include <ext2fs/ext2fs.h>
#include <et/com_err.h>
#include <uuid/uuid.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <getopt.h>
#include <limits.h>
#include <time.h>
#include <errno.h>

/* ── Helpers ────────────────────────────────────────────────────── */

static void die(const char *msg, errcode_t err)
{
    if (err)
        fprintf(stderr, "fuse-luks-tune: %s: %s\n", msg, error_message(err));
    else
        fprintf(stderr, "fuse-luks-tune: %s\n", msg);
    exit(2);
}

/* ── Feature name lookup table ──────────────────────────────────── */

typedef void (*feat_fn)(struct ext2_super_block *);
typedef int  (*feat_has_fn)(struct ext2_super_block *);

struct feat_entry {
    const char  *name;
    feat_fn      set;
    feat_fn      clear;
    feat_has_fn  has;
};

/* Wrappers to match the function-pointer signatures */
#define FEAT(n, sn) \
    { n, (feat_fn)ext2fs_set_feature_##sn, \
         (feat_fn)ext2fs_clear_feature_##sn, \
         (feat_has_fn)ext2fs_has_feature_##sn }

static const struct feat_entry feat_table[] = {
    FEAT("extents",       extents),
    FEAT("dir_index",     dir_index),
    FEAT("large_file",    large_file),
    FEAT("metadata_csum", metadata_csum),
    FEAT("64bit",         64bit),
    FEAT("has_journal",   journal),
    FEAT("sparse_super",  sparse_super),
    FEAT("filetype",      filetype),
    FEAT("flex_bg",       flex_bg),
    FEAT("ea_inode",      ea_inode),
    FEAT("huge_file",     huge_file),
    FEAT("dir_nlink",     dir_nlink),
    FEAT("extra_isize",   extra_isize),
    { NULL, NULL, NULL, NULL }
};

static int apply_feature(struct ext2_super_block *sb, const char *token)
{
    int clear = 0;
    if (token[0] == '^') { clear = 1; token++; }

    for (int i = 0; feat_table[i].name; i++) {
        if (strcmp(feat_table[i].name, token) == 0) {
            if (clear)
                feat_table[i].clear(sb);
            else
                feat_table[i].set(sb);
            printf("  %s feature '%s'\n",
                   clear ? "cleared" : "set", feat_table[i].name);
            return 0;
        }
    }
    fprintf(stderr, "  unknown feature: '%s'\n", token);
    return -1;
}

static int apply_features(struct ext2_super_block *sb, const char *spec)
{
    char *buf = strdup(spec);
    char *tok = strtok(buf, ",");
    int rc = 0;
    while (tok) {
        if (apply_feature(sb, tok) < 0) rc = -1;
        tok = strtok(NULL, ",");
    }
    free(buf);
    return rc;
}

/* ── Status dump ────────────────────────────────────────────────── */

static void dump_status(ext2_filsys fs)
{
    struct ext2_super_block *sb = fs->super;
    uint64_t total = ext2fs_blocks_count(sb);

    char uuid_str[37];
    uuid_unparse(sb->s_uuid, uuid_str);

    const char *errbeh = (sb->s_errors == EXT2_ERRORS_RO)   ? "remount-ro" :
                         (sb->s_errors == EXT2_ERRORS_PANIC) ? "panic"      :
                                                                "continue";

    printf("Filesystem settings:\n");
    printf("  Label              : %.16s\n",
           sb->s_volume_name[0] ? (char *)sb->s_volume_name : "(none)");
    printf("  UUID               : %s\n", uuid_str);
    printf("  Block size         : %u bytes\n", fs->blocksize);
    printf("  Block count        : %llu\n",
           (unsigned long long)total);
    printf("  Free blocks        : %llu\n",
           (unsigned long long)ext2fs_free_blocks_count(sb));
    printf("  Inode count        : %u\n",  sb->s_inodes_count);
    printf("  Free inodes        : %u\n",  sb->s_free_inodes_count);
    printf("  Reserved blocks    : %llu (%llu%%)\n",
           (unsigned long long)sb->s_r_blocks_count,
           total ? (unsigned long long)sb->s_r_blocks_count * 100ULL / total : 0ULL);
    if ((int16_t)sb->s_max_mnt_count < 0)
        printf("  Max mount count    : disabled\n");
    else
        printf("  Max mount count    : %d\n", (int16_t)sb->s_max_mnt_count);
    printf("  Mount count        : %u\n",  sb->s_mnt_count);
    if (sb->s_checkinterval == 0)
        printf("  Check interval     : disabled\n");
    else
        printf("  Check interval     : %ld day(s)\n",
               (long)(sb->s_checkinterval / 86400));
    printf("  Error behaviour    : %s\n",  errbeh);

    if (ext2fs_has_feature_journal(sb)) {
        struct ext2_inode jino;
        uint64_t jblocks = 0;
        if (ext2fs_read_inode(fs, sb->s_journal_inum, &jino) == 0) {
            uint64_t jbytes = ((uint64_t)jino.i_size_high << 32) | jino.i_size;
            jblocks = jbytes / fs->blocksize;
        }
        printf("  Journal            : enabled (inode #%u, %llu blocks)\n",
               sb->s_journal_inum, (unsigned long long)jblocks);
    } else {
        printf("  Journal            : disabled\n");
    }

    printf("  Features           :");
    int any = 0;
    for (int i = 0; feat_table[i].name; i++) {
        if (feat_table[i].has(sb)) {
            printf(" %s", feat_table[i].name);
            any = 1;
        }
    }
    if (!any) printf(" (none)");
    printf("\n");

    time_t t_mkfs = (time_t)sb->s_mkfs_time;
    time_t t_last = (time_t)sb->s_wtime;
    if (t_mkfs)
        printf("  Created            : %s", ctime(&t_mkfs));
    else
        printf("  Created            : unknown\n");
    if (t_last)
        printf("  Last write         : %s", ctime(&t_last));
    else
        printf("  Last write         : unknown\n");
}

/* ── Journal removal ────────────────────────────────────────────── */

static void remove_journal(ext2_filsys fs)
{
    ext2_ino_t jino = fs->super->s_journal_inum;
    if (jino == 0) {
        fprintf(stderr, "  no journal to remove (s_journal_inum=0)\n");
        return;
    }

    printf("  removing journal inode #%u …\n", (unsigned)jino);

    struct ext2_inode jinode;
    errcode_t err = ext2fs_read_inode(fs, jino, &jinode);
    if (err) die("ext2fs_read_inode(journal)", err);

    /* Free all data blocks owned by the journal inode */
    err = ext2fs_punch(fs, jino, &jinode, NULL, 0, ~0ULL);
    if (err) fprintf(stderr, "  warning: ext2fs_punch: %s\n", error_message(err));

    /* Zero the inode itself */
    memset(&jinode, 0, sizeof(jinode));
    err = ext2fs_write_inode(fs, jino, &jinode);
    if (err) die("ext2fs_write_inode(journal)", err);

    /* Mark inode as free in the bitmap */
    ext2fs_inode_alloc_stats2(fs, jino, -1, 0);

    /* Clear superblock journal fields */
    ext2fs_clear_feature_journal(fs->super);
    fs->super->s_journal_inum = 0;
    memset(fs->super->s_journal_uuid, 0, sizeof(fs->super->s_journal_uuid));
    memset(fs->super->s_jnl_blocks, 0, sizeof(fs->super->s_jnl_blocks));

    printf("  journal removed\n");
}

/* ── main ───────────────────────────────────────────────────────── */

int main(int argc, char *argv[])
{
    if (argc < 4) {
        fprintf(stderr,
            "Usage: fuse-luks-tune <image> <passphrase> [options...]\n"
            "  -d                Dump current filesystem settings (read-only)\n"
            "  -L label          Volume label (≤16 chars)\n"
            "  -U random|time|UUID  UUID\n"
            "  -r count          Reserved block count (absolute)\n"
            "  -m percent        Reserved blocks as %% of total\n"
            "  -c max_mounts     Max mounts before fsck (-1 = disable)\n"
            "  -i days           Check interval in days (0 = disable)\n"
            "  -e continue|remount-ro|panic  Error behaviour\n"
            "  -j                Add journal\n"
            "  -J remove         Remove journal\n"
            "  -O feat,^feat     Enable/disable features\n");
        return 2;
    }

    const char *device     = argv[1];
    const char *passphrase = argv[2];

    /* Collect options (we parse manually after opening the fs) */
    int do_dump           = 0;
    int do_journal_add    = 0;
    int do_journal_remove = 0;
    const char *opt_label  = NULL;
    const char *opt_uuid   = NULL;
    long        opt_r      = -2; /* sentinel = unset */
    int         opt_m      = -1;
    long        opt_c      = LONG_MIN;
    long        opt_i_days = LONG_MIN;
    const char *opt_e      = NULL;
    const char *opt_O      = NULL;
    int         any_change = 0;

    optind = 3;
    int opt;
    while ((opt = getopt(argc, argv, "dL:U:r:m:c:i:e:jJ:O:")) != -1) {
        switch (opt) {
        case 'd': do_dump = 1; break;
        case 'L': opt_label  = optarg; any_change = 1; break;
        case 'U': opt_uuid   = optarg; any_change = 1; break;
        case 'r': opt_r      = atol(optarg); any_change = 1; break;
        case 'm': opt_m      = atoi(optarg); any_change = 1; break;
        case 'c': opt_c      = atol(optarg); any_change = 1; break;
        case 'i': opt_i_days = atol(optarg); any_change = 1; break;
        case 'e': opt_e      = optarg; any_change = 1; break;
        case 'j': do_journal_add = 1;    any_change = 1; break;
        case 'J':
            if (strcmp(optarg, "remove") == 0) { do_journal_remove = 1; any_change = 1; }
            else die("unknown -J argument (use: remove)", 0);
            break;
        case 'O': opt_O = optarg; any_change = 1; break;
        default:
            return 2;
        }
    }

    if (!any_change && !do_dump) {
        fprintf(stderr, "fuse-luks-tune: no options specified\n");
        return 2;
    }

    if (do_journal_add && do_journal_remove)
        die("cannot add and remove journal at the same time", 0);

    initialize_ext2_error_table();

    /* ── Open LUKS ──────────────────────────────────────────────── */
    struct luks_params p;
    printf("Opening LUKS container …\n");
    if (luks_get_params(device, passphrase, &p) < 0)
        die("failed to open LUKS container", 0);

    luks_io_set_params(&p);

    /* ── Open filesystem (read-only for dump, read-write otherwise) ─ */
    printf("Opening filesystem …\n");
    int flags = (do_dump ? 0 : EXT2_FLAG_RW) | EXT2_FLAG_64BITS
              | EXT2_FLAG_SKIP_MMP | EXT2_FLAG_IGNORE_CSUM_ERRORS;
    ext2_filsys fs = NULL;
    errcode_t err = ext2fs_open(device, flags, 0, 0, luks_io_manager_get(), &fs);
    if (err) { luks_params_free(&p); die("ext2fs_open", err); }

    printf("  block size=%u  inodes=%u  blocks=%llu\n",
           fs->blocksize, fs->super->s_inodes_count,
           (unsigned long long)ext2fs_blocks_count(fs->super));

    /* Read bitmaps (needed for journal removal / bitmap updates) */
    err = ext2fs_read_bitmaps(fs);
    if (err) fprintf(stderr, "  warning: read_bitmaps: %s\n", error_message(err));

    /* ── Dump mode: print and exit without writing ───────────────── */
    if (do_dump) {
        dump_status(fs);
        ext2fs_close(fs);
        luks_params_free(&p);
        return 0;
    }

    /* ── Apply changes ──────────────────────────────────────────── */

    if (opt_label) {
        char lbuf[17] = {0};
        strncpy(lbuf, opt_label, 16);
        memcpy(fs->super->s_volume_name, lbuf, 16);
        printf("  label set to '%.16s'\n", lbuf);
    }

    if (opt_uuid) {
        if (strcmp(opt_uuid, "random") == 0) {
            uuid_generate_random(fs->super->s_uuid);
            printf("  UUID set to random\n");
        } else if (strcmp(opt_uuid, "time") == 0) {
            uuid_generate_time(fs->super->s_uuid);
            printf("  UUID set to time-based\n");
        } else {
            uuid_t u;
            if (uuid_parse(opt_uuid, u) < 0) {
                ext2fs_close(fs);
                luks_params_free(&p);
                die("invalid UUID format (expected xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx)", 0);
            }
            memcpy(fs->super->s_uuid, u, 16);
            printf("  UUID set to %s\n", opt_uuid);
        }
        /* BUG-8: Re-seed the CRC32c checksum engine from the new UUID.
         * With csum_seed feature: the seed is stored in s_checksum_seed,
         * independent of the UUID.  ext2fs_init_csum_seed() reads s_checksum_seed
         * unchanged → all existing checksums remain valid, no rewrite needed.
         * Without csum_seed feature: the seed is UUID-derived; changing UUID
         * invalidates all checksums.  Full rewrite would be needed (complex;
         * use tune -O csum_seed to enable the feature first instead). */
        if (ext2fs_has_feature_metadata_csum(fs->super))
            ext2fs_init_csum_seed(fs);
    }

    if (opt_r >= 0) {
        fs->super->s_r_blocks_count = (uint32_t)opt_r;
        printf("  reserved blocks set to %ld\n", opt_r);
    }

    if (opt_m >= 0) {
        uint64_t total = ext2fs_blocks_count(fs->super);
        uint64_t reserved = total * (uint64_t)opt_m / 100;
        fs->super->s_r_blocks_count = (uint32_t)reserved;
        printf("  reserved blocks set to %llu (%d%% of %llu)\n",
               (unsigned long long)reserved, opt_m, (unsigned long long)total);
    }

    if (opt_c != LONG_MIN) {
        fs->super->s_max_mnt_count = (int16_t)opt_c;
        if (opt_c < 0)
            printf("  mount-count-based check disabled\n");
        else
            printf("  max mount count set to %ld\n", opt_c);
    }

    if (opt_i_days != LONG_MIN) {
        fs->super->s_checkinterval = (uint32_t)(opt_i_days * 86400L);
        if (opt_i_days == 0)
            printf("  time-based check disabled\n");
        else
            printf("  check interval set to %ld day(s)\n", opt_i_days);
    }

    if (opt_e) {
        if (strcmp(opt_e, "continue") == 0) {
            fs->super->s_errors = EXT2_ERRORS_CONTINUE;
            printf("  error behaviour: continue\n");
        } else if (strcmp(opt_e, "remount-ro") == 0) {
            fs->super->s_errors = EXT2_ERRORS_RO;
            printf("  error behaviour: remount-ro\n");
        } else if (strcmp(opt_e, "panic") == 0) {
            fs->super->s_errors = EXT2_ERRORS_PANIC;
            printf("  error behaviour: panic\n");
        } else {
            ext2fs_close(fs);
            luks_params_free(&p);
            die("unknown error behaviour (use: continue, remount-ro, panic)", 0);
        }
    }

    if (opt_O) {
        if (apply_features(fs->super, opt_O) < 0) {
            ext2fs_close(fs);
            luks_params_free(&p);
            die("feature parse error", 0);
        }
    }

    /* Journal operations (order matters: add before feature changes,
     * remove does feature change internally) */
    if (do_journal_add) {
        if (ext2fs_has_feature_journal(fs->super)) {
            printf("  journal already present (inode #%u), skipping\n",
                   fs->super->s_journal_inum);
        } else {
            printf("  adding journal …\n");
            /* default size: 128 MiB or 4096 blocks, whichever is smaller */
            blk_t jblocks = (blk_t)ext2fs_default_journal_size(
                                ext2fs_blocks_count(fs->super));
            if (jblocks < 1024) jblocks = 1024;
            err = ext2fs_add_journal_inode(fs, jblocks,
                                           EXT2_MKJOURNAL_NO_MNT_CHECK);
            if (err) { ext2fs_close(fs); luks_params_free(&p); die("ext2fs_add_journal_inode", err); }
            ext2fs_set_feature_journal(fs->super);
            printf("  journal added (%u blocks, inode #%u)\n",
                   jblocks, fs->super->s_journal_inum);
        }
    }

    if (do_journal_remove) {
        if (!ext2fs_has_feature_journal(fs->super)) {
            printf("  no journal present, nothing to remove\n");
        } else {
            remove_journal(fs);
        }
    }

    /* ── Write back ─────────────────────────────────────────────── */
    ext2fs_mark_super_dirty(fs);

    /* Rewrite bitmaps if they were changed (journal add/remove) */
    if (do_journal_add || do_journal_remove) {
        err = ext2fs_write_bitmaps(fs);
        if (err) fprintf(stderr, "  warning: write_bitmaps: %s\n", error_message(err));
    }

    err = ext2fs_flush(fs);
    if (err) { ext2fs_close(fs); luks_params_free(&p); die("ext2fs_flush", err); }

    ext2fs_close(fs);
    luks_params_free(&p);

    printf("Done.\n");
    return 0;
}
