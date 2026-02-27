# fuse-luks

Mount LUKS-encrypted ext2/3/4 disk images without root privileges.

`fuse-luks` is a FUSE filesystem daemon that performs AES-XTS sector decryption in userspace, giving unprivileged users full read/write access to a LUKS-encrypted image file. Four companion tools handle the complete lifecycle: create, mount, check, and tune — all without `sudo`.

## Requirements

- Linux kernel with FUSE support (`/dev/fuse`)
- libfuse3 ≥ 3.0
- libe2fs / e2fsprogs (libext2fs)
- libcryptsetup ≥ 2.0
- OpenSSL (libcrypto) ≥ 1.1

On Debian/Ubuntu:
```
sudo apt install libfuse3-dev e2fslibs-dev libcryptsetup-dev libssl-dev
```

On Fedora/RHEL:
```
sudo dnf install fuse3-devel e2fsprogs-devel cryptsetup-devel openssl-devel
```

## Build

```bash
make
```

This produces four binaries in the current directory: `fuse-luks`, `fuse-luks-mkfs`, `fuse-luks-fsck`, and `fuse-luks-tune`.

## Quick start

**One-time setup** — create and format a 1 GB encrypted image:

```bash
# Create the raw image
dd if=/dev/zero of=mydata.img bs=1M count=1024

# Initialise the LUKS container (requires root or your user in the disk group)
cryptsetup luksFormat mydata.img

# Create an ext4 filesystem inside it (no root needed)
./fuse-luks-mkfs mydata.img 'your-passphrase'
```

**Mount:**

```bash
mkdir -p /mnt/mydata
./fuse-luks mydata.img /mnt/mydata -p 'your-passphrase'
```

**Use it like any filesystem**, then unmount:

```bash
fusermount3 -u /mnt/mydata
```

---

## Tools

### fuse-luks — mount

Mounts the encrypted image as a FUSE filesystem. The daemon daemonises by default; use `-f` to keep it in the foreground.

```
fuse-luks <image> <mountpoint> -p <passphrase> [options]

Options:
  -p <passphrase>      LUKS passphrase (also --pass=<passphrase>)
  -f                   Run in foreground (default: daemonise)
  -d                   Debug output — logs every FUSE call (implies -f)
  -o allow_other       Allow other users to access the mount
  -o fakeroot          New files/dirs get uid=0/gid=0 (implies allow_other)
```

> **Note:** `-o allow_other` and `-o fakeroot` require `user_allow_other` to be set in `/etc/fuse.conf`.

#### Examples

Daemonise (normal use):
```bash
fuse-luks mydata.img /mnt/mydata -p 'passphrase'
```

Stay in foreground for troubleshooting:
```bash
fuse-luks mydata.img /mnt/mydata -p 'passphrase' -f
```

Enable full FUSE debug output:
```bash
fuse-luks mydata.img /mnt/mydata -p 'passphrase' -d
```

Fakeroot mode — useful when the image will be used as a container root or served to other users, so all new files appear owned by root regardless of who creates them:
```bash
fuse-luks mydata.img /mnt/mydata -p 'passphrase' -o fakeroot
```

---

### fuse-luks-mkfs — format

Creates an ext4 filesystem inside an existing LUKS container. The LUKS container must already exist (`cryptsetup luksFormat` is a prerequisite); `fuse-luks-mkfs` can be re-run at any time to wipe and reformat.

```
fuse-luks-mkfs <image> <passphrase> [-b block_size] [-L label] [-N inodes]

  -b  Block size in bytes: 1024, 2048, or 4096 (default: 4096)
  -L  Volume label (up to 16 characters)
  -N  Inode count (default: 1 inode per 16 KiB of data)
```

The filesystem is created with the following ext4 features enabled: `extents`, `dir_index`, `large_file`, `metadata_csum`, `csum_seed`, `sparse_super`, `filetype`, `extra_isize`. This makes the image mountable by any Linux kernel that supports ext4, and fully interoperable with standard tools (`mount`, `e2fsck`, `tune2fs`).

**Inode density:** the default ratio of 1 inode per 16 KiB matches `mke2fs` defaults and suits general-purpose workloads. If you plan to store a very large number of small files, increase `-N`; for an image that will hold only a few large files (e.g. virtual machine disks, media archives), you can reduce it to save space.

#### Examples

Basic format:
```bash
fuse-luks-mkfs mydata.img 'passphrase'
```

With a volume label:
```bash
fuse-luks-mkfs mydata.img 'passphrase' -L myvolume
```

High inode density for many small files:
```bash
fuse-luks-mkfs mydata.img 'passphrase' -N 65536
```

#### Example output

```
Opening LUKS container …
  cipher: aes-xts-plain64, key=64 bytes, sector=512, data@+2097152 bytes
  data area: 102760448 bytes → 25088 blocks of 4096 bytes
  inodes: 256
Allocating group tables …
Writing bitmaps …
Creating root directory …
Creating lost+found …
Computing summary statistics …
Flushing …
Done. ext4 filesystem created (label: myvolume), 25088 blocks of 4096 bytes.
```

---

### fuse-luks-fsck — check

Verifies the integrity of the encrypted filesystem. Always run this on an **unmounted** image.

```
fuse-luks-fsck <image> <passphrase>

Exit codes:
  0  Filesystem is clean
  1  Errors found (filesystem was still openable)
  2  Fatal — could not open the image (wrong passphrase, not a LUKS
     container, truncated file, unsupported cipher, etc.)
```

Checks performed:
- Superblock magic number
- Metadata checksums (detected as a distinct failure, not silently ignored)
- Block-group descriptors
- Inode and block bitmaps
- Root inode (inode #2) — mode and link count
- Journal inode (if a journal is present)
- Full inode scan: orphaned inodes (allocated but `i_links_count=0`), zero-mode inodes, directory structural validity

**When to run:** after an unclean shutdown (power loss, `kill -9` on the daemon), before an important backup operation, or as part of a scheduled health check.

#### Example output (clean filesystem)

```
Opening LUKS container …
  cipher: aes-xts-plain64, key=64 bytes, sector=512 bytes, data@+2097152 bytes
Opening filesystem …

Superblock:
  magic       = 0xef53 (OK)
  block size  = 4096 bytes
  inode count = 256
  block count = 25088
  free inodes = 245
  free blocks = 24828
  label       = myvolume
  uuid        = a1b2c3d4-5678-90ab-cdef-1234567890ab

Block group descriptors:
  OK    ext2fs_check_desc

Bitmaps:
  OK    ext2fs_read_inode_bitmap
  OK    ext2fs_read_block_bitmap

Root inode (#2):
  OK    ext2fs_read_inode(root)
  mode  = 040755 (dir)
  links = 3

Journal: none

Inode scan:
  scanned 11 allocated inodes
  OK    inode scan

Filesystem appears clean.
```

#### Example output (errors found)

```
Opening filesystem …
  FAIL  metadata checksum invalid: ...

...
  FAIL  inode #7: allocated, i_links_count=0 (orphan)
  WARN  orphaned inodes: 1

*** ERRORS FOUND ***
```

---

### fuse-luks-tune — modify parameters

Adjusts filesystem settings in the superblock without reformatting. Changes take effect immediately and are visible to any subsequent mount (including `cryptsetup open` + `mount -t ext4`).

```
fuse-luks-tune <image> <passphrase> [options]

  -d                       Dump current settings (read-only, no changes written)
  -L <label>               Set volume label (≤16 characters)
  -U random|time|<uuid>    Set filesystem UUID
  -r <count>               Reserved block count (absolute)
  -m <percent>             Reserved blocks as percentage of total blocks
  -c <max_mounts>          Max mounts before an fsck is triggered (-1 = disable)
  -i <days>                Time-based check interval in days (0 = disable)
  -e continue|remount-ro|panic   Behaviour when the kernel detects a filesystem error
  -j                       Add a journal (converts ext2 → ext3/ext4)
  -J remove                Remove the journal (frees its blocks)
  -O <features>            Enable/disable feature flags (comma-separated;
                           prefix ^ to clear, e.g. extents,^metadata_csum)
```

Multiple options can be combined in a single invocation. All changes are flushed atomically to disk before the tool exits.

**UUID changes** are safe: `fuse-luks-mkfs` creates the filesystem with the `csum_seed` feature, which stores the checksum seed explicitly in the superblock independent of the UUID. Changing the UUID does not invalidate any metadata checksums.

#### Examples

Inspect current settings (read-only):
```bash
fuse-luks-tune mydata.img 'passphrase' -d
```

Set a label and generate a new random UUID:
```bash
fuse-luks-tune mydata.img 'passphrase' -L backup -U random
```

Set a specific UUID:
```bash
fuse-luks-tune mydata.img 'passphrase' -U 12345678-1234-1234-1234-123456789abc
```

Add a journal (enables ext3/4 journalling for crash consistency):
```bash
fuse-luks-tune mydata.img 'passphrase' -j
```

Remove the journal (reclaims the space it occupied):
```bash
fuse-luks-tune mydata.img 'passphrase' -J remove
```

Disable automatic fsck triggers (useful for read-only or infrequently written images):
```bash
fuse-luks-tune mydata.img 'passphrase' -c -1 -i 0
```

Reduce reserved space to 1% (default is 5%; useful for data-only volumes where root's reserved headroom is unnecessary):
```bash
fuse-luks-tune mydata.img 'passphrase' -m 1
```

Set error behaviour to remount read-only on filesystem errors:
```bash
fuse-luks-tune mydata.img 'passphrase' -e remount-ro
```

#### Example output of `-d`

```
Opening LUKS container …
Opening filesystem …
  block size=4096  inodes=256  blocks=25088
Filesystem settings:
  Label              : myvolume
  UUID               : a1b2c3d4-5678-90ab-cdef-1234567890ab
  Block size         : 4096 bytes
  Block count        : 25088
  Free blocks        : 24828
  Inode count        : 256
  Free inodes        : 245
  Reserved blocks    : 251 (1%)
  Max mount count    : disabled
  Mount count        : 2
  Check interval     : disabled
  Error behaviour    : continue
  Journal            : disabled
  Features           : extents dir_index large_file metadata_csum sparse_super filetype extra_isize
  Created            : Thu Feb 27 10:00:00 2026
  Last write         : Thu Feb 27 10:05:00 2026
```

---

## Supported ciphers

Only **AES-XTS** (`aes-xts-plain64`) is supported, with 128-bit or 256-bit keys. This is the default cipher for `cryptsetup luksFormat` on all modern systems.

LUKS1 and LUKS2 containers are both supported (libcryptsetup handles both transparently).

## Security properties

- **No root required** — LUKS key derivation and AES-XTS decryption happen entirely in userspace via libcryptsetup and OpenSSL.
- **Passphrase zeroed immediately** — `explicit_bzero()` clears the passphrase from `argv` and heap as soon as `luks_get_params()` returns. The volume key is likewise zeroed after `ext2_open()`.
- **Memory locked** — `mlock()` prevents the passphrase from being swapped to disk.
- **Core dumps disabled** — `prctl(PR_SET_DUMPABLE, 0)` prevents the process from writing a core dump that could expose key material.
- **Close-on-exec** — the image file descriptor has `O_CLOEXEC`, so it is not inherited by child processes.

## Limitations

- **Single-threaded** — libext2fs is not thread-safe. FUSE runs in single-threaded mode (`-s`). Throughput on multi-core systems is limited accordingly.
- **AES-XTS only** — other LUKS cipher/mode combinations (Twofish, Serpent, AES-CBC, etc.) are not supported.
- **Userspace performance** — every block I/O crosses the FUSE boundary and performs software AES. Expect roughly half the throughput of a native dm-crypt mount.
- **No online resize** — the image must be unmounted to resize.

## Architecture

```
┌─────────────────────────────┐
│        application          │
├─────────────────────────────┤
│       FUSE kernel module    │
├─────────────────────────────┤
│   fuse-luks (fuse_ops.c)    │  ← FUSE operation handlers
│      libext2fs API          │  ← filesystem logic
│   LUKS io_manager           │  ← custom ext2fs I/O back-end
│   (crypto_io.c)             │
│      AES-XTS (OpenSSL)      │  ← per-sector encryption/decryption
│      image file (pread/     │  ← raw I/O on the .img file
│               pwrite)       │
└─────────────────────────────┘
```

The custom `io_manager` (`crypto_io.c`) is the core of the project. It intercepts every block read/write that libext2fs makes and transparently decrypts or encrypts the corresponding sector using AES-XTS with the sector number as the IV — identical to the convention used by dm-crypt, so images are fully interoperable with `cryptsetup open` / `mount`.

## Tests

```bash
# Run the full suite (requires root for FUSE mount operations)
sudo tests/run_tests.sh
# The script creates /tmp/stage2fs if needed and generates a fresh passphrase each run.
```

To use an existing image or a known passphrase:

```bash
sudo IMG=/path/to/luks.img PASS=mypassphrase tests/run_tests.sh
```

## License

MIT
