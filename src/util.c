#include "util.h"

#include <fuse3/fuse.h>
#include <string.h>
#include <errno.h>

struct fuseluks_ctx *get_fuseluks_ctx(void)
{
    return (struct fuseluks_ctx *)fuse_get_context()->private_data;
}

errcode_t resolve_path(ext2_filsys fs, const char *path, ext2_ino_t *ino_out)
{
    /* Handle root specially */
    if (strcmp(path, "/") == 0) {
        *ino_out = EXT2_ROOT_INO;
        return 0;
    }

    /* ext2fs_namei expects path without leading slash for relative,
       but works fine with absolute paths from root */
    return ext2fs_namei(fs, EXT2_ROOT_INO, EXT2_ROOT_INO, path, ino_out);
}

errcode_t resolve_parent(ext2_filsys fs, const char *path,
                         ext2_ino_t *parent_ino, const char **basename_out)
{
    static __thread char parent_path[PATH_MAX];
    const char *last_slash;

    last_slash = strrchr(path, '/');
    if (!last_slash)
        return EXT2_ET_FILE_NOT_FOUND;

    *basename_out = last_slash + 1;

    if (last_slash == path) {
        /* Parent is root */
        *parent_ino = EXT2_ROOT_INO;
        return 0;
    }

    size_t len = (size_t)(last_slash - path);
    if (len >= PATH_MAX)
        return EXT2_ET_FILE_NOT_FOUND;

    memcpy(parent_path, path, len);
    parent_path[len] = '\0';

    return ext2fs_namei(fs, EXT2_ROOT_INO, EXT2_ROOT_INO, parent_path, parent_ino);
}

int ext2_err_to_errno(errcode_t err)
{
    if (!err)
        return 0;
    if (err == EXT2_ET_FILE_NOT_FOUND)
        return -ENOENT;
    if (err == EXT2_ET_DIR_NO_SPACE)
        return -ENOSPC;
    if (err == EXT2_ET_NO_DIRECTORY)
        return -ENOTDIR;
    if (err == EXT2_ET_FILE_EXISTS)
        return -EEXIST;
    if (err == EXT2_ET_TOOSMALL)
        return -ENOSPC;
    if (err == EXT2_ET_BLOCK_ALLOC_FAIL)
        return -ENOSPC;
    if (err == EXT2_ET_INODE_ALLOC_FAIL)
        return -ENOSPC;
    if (err == EXT2_ET_EA_NO_SPACE)
        return -ENOSPC;
    if (err == EXT2_ET_FILE_TOO_BIG)
        return -EFBIG;
    if (err == EXT2_ET_DIR_EXISTS)
        return -EEXIST;
    if (err == EXT2_ET_NO_MEMORY)
        return -ENOMEM;
    return -EIO;
}
