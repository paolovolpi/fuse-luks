#include "ext2.h"
#include "crypto_io.h"

#include <stdio.h>
#include <errno.h>

int ext2_open(const char *device, struct luks_params *params,
              ext2_filsys *fs_out)
{
    errcode_t err;
    int flags = EXT2_FLAG_RW | EXT2_FLAG_64BITS
              | EXT2_FLAG_SKIP_MMP | EXT2_FLAG_IGNORE_CSUM_ERRORS;

    /* Tell the custom io_manager which crypto params to use */
    luks_io_set_params(params);

    err = ext2fs_open(device, flags, 0, 0, luks_io_manager_get(), fs_out);
    if (err) {
        fprintf(stderr, "ext2fs_open failed: %ld\n", (long)err);
        return -EIO;
    }

    err = ext2fs_read_bitmaps(*fs_out);
    if (err) {
        fprintf(stderr, "ext2fs_read_bitmaps failed: %ld\n", (long)err);
        ext2fs_close(*fs_out);
        return -EIO;
    }

    return 0;
}

void ext2_close(ext2_filsys fs)
{
    if (fs) {
        ext2fs_flush(fs);
        ext2fs_close(fs);
    }
}
