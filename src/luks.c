#include "luks.h"

#include <libcryptsetup.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>

int luks_get_params(const char *device, const char *passphrase,
                    struct luks_params *out)
{
    struct crypt_device *cd = NULL;
    int r;

    memset(out, 0, sizeof(*out));

    r = crypt_init(&cd, device);
    if (r < 0) {
        fprintf(stderr, "crypt_init: %s\n", strerror(-r));
        return -1;
    }

    r = crypt_load(cd, CRYPT_LUKS, NULL);
    if (r < 0) {
        fprintf(stderr, "crypt_load: %s\n", strerror(-r));
        crypt_free(cd);
        return -1;
    }

    /* Determine volume key size */
    size_t key_size = crypt_get_volume_key_size(cd);
    if (key_size == 0) {
        fprintf(stderr, "Could not determine volume key size\n");
        crypt_free(cd);
        return -1;
    }

    out->volume_key = malloc(key_size);
    if (!out->volume_key) {
        crypt_free(cd);
        return -1;
    }

    /* Extract volume key from a key slot using the passphrase.
     * This reads the LUKS file and performs crypto locally — no root needed. */
    r = crypt_volume_key_get(cd, CRYPT_ANY_SLOT,
                             (char *)out->volume_key, &key_size,
                             passphrase, strlen(passphrase));
    if (r < 0) {
        fprintf(stderr, "crypt_volume_key_get: %s\n", strerror(-r));
        free(out->volume_key);
        crypt_free(cd);
        return -1;
    }
    out->volume_key_size = key_size;

    /* Get cipher parameters */
    const char *cipher      = crypt_get_cipher(cd);
    const char *cipher_mode = crypt_get_cipher_mode(cd);
    if (!cipher || !cipher_mode) {
        fprintf(stderr, "Could not read cipher parameters\n");
        free(out->volume_key);
        crypt_free(cd);
        return -1;
    }
    strncpy(out->cipher,      cipher,      sizeof(out->cipher)      - 1);
    strncpy(out->cipher_mode, cipher_mode, sizeof(out->cipher_mode) - 1);

    /* data_offset is in 512-byte units per the libcryptsetup API */
    out->data_offset_bytes = crypt_get_data_offset(cd) * 512ULL;

    /* sector_size: encryption granularity */
    out->sector_size = crypt_get_sector_size(cd);
    if (out->sector_size == 0)
        out->sector_size = 512;

    fprintf(stderr, "LUKS params: cipher=%s-%s key=%zu bytes "
            "sector=%u data_offset=%llu bytes\n",
            out->cipher, out->cipher_mode,
            out->volume_key_size, out->sector_size,
            (unsigned long long)out->data_offset_bytes);

    crypt_free(cd);
    return 0;
}

void luks_params_free(struct luks_params *params)
{
    if (params && params->volume_key) {
        explicit_bzero(params->volume_key, params->volume_key_size);
        free(params->volume_key);
        params->volume_key = NULL;
    }
}
