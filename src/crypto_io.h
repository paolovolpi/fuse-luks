#ifndef FUSELUKS_CRYPTO_IO_H
#define FUSELUKS_CRYPTO_IO_H

#include <ext2fs/ext2fs.h>
#include "luks.h"

/* Set the LUKS params used by the next ext2fs_open() call.
 * Must be called before ext2_open(). */
void luks_io_set_params(struct luks_params *params);

/* Return the custom decrypting io_manager. */
io_manager luks_io_manager_get(void);

#endif
