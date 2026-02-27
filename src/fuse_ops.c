#include "fuse_ops.h"
#include "util.h"
#include "ext2.h"

#include <fuse3/fuse.h>
#include <ext2fs/ext2fs.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <sys/statvfs.h>

/* Helper: fill struct stat from ext2 inode */
static void inode_to_stat(ext2_filsys fs, ext2_ino_t ino,
                          struct ext2_inode *inode, struct stat *stbuf)
{
    memset(stbuf, 0, sizeof(*stbuf));
    stbuf->st_ino     = ino;
    stbuf->st_mode    = inode->i_mode;
    stbuf->st_nlink   = inode->i_links_count;
    stbuf->st_uid     = inode->i_uid | ((uint32_t)inode->osd2.linux2.l_i_uid_high << 16);
    stbuf->st_gid     = inode->i_gid | ((uint32_t)inode->osd2.linux2.l_i_gid_high << 16);
    stbuf->st_size    = EXT2_I_SIZE(inode);
    stbuf->st_blocks  = inode->i_blocks;
    stbuf->st_blksize = fs->blocksize;
    stbuf->st_atime   = inode->i_atime;
    stbuf->st_mtime   = inode->i_mtime;
    stbuf->st_ctime   = inode->i_ctime;

    if (S_ISBLK(inode->i_mode) || S_ISCHR(inode->i_mode))
        stbuf->st_rdev = inode->i_block[0] ? inode->i_block[0] : inode->i_block[1];
}

/* ── getattr ─────────────────────────────────────────────────── */

static int fl_getattr(const char *path, struct stat *stbuf,
                      struct fuse_file_info *fi)
{
    (void)fi;
    struct fuseluks_ctx *ctx = get_fuseluks_ctx();
    ext2_ino_t ino;
    struct ext2_inode inode;
    errcode_t err;

    err = resolve_path(ctx->fs, path, &ino);
    if (err)
        return ext2_err_to_errno(err);

    err = ext2fs_read_inode(ctx->fs, ino, &inode);
    if (err)
        return -EIO;

    inode_to_stat(ctx->fs, ino, &inode, stbuf);
    return 0;
}

/* ── readdir ─────────────────────────────────────────────────── */

struct readdir_ctx {
    void            *buf;
    fuse_fill_dir_t  filler;
    ext2_filsys      fs;
};

static int readdir_callback(ext2_ino_t dir, int entry,
                            struct ext2_dir_entry *dirent,
                            int offset, int blocksize,
                            char *block_buf, void *priv_data)
{
    (void)dir; (void)entry; (void)offset;
    (void)blocksize; (void)block_buf;

    struct readdir_ctx *rctx = priv_data;
    int name_len = ext2fs_dirent_name_len(dirent);

    if (dirent->inode == 0)
        return 0;

    char name[EXT2_NAME_LEN + 1];
    memcpy(name, dirent->name, name_len);
    name[name_len] = '\0';

    struct stat st;
    memset(&st, 0, sizeof(st));
    st.st_ino = dirent->inode;

    if (rctx->filler(rctx->buf, name, &st, 0, 0))
        return DIRENT_ABORT;

    return 0;
}

static int fl_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
                      off_t offset, struct fuse_file_info *fi,
                      enum fuse_readdir_flags flags)
{
    (void)offset; (void)fi; (void)flags;
    struct fuseluks_ctx *ctx = get_fuseluks_ctx();
    ext2_ino_t ino;
    errcode_t err;

    err = resolve_path(ctx->fs, path, &ino);
    if (err)
        return ext2_err_to_errno(err);

    struct readdir_ctx rctx = {
        .buf    = buf,
        .filler = filler,
        .fs     = ctx->fs,
    };

    err = ext2fs_dir_iterate2(ctx->fs, ino, 0, NULL, readdir_callback, &rctx);
    if (err)
        return -EIO;

    return 0;
}

/* ── open ────────────────────────────────────────────────────── */

static int fl_open(const char *path, struct fuse_file_info *fi)
{
    struct fuseluks_ctx *ctx = get_fuseluks_ctx();
    ext2_ino_t ino;
    errcode_t err;

    err = resolve_path(ctx->fs, path, &ino);
    if (err)
        return ext2_err_to_errno(err);

    fi->fh = (uint64_t)ino;
    return 0;
}

/* ── read ────────────────────────────────────────────────────── */

static int fl_read(const char *path, char *buf, size_t size, off_t offset,
                   struct fuse_file_info *fi)
{
    (void)path;
    struct fuseluks_ctx *ctx = get_fuseluks_ctx();
    ext2_file_t ef = NULL;
    errcode_t err;
    unsigned int got = 0;

    err = ext2fs_file_open(ctx->fs, (ext2_ino_t)fi->fh, 0, &ef);
    if (err)
        return -EIO;

    err = ext2fs_file_llseek(ef, offset, EXT2_SEEK_SET, NULL);
    if (err) {
        ext2fs_file_close(ef);
        return -EIO;
    }

    err = ext2fs_file_read(ef, buf, size, &got);
    ext2fs_file_close(ef);

    if (err)
        return -EIO;

    return (int)got;
}

/* ── write ───────────────────────────────────────────────────── */

static int fl_write(const char *path, const char *buf, size_t size,
                    off_t offset, struct fuse_file_info *fi)
{
    (void)path;
    struct fuseluks_ctx *ctx = get_fuseluks_ctx();
    ext2_file_t ef = NULL;
    errcode_t err;
    unsigned int written = 0;

    err = ext2fs_file_open(ctx->fs, (ext2_ino_t)fi->fh, EXT2_FILE_WRITE, &ef);
    if (err)
        return -EIO;

    err = ext2fs_file_llseek(ef, offset, EXT2_SEEK_SET, NULL);
    if (err) {
        ext2fs_file_close(ef);
        return -EIO;
    }

    err = ext2fs_file_write(ef, buf, size, &written);
    if (err) {
        ext2fs_file_close(ef);
        return -EIO;
    }

    /* ext2fs_file_close flushes internally; check its return value (BUG-4) */
    err = ext2fs_file_close(ef);
    if (err)
        return -EIO;

    /* Update mtime */
    struct ext2_inode inode;
    err = ext2fs_read_inode(ctx->fs, (ext2_ino_t)fi->fh, &inode);
    if (!err) {
        inode.i_mtime = time(NULL);
        ext2fs_write_inode(ctx->fs, (ext2_ino_t)fi->fh, &inode);
    }

    return (int)written;
}

/* ── create ──────────────────────────────────────────────────── */

static int fl_create(const char *path, mode_t mode, struct fuse_file_info *fi)
{
    struct fuseluks_ctx *ctx = get_fuseluks_ctx();
    ext2_ino_t parent_ino, new_ino;
    const char *basename;
    errcode_t err;
    struct ext2_inode inode;
    struct fuse_context *fctx = fuse_get_context();

    err = resolve_parent(ctx->fs, path, &parent_ino, &basename);
    if (err)
        return ext2_err_to_errno(err);

    err = ext2fs_new_inode(ctx->fs, parent_ino, mode, NULL, &new_ino);
    if (err)
        return ext2_err_to_errno(err);

    ext2fs_inode_alloc_stats2(ctx->fs, new_ino, +1, 0);

    uid_t new_uid = ctx->fakeroot ? 0 : fctx->uid;
    gid_t new_gid = ctx->fakeroot ? 0 : fctx->gid;

    memset(&inode, 0, sizeof(inode));
    inode.i_mode = mode;
    inode.i_uid = new_uid & 0xFFFF;
    inode.osd2.linux2.l_i_uid_high = (new_uid >> 16) & 0xFFFF;
    inode.i_gid = new_gid & 0xFFFF;
    inode.osd2.linux2.l_i_gid_high = (new_gid >> 16) & 0xFFFF;
    inode.i_atime = inode.i_ctime = inode.i_mtime = time(NULL);
    inode.i_links_count = 1;

    err = ext2fs_write_new_inode(ctx->fs, new_ino, &inode);
    if (err)
        return -EIO;

    err = ext2fs_link(ctx->fs, parent_ino, basename, new_ino, EXT2_FT_REG_FILE);
    if (err == EXT2_ET_DIR_NO_SPACE) {
        ext2fs_expand_dir(ctx->fs, parent_ino);
        err = ext2fs_link(ctx->fs, parent_ino, basename, new_ino, EXT2_FT_REG_FILE);
    }
    if (err) {
        ext2fs_inode_alloc_stats2(ctx->fs, new_ino, -1, 0);
        return ext2_err_to_errno(err);
    }

    /* Update parent mtime */
    struct ext2_inode parent_inode;
    err = ext2fs_read_inode(ctx->fs, parent_ino, &parent_inode);
    if (!err) {
        parent_inode.i_mtime = time(NULL);
        ext2fs_write_inode(ctx->fs, parent_ino, &parent_inode);
    }

    fi->fh = (uint64_t)new_ino;
    return 0;
}

/* ── unlink ──────────────────────────────────────────────────── */

static int free_blocks_callback(ext2_filsys fs, blk64_t *blocknr,
                                e2_blkcnt_t blockcnt,
                                blk64_t ref_blk, int ref_offset,
                                void *priv_data)
{
    (void)blockcnt; (void)ref_blk; (void)ref_offset; (void)priv_data;

    if (*blocknr == 0)
        return 0;

    ext2fs_block_alloc_stats2(fs, *blocknr, -1);
    return 0;
}

static int fl_unlink(const char *path)
{
    struct fuseluks_ctx *ctx = get_fuseluks_ctx();
    ext2_ino_t ino, parent_ino;
    const char *basename;
    struct ext2_inode inode;
    errcode_t err;

    err = resolve_path(ctx->fs, path, &ino);
    if (err)
        return ext2_err_to_errno(err);

    err = resolve_parent(ctx->fs, path, &parent_ino, &basename);
    if (err)
        return ext2_err_to_errno(err);

    err = ext2fs_read_inode(ctx->fs, ino, &inode);
    if (err)
        return -EIO;

    err = ext2fs_unlink(ctx->fs, parent_ino, basename, ino, 0);
    if (err)
        return ext2_err_to_errno(err);

    inode.i_links_count--;
    if (inode.i_links_count == 0) {
        inode.i_dtime = time(NULL);
        ext2fs_block_iterate3(ctx->fs, ino, BLOCK_FLAG_READ_ONLY, NULL,
                              free_blocks_callback, NULL);
        ext2fs_inode_alloc_stats2(ctx->fs, ino, -1, 0);
    }
    ext2fs_write_inode(ctx->fs, ino, &inode);

    /* Update parent mtime */
    struct ext2_inode parent_inode;
    err = ext2fs_read_inode(ctx->fs, parent_ino, &parent_inode);
    if (!err) {
        parent_inode.i_mtime = time(NULL);
        ext2fs_write_inode(ctx->fs, parent_ino, &parent_inode);
    }

    return 0;
}

/* ── mkdir ───────────────────────────────────────────────────── */

static int fl_mkdir(const char *path, mode_t mode)
{
    struct fuseluks_ctx *ctx = get_fuseluks_ctx();
    ext2_ino_t parent_ino, new_ino;
    const char *basename;
    errcode_t err;
    struct fuse_context *fctx = fuse_get_context();

    err = resolve_parent(ctx->fs, path, &parent_ino, &basename);
    if (err)
        return ext2_err_to_errno(err);

    err = ext2fs_mkdir(ctx->fs, parent_ino, 0, basename);
    if (err == EXT2_ET_DIR_NO_SPACE) {
        ext2fs_expand_dir(ctx->fs, parent_ino);
        err = ext2fs_mkdir(ctx->fs, parent_ino, 0, basename);
    }
    if (err)
        return ext2_err_to_errno(err);

    /* Fix mode and ownership on the new directory */
    err = ext2fs_lookup(ctx->fs, parent_ino, basename, strlen(basename),
                        NULL, &new_ino);
    if (err)
        return -EIO;

    struct ext2_inode inode;
    err = ext2fs_read_inode(ctx->fs, new_ino, &inode);
    if (err)
        return -EIO;

    uid_t new_uid = ctx->fakeroot ? 0 : fctx->uid;
    gid_t new_gid = ctx->fakeroot ? 0 : fctx->gid;

    inode.i_mode = LINUX_S_IFDIR | (mode & 07777);
    inode.i_uid = new_uid & 0xFFFF;
    inode.osd2.linux2.l_i_uid_high = (new_uid >> 16) & 0xFFFF;
    inode.i_gid = new_gid & 0xFFFF;
    inode.osd2.linux2.l_i_gid_high = (new_gid >> 16) & 0xFFFF;

    ext2fs_write_inode(ctx->fs, new_ino, &inode);
    return 0;
}

/* ── rmdir ───────────────────────────────────────────────────── */

struct empty_check {
    int count;
};

static int empty_dir_callback(ext2_ino_t dir, int entry,
                              struct ext2_dir_entry *dirent,
                              int offset, int blocksize,
                              char *block_buf, void *priv_data)
{
    (void)dir; (void)entry; (void)offset;
    (void)blocksize; (void)block_buf;

    struct empty_check *ec = priv_data;
    int name_len = ext2fs_dirent_name_len(dirent);

    if (dirent->inode == 0)
        return 0;

    /* Skip . and .. */
    if (name_len == 1 && dirent->name[0] == '.')
        return 0;
    if (name_len == 2 && dirent->name[0] == '.' && dirent->name[1] == '.')
        return 0;

    ec->count++;
    return DIRENT_ABORT; /* found a non-trivial entry, stop */
}

static int fl_rmdir(const char *path)
{
    struct fuseluks_ctx *ctx = get_fuseluks_ctx();
    ext2_ino_t ino, parent_ino;
    const char *basename;
    struct ext2_inode inode;
    errcode_t err;

    err = resolve_path(ctx->fs, path, &ino);
    if (err)
        return ext2_err_to_errno(err);

    err = ext2fs_read_inode(ctx->fs, ino, &inode);
    if (err)
        return -EIO;

    if (!LINUX_S_ISDIR(inode.i_mode))
        return -ENOTDIR;

    /* Check if empty */
    struct empty_check ec = { .count = 0 };
    ext2fs_dir_iterate2(ctx->fs, ino, 0, NULL, empty_dir_callback, &ec);
    if (ec.count > 0)
        return -ENOTEMPTY;

    err = resolve_parent(ctx->fs, path, &parent_ino, &basename);
    if (err)
        return ext2_err_to_errno(err);

    err = ext2fs_unlink(ctx->fs, parent_ino, basename, ino, 0);
    if (err)
        return ext2_err_to_errno(err);

    /* Decrement parent link count (remove .. backlink) */
    struct ext2_inode parent_inode;
    err = ext2fs_read_inode(ctx->fs, parent_ino, &parent_inode);
    if (!err) {
        if (parent_inode.i_links_count > 0)
            parent_inode.i_links_count--;
        parent_inode.i_mtime = time(NULL);
        ext2fs_write_inode(ctx->fs, parent_ino, &parent_inode);
    }

    /* Free directory inode and blocks */
    ext2fs_block_iterate3(ctx->fs, ino, BLOCK_FLAG_READ_ONLY, NULL,
                          free_blocks_callback, NULL);
    ext2fs_inode_alloc_stats2(ctx->fs, ino, -1, 1);

    inode.i_links_count = 0;
    inode.i_dtime = time(NULL);
    ext2fs_write_inode(ctx->fs, ino, &inode);

    return 0;
}

/* ── rename ──────────────────────────────────────────────────── */

static int fl_rename(const char *from, const char *to, unsigned int flags)
{
    struct fuseluks_ctx *ctx = get_fuseluks_ctx();
    ext2_ino_t src_ino, dst_ino;
    ext2_ino_t src_parent, dst_parent;
    const char *src_name, *dst_name;
    struct ext2_inode src_inode;
    errcode_t err;
    int filetype;

    /* RENAME_EXCHANGE not supported */
    if (flags & (1 << 1)) /* RENAME_EXCHANGE = 2 */
        return -EINVAL;

    err = resolve_path(ctx->fs, from, &src_ino);
    if (err)
        return ext2_err_to_errno(err);

    err = ext2fs_read_inode(ctx->fs, src_ino, &src_inode);
    if (err)
        return -EIO;

    err = resolve_parent(ctx->fs, from, &src_parent, &src_name);
    if (err)
        return ext2_err_to_errno(err);

    err = resolve_parent(ctx->fs, to, &dst_parent, &dst_name);
    if (err)
        return ext2_err_to_errno(err);

    int src_is_dir = LINUX_S_ISDIR(src_inode.i_mode);

    /* Check if destination exists */
    errcode_t dst_err = resolve_path(ctx->fs, to, &dst_ino);
    if (!dst_err) {
        if (flags & 1) /* RENAME_NOREPLACE */
            return -EEXIST;

        struct ext2_inode dst_inode;
        if (ext2fs_read_inode(ctx->fs, dst_ino, &dst_inode))
            return -EIO;

        int dst_is_dir = LINUX_S_ISDIR(dst_inode.i_mode);

        /* POSIX rename() type checks (BUG-1) */
        if (!src_is_dir && dst_is_dir)
            return -EISDIR;
        if (src_is_dir && !dst_is_dir)
            return -ENOTDIR;

        if (dst_is_dir) {
            /* Destination directory must be empty (BUG-1) */
            struct empty_check ec = { .count = 0 };
            ext2fs_dir_iterate2(ctx->fs, dst_ino, 0, NULL, empty_dir_callback, &ec);
            if (ec.count > 0)
                return -ENOTEMPTY;

            /* Remove dst from parent */
            if (ext2fs_unlink(ctx->fs, dst_parent, dst_name, dst_ino, 0))
                return -EIO;

            /* Decrement dst_parent link count — dst's .. pointed here (BUG-2) */
            struct ext2_inode dpp;
            if (!ext2fs_read_inode(ctx->fs, dst_parent, &dpp)) {
                if (dpp.i_links_count > 0) dpp.i_links_count--;
                ext2fs_write_inode(ctx->fs, dst_parent, &dpp);
            }

            /* Free directory blocks and inode (BUG-2) */
            ext2fs_block_iterate3(ctx->fs, dst_ino, BLOCK_FLAG_READ_ONLY,
                                  NULL, free_blocks_callback, NULL);
            ext2fs_inode_alloc_stats2(ctx->fs, dst_ino, -1, 1);
            dst_inode.i_links_count = 0;
            dst_inode.i_dtime = time(NULL);
            ext2fs_write_inode(ctx->fs, dst_ino, &dst_inode);
        } else {
            /* Regular file / symlink / special: decrement link count */
            if (ext2fs_unlink(ctx->fs, dst_parent, dst_name, dst_ino, 0))
                return -EIO;
            dst_inode.i_links_count--;
            if (dst_inode.i_links_count == 0) {
                dst_inode.i_dtime = time(NULL);
                ext2fs_block_iterate3(ctx->fs, dst_ino, BLOCK_FLAG_READ_ONLY,
                                      NULL, free_blocks_callback, NULL);
                ext2fs_inode_alloc_stats2(ctx->fs, dst_ino, -1, 0);
            }
            ext2fs_write_inode(ctx->fs, dst_ino, &dst_inode);
        }
    }

    /* Determine directory-entry filetype for the new name (BUG-3) */
    if (src_is_dir)                               filetype = EXT2_FT_DIR;
    else if (LINUX_S_ISLNK(src_inode.i_mode))    filetype = EXT2_FT_SYMLINK;
    else if (LINUX_S_ISBLK(src_inode.i_mode))    filetype = EXT2_FT_BLKDEV;
    else if (LINUX_S_ISCHR(src_inode.i_mode))    filetype = EXT2_FT_CHRDEV;
    else if (LINUX_S_ISFIFO(src_inode.i_mode))   filetype = EXT2_FT_FIFO;
    else if (LINUX_S_ISSOCK(src_inode.i_mode))   filetype = EXT2_FT_SOCK;
    else                                           filetype = EXT2_FT_REG_FILE;

    /* Link to new location */
    err = ext2fs_link(ctx->fs, dst_parent, dst_name, src_ino, filetype);
    if (err == EXT2_ET_DIR_NO_SPACE) {
        ext2fs_expand_dir(ctx->fs, dst_parent);
        err = ext2fs_link(ctx->fs, dst_parent, dst_name, src_ino, filetype);
    }
    if (err)
        return ext2_err_to_errno(err);

    /* Unlink from old location; roll back new link on failure (BUG-11) */
    err = ext2fs_unlink(ctx->fs, src_parent, src_name, src_ino, 0);
    if (err) {
        ext2fs_unlink(ctx->fs, dst_parent, dst_name, src_ino, 0);
        return ext2_err_to_errno(err);
    }

    /* If moving a directory, update .. entry */
    if (src_is_dir && src_parent != dst_parent) {
        ext2fs_unlink(ctx->fs, src_ino, "..", 0, 0);
        ext2fs_link(ctx->fs, src_ino, "..", dst_parent, EXT2_FT_DIR);

        /* Fix link counts */
        struct ext2_inode pi;
        if (!ext2fs_read_inode(ctx->fs, src_parent, &pi)) {
            if (pi.i_links_count > 0) pi.i_links_count--;
            ext2fs_write_inode(ctx->fs, src_parent, &pi);
        }
        if (!ext2fs_read_inode(ctx->fs, dst_parent, &pi)) {
            pi.i_links_count++;
            ext2fs_write_inode(ctx->fs, dst_parent, &pi);
        }
    }

    /* Update ctime */
    src_inode.i_ctime = time(NULL);
    ext2fs_write_inode(ctx->fs, src_ino, &src_inode);

    return 0;
}

/* ── truncate ────────────────────────────────────────────────── */

static int fl_truncate(const char *path, off_t size,
                       struct fuse_file_info *fi)
{
    struct fuseluks_ctx *ctx = get_fuseluks_ctx();
    ext2_ino_t ino;
    errcode_t err;

    if (fi)
        ino = (ext2_ino_t)fi->fh;
    else {
        err = resolve_path(ctx->fs, path, &ino);
        if (err)
            return ext2_err_to_errno(err);
    }

    ext2_file_t ef;
    err = ext2fs_file_open(ctx->fs, ino, EXT2_FILE_WRITE, &ef);
    if (err)
        return -EIO;

    err = ext2fs_file_set_size2(ef, (ext2_off64_t)size);
    ext2fs_file_close(ef);

    if (err)
        return -EIO;

    struct ext2_inode inode;
    err = ext2fs_read_inode(ctx->fs, ino, &inode);
    if (!err) {
        inode.i_mtime = inode.i_ctime = time(NULL);
        ext2fs_write_inode(ctx->fs, ino, &inode);
    }

    return 0;
}

/* ── chmod ───────────────────────────────────────────────────── */

static int fl_chmod(const char *path, mode_t mode, struct fuse_file_info *fi)
{
    struct fuseluks_ctx *ctx = get_fuseluks_ctx();
    ext2_ino_t ino;
    errcode_t err;

    if (fi)
        ino = (ext2_ino_t)fi->fh;
    else {
        err = resolve_path(ctx->fs, path, &ino);
        if (err)
            return ext2_err_to_errno(err);
    }

    struct ext2_inode inode;
    err = ext2fs_read_inode(ctx->fs, ino, &inode);
    if (err)
        return -EIO;

    inode.i_mode = (inode.i_mode & S_IFMT) | (mode & ~S_IFMT);
    inode.i_ctime = time(NULL);

    err = ext2fs_write_inode(ctx->fs, ino, &inode);
    if (err)
        return -EIO;

    return 0;
}

/* ── chown ───────────────────────────────────────────────────── */

static int fl_chown(const char *path, uid_t uid, gid_t gid,
                    struct fuse_file_info *fi)
{
    struct fuseluks_ctx *ctx = get_fuseluks_ctx();
    ext2_ino_t ino;
    errcode_t err;

    if (fi)
        ino = (ext2_ino_t)fi->fh;
    else {
        err = resolve_path(ctx->fs, path, &ino);
        if (err)
            return ext2_err_to_errno(err);
    }

    struct ext2_inode inode;
    err = ext2fs_read_inode(ctx->fs, ino, &inode);
    if (err)
        return -EIO;

    if (uid != (uid_t)-1) {
        inode.i_uid = uid & 0xFFFF;
        inode.osd2.linux2.l_i_uid_high = (uid >> 16) & 0xFFFF;
    }
    if (gid != (gid_t)-1) {
        inode.i_gid = gid & 0xFFFF;
        inode.osd2.linux2.l_i_gid_high = (gid >> 16) & 0xFFFF;
    }
    inode.i_ctime = time(NULL);

    err = ext2fs_write_inode(ctx->fs, ino, &inode);
    if (err)
        return -EIO;

    return 0;
}

/* ── utimens ─────────────────────────────────────────────────── */

static int fl_utimens(const char *path, const struct timespec tv[2],
                      struct fuse_file_info *fi)
{
    struct fuseluks_ctx *ctx = get_fuseluks_ctx();
    ext2_ino_t ino;
    errcode_t err;

    if (fi)
        ino = (ext2_ino_t)fi->fh;
    else {
        err = resolve_path(ctx->fs, path, &ino);
        if (err)
            return ext2_err_to_errno(err);
    }

    struct ext2_inode inode;
    err = ext2fs_read_inode(ctx->fs, ino, &inode);
    if (err)
        return -EIO;

    if (tv[0].tv_nsec == UTIME_NOW)
        inode.i_atime = time(NULL);
    else if (tv[0].tv_nsec != UTIME_OMIT)
        inode.i_atime = tv[0].tv_sec;

    if (tv[1].tv_nsec == UTIME_NOW)
        inode.i_mtime = time(NULL);
    else if (tv[1].tv_nsec != UTIME_OMIT)
        inode.i_mtime = tv[1].tv_sec;

    inode.i_ctime = time(NULL);

    err = ext2fs_write_inode(ctx->fs, ino, &inode);
    if (err)
        return -EIO;

    return 0;
}

/* ── statfs ──────────────────────────────────────────────────── */

static int fl_statfs(const char *path, struct statvfs *stbuf)
{
    (void)path;
    struct fuseluks_ctx *ctx = get_fuseluks_ctx();
    struct ext2_super_block *sb = ctx->fs->super;

    memset(stbuf, 0, sizeof(*stbuf));
    stbuf->f_bsize   = ctx->fs->blocksize;
    stbuf->f_frsize  = ctx->fs->blocksize;
    stbuf->f_blocks  = ext2fs_blocks_count(sb);
    stbuf->f_bfree   = ext2fs_free_blocks_count(sb);
    stbuf->f_bavail  = stbuf->f_bfree > ext2fs_r_blocks_count(sb)
                       ? stbuf->f_bfree - ext2fs_r_blocks_count(sb) : 0;
    stbuf->f_files   = sb->s_inodes_count;
    stbuf->f_ffree   = sb->s_free_inodes_count;
    stbuf->f_favail  = stbuf->f_ffree;
    stbuf->f_namemax = EXT2_NAME_LEN;

    return 0;
}

/* ── release ─────────────────────────────────────────────────── */

static int fl_release(const char *path, struct fuse_file_info *fi)
{
    (void)path; (void)fi;
    struct fuseluks_ctx *ctx = get_fuseluks_ctx();
    return ext2fs_flush(ctx->fs) ? -EIO : 0;
}

/* ── readlink ────────────────────────────────────────────────── */

static int fl_readlink(const char *path, char *buf, size_t size)
{
    struct fuseluks_ctx *ctx = get_fuseluks_ctx();
    ext2_ino_t ino;
    struct ext2_inode inode;
    errcode_t err;

    err = resolve_path(ctx->fs, path, &ino);
    if (err)
        return ext2_err_to_errno(err);

    err = ext2fs_read_inode(ctx->fs, ino, &inode);
    if (err)
        return -EIO;

    if (!LINUX_S_ISLNK(inode.i_mode))
        return -EINVAL;

    size_t link_len = EXT2_I_SIZE(&inode);

    /* Fast symlinks: target stored in inode block array (<=60 bytes) */
    if (link_len <= sizeof(inode.i_block)) {
        size_t copy = link_len < size ? link_len : size - 1;
        memcpy(buf, (char *)inode.i_block, copy);
        buf[copy] = '\0';
        return 0;
    }

    /* Slow symlink: target in a data block */
    ext2_file_t ef;
    err = ext2fs_file_open(ctx->fs, ino, 0, &ef);
    if (err)
        return -EIO;

    unsigned int got = 0;
    err = ext2fs_file_read(ef, buf, size - 1, &got);
    ext2fs_file_close(ef);
    if (err)
        return -EIO;

    buf[got] = '\0';
    return 0;
}

/* ── symlink ─────────────────────────────────────────────────── */

static int fl_symlink(const char *target, const char *linkpath)
{
    struct fuseluks_ctx *ctx = get_fuseluks_ctx();
    ext2_ino_t parent_ino, new_ino;
    const char *basename;
    struct ext2_inode inode;
    struct fuse_context *fctx = fuse_get_context();
    errcode_t err;

    err = resolve_parent(ctx->fs, linkpath, &parent_ino, &basename);
    if (err)
        return ext2_err_to_errno(err);

    err = ext2fs_symlink(ctx->fs, parent_ino, 0, basename, target);
    if (err == EXT2_ET_DIR_NO_SPACE) {
        ext2fs_expand_dir(ctx->fs, parent_ino);
        err = ext2fs_symlink(ctx->fs, parent_ino, 0, basename, target);
    }
    if (err)
        return ext2_err_to_errno(err);

    /* Fix uid/gid/ctime on the newly created symlink inode */
    uid_t new_uid = ctx->fakeroot ? 0 : fctx->uid;
    gid_t new_gid = ctx->fakeroot ? 0 : fctx->gid;
    err = ext2fs_lookup(ctx->fs, parent_ino, basename, strlen(basename),
                        NULL, &new_ino);
    if (!err) {
        err = ext2fs_read_inode(ctx->fs, new_ino, &inode);
        if (!err) {
            inode.i_uid = new_uid & 0xFFFF;
            inode.osd2.linux2.l_i_uid_high = (new_uid >> 16) & 0xFFFF;
            inode.i_gid = new_gid & 0xFFFF;
            inode.osd2.linux2.l_i_gid_high = (new_gid >> 16) & 0xFFFF;
            inode.i_ctime = time(NULL);
            ext2fs_write_inode(ctx->fs, new_ino, &inode);
        }
    }

    /* Update parent mtime */
    struct ext2_inode parent_inode;
    if (!ext2fs_read_inode(ctx->fs, parent_ino, &parent_inode)) {
        parent_inode.i_mtime = time(NULL);
        ext2fs_write_inode(ctx->fs, parent_ino, &parent_inode);
    }

    return 0;
}

/* ── link (hard link) ────────────────────────────────────────── */

static int fl_link(const char *from, const char *to)
{
    struct fuseluks_ctx *ctx = get_fuseluks_ctx();
    ext2_ino_t ino, dst_parent;
    const char *dst_name;
    struct ext2_inode inode;
    errcode_t err;

    err = resolve_path(ctx->fs, from, &ino);
    if (err)
        return ext2_err_to_errno(err);

    err = ext2fs_read_inode(ctx->fs, ino, &inode);
    if (err)
        return -EIO;

    if (LINUX_S_ISDIR(inode.i_mode))
        return -EPERM;

    err = resolve_parent(ctx->fs, to, &dst_parent, &dst_name);
    if (err)
        return ext2_err_to_errno(err);

    /* Determine filetype for the directory entry */
    int filetype = EXT2_FT_REG_FILE;
    if (LINUX_S_ISLNK(inode.i_mode))      filetype = EXT2_FT_SYMLINK;
    else if (LINUX_S_ISBLK(inode.i_mode)) filetype = EXT2_FT_BLKDEV;
    else if (LINUX_S_ISCHR(inode.i_mode)) filetype = EXT2_FT_CHRDEV;
    else if (LINUX_S_ISFIFO(inode.i_mode)) filetype = EXT2_FT_FIFO;
    else if (LINUX_S_ISSOCK(inode.i_mode)) filetype = EXT2_FT_SOCK;

    err = ext2fs_link(ctx->fs, dst_parent, dst_name, ino, filetype);
    if (err == EXT2_ET_DIR_NO_SPACE) {
        ext2fs_expand_dir(ctx->fs, dst_parent);
        err = ext2fs_link(ctx->fs, dst_parent, dst_name, ino, filetype);
    }
    if (err)
        return ext2_err_to_errno(err);

    inode.i_links_count++;
    inode.i_ctime = time(NULL);
    ext2fs_write_inode(ctx->fs, ino, &inode);

    return 0;
}

/* ── mknod ───────────────────────────────────────────────────── */

static int fl_mknod(const char *path, mode_t mode, dev_t rdev)
{
    struct fuseluks_ctx *ctx = get_fuseluks_ctx();
    ext2_ino_t parent_ino, new_ino;
    const char *basename;
    struct ext2_inode inode;
    struct fuse_context *fctx = fuse_get_context();
    errcode_t err;
    int filetype;

    if (S_ISREG(mode))
        return -EINVAL; /* use create() for regular files */

    err = resolve_parent(ctx->fs, path, &parent_ino, &basename);
    if (err)
        return ext2_err_to_errno(err);

    err = ext2fs_new_inode(ctx->fs, parent_ino, mode, NULL, &new_ino);
    if (err)
        return ext2_err_to_errno(err);

    ext2fs_inode_alloc_stats2(ctx->fs, new_ino, +1, 0);

    uid_t new_uid = ctx->fakeroot ? 0 : fctx->uid;
    gid_t new_gid = ctx->fakeroot ? 0 : fctx->gid;

    memset(&inode, 0, sizeof(inode));
    inode.i_mode = mode;
    inode.i_uid  = new_uid & 0xFFFF;
    inode.osd2.linux2.l_i_uid_high = (new_uid >> 16) & 0xFFFF;
    inode.i_gid  = new_gid & 0xFFFF;
    inode.osd2.linux2.l_i_gid_high = (new_gid >> 16) & 0xFFFF;
    inode.i_atime = inode.i_ctime = inode.i_mtime = time(NULL);
    inode.i_links_count = 1;

    if (S_ISBLK(mode) || S_ISCHR(mode))
        inode.i_block[0] = (uint32_t)rdev;

    if (S_ISBLK(mode))        filetype = EXT2_FT_BLKDEV;
    else if (S_ISCHR(mode))   filetype = EXT2_FT_CHRDEV;
    else if (S_ISFIFO(mode))  filetype = EXT2_FT_FIFO;
    else if (S_ISSOCK(mode))  filetype = EXT2_FT_SOCK;
    else                      filetype = EXT2_FT_UNKNOWN;

    err = ext2fs_write_new_inode(ctx->fs, new_ino, &inode);
    if (err) {
        ext2fs_inode_alloc_stats2(ctx->fs, new_ino, -1, 0);
        return -EIO;
    }

    err = ext2fs_link(ctx->fs, parent_ino, basename, new_ino, filetype);
    if (err == EXT2_ET_DIR_NO_SPACE) {
        ext2fs_expand_dir(ctx->fs, parent_ino);
        err = ext2fs_link(ctx->fs, parent_ino, basename, new_ino, filetype);
    }
    if (err) {
        ext2fs_inode_alloc_stats2(ctx->fs, new_ino, -1, 0);
        return ext2_err_to_errno(err);
    }

    /* Update parent mtime */
    struct ext2_inode parent_inode;
    if (!ext2fs_read_inode(ctx->fs, parent_ino, &parent_inode)) {
        parent_inode.i_mtime = time(NULL);
        ext2fs_write_inode(ctx->fs, parent_ino, &parent_inode);
    }

    return 0;
}

/* ── flush / fsync / fsyncdir ────────────────────────────────── */

static int fl_flush(const char *path, struct fuse_file_info *fi)
{
    (void)path; (void)fi;
    return ext2fs_flush(get_fuseluks_ctx()->fs) ? -EIO : 0;
}

static int fl_fsync(const char *path, int datasync, struct fuse_file_info *fi)
{
    (void)path; (void)datasync; (void)fi;
    return ext2fs_flush(get_fuseluks_ctx()->fs) ? -EIO : 0;
}

static int fl_fsyncdir(const char *path, int datasync, struct fuse_file_info *fi)
{
    (void)path; (void)datasync; (void)fi;
    return ext2fs_flush(get_fuseluks_ctx()->fs) ? -EIO : 0;
}

/* ── init / destroy ──────────────────────────────────────────── */

static void *fl_init(struct fuse_conn_info *conn, struct fuse_config *cfg)
{
    (void)conn;
    cfg->use_ino   = 1;
    cfg->direct_io = 1;
    return fuse_get_context()->private_data;
}

static void fl_destroy(void *private_data)
{
    struct fuseluks_ctx *ctx = private_data;
    if (ctx)
        ext2_close(ctx->fs);
}

/* ── operations table ────────────────────────────────────────── */

static const struct fuse_operations fl_oper = {
    .init       = fl_init,
    .destroy    = fl_destroy,
    .getattr    = fl_getattr,
    .readdir    = fl_readdir,
    .open       = fl_open,
    .read       = fl_read,
    .write      = fl_write,
    .release    = fl_release,
    .create     = fl_create,
    .unlink     = fl_unlink,
    .mkdir      = fl_mkdir,
    .rmdir      = fl_rmdir,
    .rename     = fl_rename,
    .truncate   = fl_truncate,
    .chmod      = fl_chmod,
    .chown      = fl_chown,
    .utimens    = fl_utimens,
    .statfs     = fl_statfs,
    .readlink   = fl_readlink,
    .symlink    = fl_symlink,
    .link       = fl_link,
    .mknod      = fl_mknod,
    .flush      = fl_flush,
    .fsync      = fl_fsync,
    .fsyncdir   = fl_fsyncdir,
};

const struct fuse_operations *fuseluks_get_ops(void)
{
    return &fl_oper;
}
