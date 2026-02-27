#include "util.h"
#include "luks.h"
#include "ext2.h"
#include "fuse_ops.h"

#include <fuse3/fuse.h>
#include <fuse3/fuse_opt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/prctl.h>
#include <sys/mman.h>

struct fuseluks_opts {
    char *device;
    char *passphrase;
    int   show_help;
    int   fakeroot;
};

enum {
    KEY_HELP,
};

#define FL_OPT(t, p) { t, offsetof(struct fuseluks_opts, p), 1 }

static struct fuse_opt fuseluks_fuse_opts[] = {
    FL_OPT("-p %s",         passphrase),
    FL_OPT("--pass=%s",     passphrase),
    FL_OPT("fakeroot",      fakeroot),
    FUSE_OPT_KEY("-h",      KEY_HELP),
    FUSE_OPT_KEY("--help",  KEY_HELP),
    FUSE_OPT_END
};

static void usage(const char *progname)
{
    fprintf(stderr,
        "Usage: %s <device> <mountpoint> -p <passphrase> [options]\n"
        "\n"
        "Mount a LUKS-encrypted ext2/3/4 device via FUSE (no root required).\n"
        "\n"
        "Options:\n"
        "    -p <passphrase>    LUKS passphrase\n"
        "    --pass=<passphrase>\n"
        "    -f                 Run in foreground\n"
        "    -d                 Enable debug output (implies -f)\n"
        "    -o allow_other     Allow other users to access mount\n"
        "    -o fakeroot        New inodes get uid=0/gid=0 (implies allow_other)\n"
        "    -h, --help         Show this help\n"
        "\n", progname);
}

static int fuseluks_opt_proc(void *data, const char *arg, int key,
                             struct fuse_args *outargs)
{
    struct fuseluks_opts *opts = data;

    switch (key) {
    case KEY_HELP:
        usage(outargs->argv[0]);
        opts->show_help = 1;
        return -1;

    case FUSE_OPT_KEY_NONOPT:
        if (!opts->device) {
            opts->device = strdup(arg);
            return 0; /* consume device path, don't pass to FUSE */
        }
        return 1; /* pass mountpoint through to FUSE */

    default:
        return 1;
    }
}

int main(int argc, char *argv[])
{
    struct fuse_args args = FUSE_ARGS_INIT(argc, argv);
    struct fuseluks_opts opts;
    struct fuseluks_ctx  ctx;
    struct luks_params   params;
    int ret;

    memset(&opts,   0, sizeof(opts));
    memset(&ctx,    0, sizeof(ctx));
    memset(&params, 0, sizeof(params));
    pthread_mutex_init(&ctx.fs_lock, NULL);

    if (fuse_opt_parse(&args, &opts, fuseluks_fuse_opts,
                       fuseluks_opt_proc) == -1)
        return 1;

    if (opts.show_help)
        return 0;

    if (opts.fakeroot) {
        ctx.fakeroot = 1;
        fuse_opt_add_arg(&args, "-o");
        fuse_opt_add_arg(&args, "allow_other");
    }

    if (!opts.device) {
        fprintf(stderr, "Error: no device specified\n");
        usage(argv[0]);
        ret = 1;
        goto out_args;
    }

    if (!opts.passphrase) {
        fprintf(stderr, "Error: no passphrase specified (use -p)\n");
        ret = 1;
        goto out_args;
    }

    /* Prevent core dumps from leaking the passphrase */
    prctl(PR_SET_DUMPABLE, 0);

    /* Lock passphrase in memory */
    mlock(opts.passphrase, strlen(opts.passphrase));

    /* Force single-threaded mode (libext2fs is not thread-safe) */
    fuse_opt_add_arg(&args, "-s");

    /* Disable kernel attr/entry caches so stat() always reflects the current
     * on-disk state.  Without this, hard-link nlink updates are invisible to
     * the caller until the 1-second default timeout expires. */
    fuse_opt_add_arg(&args, "-o");
    fuse_opt_add_arg(&args, "attr_timeout=0,entry_timeout=0");

    /* Extract LUKS crypto parameters — no root needed for regular files */
    fprintf(stderr, "Reading LUKS header from %s...\n", opts.device);
    ret = luks_get_params(opts.device, opts.passphrase, &params);

    /* Zero passphrase from argv and local copy immediately after use */
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-p") == 0 && i + 1 < argc) {
            explicit_bzero(argv[i + 1], strlen(argv[i + 1]));
            break;
        }
    }
    if (opts.passphrase) {
        explicit_bzero(opts.passphrase, strlen(opts.passphrase));
        free(opts.passphrase);
        opts.passphrase = NULL;
    }

    if (ret < 0) {
        fprintf(stderr, "Failed to read LUKS parameters\n");
        ret = 1;
        goto out_args;
    }

    /* Open the filesystem via the decrypting io_manager */
    fprintf(stderr, "Opening filesystem...\n");
    ret = ext2_open(opts.device, &params, &ctx.fs);
    luks_params_free(&params);

    if (ret < 0) {
        fprintf(stderr, "Failed to open ext2/3/4 filesystem\n");
        ret = 1;
        goto out_args;
    }

    fprintf(stderr, "Filesystem ready — starting FUSE...\n");

    ret = fuse_main(args.argc, args.argv, fuseluks_get_ops(), &ctx);

    /* fl_destroy() handles ext2_close() */

out_args:
    fuse_opt_free_args(&args);
    if (opts.device)
        free(opts.device);
    pthread_mutex_destroy(&ctx.fs_lock);
    return ret;
}
