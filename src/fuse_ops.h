#ifndef FUSELUKS_FUSE_OPS_H
#define FUSELUKS_FUSE_OPS_H

#include <fuse3/fuse.h>

/* Get the FUSE operations table */
const struct fuse_operations *fuseluks_get_ops(void);

#endif
