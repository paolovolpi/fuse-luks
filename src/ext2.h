#ifndef FUSELUKS_EXT2_H
#define FUSELUKS_EXT2_H

#include <ext2fs/ext2fs.h>
#include "luks.h"

/* Open an ext2/3/4 filesystem using the custom decrypting io_manager.
 * Returns 0 on success, negative errno on failure. */
int ext2_open(const char *device, struct luks_params *params,
              ext2_filsys *fs_out);

/* Flush and close the filesystem. */
void ext2_close(ext2_filsys fs);

#endif
