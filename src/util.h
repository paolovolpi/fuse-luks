#ifndef FUSELUKS_UTIL_H
#define FUSELUKS_UTIL_H

#include <ext2fs/ext2fs.h>
#include <pthread.h>
#include <limits.h>

struct fuseluks_ctx {
    ext2_filsys     fs;
    pthread_mutex_t fs_lock;
    int             fakeroot;   /* new inodes get uid=0/gid=0 */
};

/* Resolve a FUSE path to an ext2 inode number */
errcode_t resolve_path(ext2_filsys fs, const char *path, ext2_ino_t *ino_out);

/* Resolve parent directory inode and extract basename */
errcode_t resolve_parent(ext2_filsys fs, const char *path,
                         ext2_ino_t *parent_ino, const char **basename_out);

/* Map ext2fs errcode_t to negative errno */
int ext2_err_to_errno(errcode_t err);

/* Get the fuseluks context from the current FUSE context */
struct fuseluks_ctx *get_fuseluks_ctx(void);

#endif
