#ifndef FUSELUKS_LUKS_H
#define FUSELUKS_LUKS_H

#include <stdint.h>
#include <stddef.h>

struct luks_params {
    uint8_t  *volume_key;
    size_t    volume_key_size;
    uint32_t  sector_size;          /* encryption sector size in bytes */
    uint64_t  data_offset_bytes;    /* byte offset to data area in file */
    char      cipher[32];           /* e.g. "aes" */
    char      cipher_mode[64];      /* e.g. "xts-plain64" */
};

/* Extract crypto parameters from a LUKS file using the passphrase.
 * No root privileges required for regular files.
 * Returns 0 on success, -1 on failure. */
int luks_get_params(const char *device, const char *passphrase,
                    struct luks_params *out);

void luks_params_free(struct luks_params *params);

#endif
