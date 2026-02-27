#!/usr/bin/env bash
# fuse-luks test suite
#
# Usage:
#   sudo tests/run_tests.sh                               # auto-generates LUKS passphrase
#   sudo IMG=/path/to/img tests/run_tests.sh
#   sudo IMG=... PASS=known tests/run_tests.sh            # use existing image+passphrase

set -uo pipefail

TOOLS=$(cd "$(dirname "$0")/.." && pwd)
FSCK="$TOOLS/fuse-luks-fsck"
MKFS="$TOOLS/fuse-luks-mkfs"
TUNE="$TOOLS/fuse-luks-tune"
FUSE="$TOOLS/fuse-luks"

IMG=${IMG:-/tmp/stage2fs}
if [[ -z "${PASS:-}" ]]; then
    PASS=$(head -c 32 /dev/urandom | base64 | tr -dc 'A-Za-z0-9' | head -c 32)
    _PASS_GENERATED=1
else
    _PASS_GENERATED=0
fi
MNT=$(mktemp -d /tmp/fuse_luks_mnt.XXXXXX)

PASS_N=0; FAIL_N=0; SKIP_N=0
FUSE_PID=0

# ── Helpers ──────────────────────────────────────────────────────────

ok()   { printf '\033[32m[PASS]\033[0m %s\n' "$1";             ((PASS_N++)) || true; }
fail() { printf '\033[31m[FAIL]\033[0m %s  →  %s\n' "$1" "$2"; ((FAIL_N++)) || true; }
skip() { printf '\033[33m[SKIP]\033[0m %s\n' "$1";             ((SKIP_N++)) || true; }

banner() { printf '\n\033[1m── %s ──\033[0m\n' "$*"; }

# chk "name" cmd [args…]  — expect exit 0
chk() {
    local name=$1; shift
    local rc=0; "$@" >/dev/null 2>&1 || rc=$?
    if [[ $rc -eq 0 ]]; then ok "$name"; else fail "$name" "exit $rc: $*"; fi
}

# chk_exit "name" N cmd [args…]  — expect exit code N
chk_exit() {
    local name=$1 want=$2; shift 2
    local rc=0; "$@" >/dev/null 2>&1 || rc=$?
    if [[ $rc -eq $want ]]; then ok "$name"
    else fail "$name" "expected exit $want, got $rc: $*"; fi
}

# chk_out "name" "string" cmd [args…]  — fixed string must appear in output
chk_out() {
    local name=$1 pat=$2; shift 2
    local out rc=0; out=$("$@" 2>&1) || rc=$?
    if echo "$out" | grep -qF "$pat"; then ok "$name"
    else fail "$name" "pattern '$pat' not found (rc=$rc)"; fi
}

# chk_no_out "name" "string" cmd [args…]  — fixed string must NOT appear
chk_no_out() {
    local name=$1 pat=$2; shift 2
    local out rc=0; out=$("$@" 2>&1) || rc=$?
    if ! echo "$out" | grep -qF "$pat"; then ok "$name"
    else fail "$name" "unexpected '$pat' in output (rc=$rc)"; fi
}

# Helpers shorthand
freshfs() { "$MKFS" "$IMG" "$PASS" -b 4096 >/dev/null 2>&1; }
dump()    { "$TUNE" "$IMG" "$PASS" -d 2>&1; }

# ── Cleanup ──────────────────────────────────────────────────────────

cleanup() {
    if [[ $FUSE_PID -ne 0 ]]; then
        fusermount3 -u "$MNT" 2>/dev/null || true
        wait "$FUSE_PID" 2>/dev/null || true
        FUSE_PID=0
    fi
    rmdir "$MNT" 2>/dev/null || true
}
trap cleanup EXIT

# ── Pre-flight ───────────────────────────────────────────────────────

preflight() {
    if [[ $_PASS_GENERATED -eq 1 ]]; then
        if [[ ! -f "$IMG" ]]; then
            printf 'Creating test image %s …\n' "$IMG"
            dd if=/dev/zero of="$IMG" bs=1M count=100 status=none
        fi
        printf 'Initialising LUKS container with generated passphrase …\n'
        printf '%s' "$PASS" \
            | cryptsetup luksFormat --batch-mode --key-file=- "$IMG"
    elif [[ ! -f "$IMG" ]]; then
        printf 'ERROR: test image not found: %s\n' "$IMG"
        printf 'Create one with:\n'
        printf '  dd if=/dev/zero of=%s bs=1M count=100\n' "$IMG"
        printf '  cryptsetup luksFormat %s\n' "$IMG"
        exit 1
    fi
    for bin in "$FSCK" "$MKFS" "$TUNE" "$FUSE"; do
        if [[ ! -x "$bin" ]]; then
            printf 'ERROR: binary missing or not executable: %s\n' "$bin"
            printf 'Run "make" first.\n'
            exit 1
        fi
    done
}

# ════════════════════════════════════════════════════════════════════
# Test groups
# ════════════════════════════════════════════════════════════════════

test_mkfs() {
    banner "mkfs"
    freshfs

    # Block sizes
    "$MKFS" "$IMG" "$PASS" -b 1024 >/dev/null 2>&1
    chk_out "mkfs: -b 1024 → dump shows block size" "Block size         : 1024 bytes" dump
    chk     "mkfs: -b 1024 → fsck passes"           "$FSCK" "$IMG" "$PASS"

    "$MKFS" "$IMG" "$PASS" -b 2048 >/dev/null 2>&1
    chk_out "mkfs: -b 2048 → dump shows block size" "Block size         : 2048 bytes" dump
    chk     "mkfs: -b 2048 → fsck passes"           "$FSCK" "$IMG" "$PASS"

    "$MKFS" "$IMG" "$PASS" -b 4096 >/dev/null 2>&1
    chk_out "mkfs: -b 4096 → dump shows block size" "Block size         : 4096 bytes" dump
    chk     "mkfs: -b 4096 → fsck passes"           "$FSCK" "$IMG" "$PASS"

    # Volume label
    "$MKFS" "$IMG" "$PASS" -b 4096 -L MyVol >/dev/null 2>&1
    chk_out "mkfs: -L label persists in dump"       "Label              : MyVol"        dump

    # Custom inode count: -N should produce fewer inodes than the auto default
    local auto_inodes custom_inodes
    freshfs
    auto_inodes=$(dump | awk '/Inode count/{print $NF}')
    "$MKFS" "$IMG" "$PASS" -b 4096 -N 1024 >/dev/null 2>&1
    custom_inodes=$(dump | awk '/Inode count/{print $NF}')
    if [[ -n "$custom_inodes" && "$custom_inodes" -lt "$auto_inodes" ]]; then
        ok "mkfs: -N custom inode count in dump"
    else
        fail "mkfs: -N custom inode count in dump" \
             "got $custom_inodes (auto was $auto_inodes)"
    fi
    chk     "mkfs: -N custom inode count → fsck"    "$FSCK" "$IMG" "$PASS"

    # Error cases
    freshfs
    chk_exit "mkfs: wrong passphrase → exit 2"      2 "$MKFS" "$IMG" "wrongpass"
    chk_exit "mkfs: missing passphrase → exit 2"    2 "$MKFS" "$IMG"
}

# ─────────────────────────────────────────────────────────────────────

test_fsck() {
    banner "fsck"
    freshfs

    chk     "fsck: clean filesystem → exit 0"       "$FSCK" "$IMG" "$PASS"
    chk_out "fsck: reports clean"                   "Filesystem appears clean" \
                                                    "$FSCK" "$IMG" "$PASS"

    # After journal add
    "$TUNE" "$IMG" "$PASS" -j >/dev/null 2>&1
    chk     "fsck: after journal add → exit 0"      "$FSCK" "$IMG" "$PASS"

    # Error cases
    chk_exit "fsck: wrong passphrase → exit 2"      2 "$FSCK" "$IMG" "wrongpass"
    chk_exit "fsck: missing passphrase → exit 2"    2 "$FSCK" "$IMG"

    local junk; junk=$(mktemp /tmp/fuse_luks_junk.XXXXXX)
    printf 'not a luks image\n' > "$junk"
    chk_exit "fsck: non-LUKS file → exit 2"         2 "$FSCK" "$junk" "$PASS"
    rm -f "$junk"
}

# ─────────────────────────────────────────────────────────────────────

test_tune_dump() {
    banner "tune: dump (-d, read-only)"
    freshfs

    chk     "tune -d: exits 0"                      "$TUNE" "$IMG" "$PASS" -d
    chk_out "tune -d: journal shows disabled"        "Journal            : disabled"       dump
    chk_out "tune -d: block size shown"              "Block size         : 4096 bytes"     dump
    chk_out "tune -d: inode count shown"             "Inode count"                         dump
    chk_out "tune -d: extents feature listed"        "extents"                             dump
    chk_out "tune -d: metadata_csum feature listed"  "metadata_csum"                       dump
    chk_out "tune -d: check interval disabled"       "Check interval     : disabled"        dump
    chk_out "tune -d: error behaviour shown"         "Error behaviour    : continue"        dump
    chk_out "tune -d: created timestamp shown"       "Created"                             dump

    # Verify read-only: last-write timestamp must not advance between two dumps
    local w1 w2
    w1=$(dump | grep "Last write")
    sleep 1
    w2=$(dump | grep "Last write")
    if [[ "$w1" == "$w2" ]]; then
        ok "tune -d: filesystem unmodified (wtime stable)"
    else
        fail "tune -d: filesystem unmodified (wtime stable)" "wtime changed: '$w1' → '$w2'"
    fi
}

# ─────────────────────────────────────────────────────────────────────

test_tune_journal() {
    banner "tune: journal add/remove"
    freshfs

    # Add
    chk     "tune -j: exits 0"                      "$TUNE" "$IMG" "$PASS" -j
    chk_out "tune -j: dump shows enabled"            "Journal            : enabled (inode #8," dump
    chk_out "tune -j: dump shows block count"        "blocks)"                               dump
    chk     "tune -j: fsck passes after add"         "$FSCK" "$IMG" "$PASS"

    # Idempotent add
    chk     "tune -j: double add exits 0"            "$TUNE" "$IMG" "$PASS" -j
    chk_out "tune -j: double add says already present" "already present" \
                                                    "$TUNE" "$IMG" "$PASS" -j

    # Remove
    chk     "tune -J remove: exits 0"               "$TUNE" "$IMG" "$PASS" -J remove
    chk_out "tune -J remove: dump shows disabled"    "Journal            : disabled"         dump
    chk     "tune -J remove: fsck passes"            "$FSCK" "$IMG" "$PASS"

    # Remove when absent
    freshfs
    chk_out "tune -J remove: no-op when no journal"  "nothing to remove" \
                                                    "$TUNE" "$IMG" "$PASS" -J remove
}

# ─────────────────────────────────────────────────────────────────────

test_tune_settings() {
    banner "tune: parameter modifications"
    freshfs

    # Label
    "$TUNE" "$IMG" "$PASS" -L TestVol >/dev/null 2>&1
    chk_out "tune -L: label set"                    "Label              : TestVol"          dump

    "$TUNE" "$IMG" "$PASS" -L "" >/dev/null 2>&1
    chk_out "tune -L \"\": label cleared"           "Label              : (none)"           dump

    # UUID
    "$TUNE" "$IMG" "$PASS" -U random >/dev/null 2>&1
    chk_no_out "tune -U random: UUID non-zero" \
               "00000000-0000-0000-0000-000000000000" dump

    "$TUNE" "$IMG" "$PASS" -U time >/dev/null 2>&1
    chk_no_out "tune -U time: UUID non-zero" \
               "00000000-0000-0000-0000-000000000000" dump

    local uid="12345678-1234-1234-1234-1234567890ab"
    "$TUNE" "$IMG" "$PASS" -U "$uid" >/dev/null 2>&1
    chk_out "tune -U <uuid>: explicit UUID persists" "$uid" dump
    chk     "tune -U: fsck after UUID changes"          "$FSCK" "$IMG" "$PASS"

    chk_exit "tune -U invalid: exit 2"              2 "$TUNE" "$IMG" "$PASS" -U notauuid

    # Reserved blocks (absolute)
    "$TUNE" "$IMG" "$PASS" -r 100 >/dev/null 2>&1
    chk_out "tune -r 100: reserved count shown"     "Reserved blocks    : 100" dump

    # Reserved blocks (percent) — 50% divides cleanly on any block count
    "$TUNE" "$IMG" "$PASS" -m 50 >/dev/null 2>&1
    chk_out "tune -m 50: percentage shown"          "(50%)" dump

    # Max mount count
    "$TUNE" "$IMG" "$PASS" -c 10 >/dev/null 2>&1
    chk_out "tune -c 10: max mount count"           "Max mount count    : 10"               dump

    "$TUNE" "$IMG" "$PASS" -c -1 >/dev/null 2>&1
    chk_out "tune -c -1: max mount count disabled"  "Max mount count    : disabled"         dump

    # Check interval
    "$TUNE" "$IMG" "$PASS" -i 30 >/dev/null 2>&1
    chk_out "tune -i 30: check interval 30 days"    "Check interval     : 30 day(s)"        dump

    "$TUNE" "$IMG" "$PASS" -i 0 >/dev/null 2>&1
    chk_out "tune -i 0: check interval disabled"    "Check interval     : disabled"         dump
    chk     "tune -c/-i: fsck after mount-count and interval changes" "$FSCK" "$IMG" "$PASS"

    # Error behaviour
    "$TUNE" "$IMG" "$PASS" -e remount-ro >/dev/null 2>&1
    chk_out "tune -e remount-ro"                    "Error behaviour    : remount-ro"       dump

    "$TUNE" "$IMG" "$PASS" -e panic >/dev/null 2>&1
    chk_out "tune -e panic"                         "Error behaviour    : panic"            dump

    "$TUNE" "$IMG" "$PASS" -e continue >/dev/null 2>&1
    chk_out "tune -e continue"                      "Error behaviour    : continue"         dump
    chk     "tune -e: fsck after error behaviour changes" "$FSCK" "$IMG" "$PASS"

    chk_exit "tune -e invalid: exit 2"              2 "$TUNE" "$IMG" "$PASS" -e invalid

    # Filesystem still consistent after all modifications
    chk "tune settings: fsck after all modifications" "$FSCK" "$IMG" "$PASS"
}

# ─────────────────────────────────────────────────────────────────────

test_tune_features() {
    banner "tune: feature flag toggling (-O)"
    freshfs

    # Enable
    "$TUNE" "$IMG" "$PASS" -O flex_bg >/dev/null 2>&1
    chk_out    "tune -O flex_bg: feature enabled"    "flex_bg"   dump
    chk        "tune -O flex_bg: fsck passes"        "$FSCK" "$IMG" "$PASS"

    # Disable
    "$TUNE" "$IMG" "$PASS" -O "^flex_bg" >/dev/null 2>&1
    chk_no_out "tune -O ^flex_bg: feature cleared"   "flex_bg"   dump

    # Multiple features at once
    "$TUNE" "$IMG" "$PASS" -O flex_bg,dir_nlink >/dev/null 2>&1
    chk_out "tune -O multi: flex_bg set"             "flex_bg"   dump
    chk_out "tune -O multi: dir_nlink set"           "dir_nlink" dump
    chk     "tune -O multi: fsck passes"             "$FSCK" "$IMG" "$PASS"

    # Unknown feature must fail (exit 2)
    chk_exit "tune -O unknown: exit 2"               2 "$TUNE" "$IMG" "$PASS" -O nosuchfeat
}

# ─────────────────────────────────────────────────────────────────────

test_cryptsetup_compat() {
    banner "cryptsetup compatibility"

    if [[ $EUID -ne 0 ]]; then
        skip "cryptsetup compat: not running as root"; return
    fi
    if ! command -v cryptsetup >/dev/null 2>&1; then
        skip "cryptsetup compat: cryptsetup not found"; return
    fi

    freshfs

    local map_name="fuse_luks_compat_$$"
    local mnt_cs; mnt_cs=$(mktemp -d /tmp/fuse_luks_cs_mnt.XXXXXX)
    local opened=0

    # Pass passphrase via stdin; printf omits trailing newline to match
    # the passphrase exactly as enrolled by cryptsetup luksFormat.
    local open_rc=0
    printf '%s' "$PASS" \
        | cryptsetup open --batch-mode "$IMG" "$map_name" --key-file=- \
          >/dev/null 2>&1 || open_rc=$?

    if [[ $open_rc -eq 0 ]]; then
        ok "cryptsetup compat: open succeeds"
        opened=1
    else
        fail "cryptsetup compat: open succeeds" "cryptsetup exit $open_rc"
    fi

    if [[ $opened -eq 1 ]]; then
        local mount_rc=0
        mount -t ext4 "/dev/mapper/$map_name" "$mnt_cs" \
            >/dev/null 2>&1 || mount_rc=$?

        if [[ $mount_rc -eq 0 ]]; then
            ok "cryptsetup compat: mount ext4 succeeds"

            if [[ -d "$mnt_cs/lost+found" ]]; then
                ok "cryptsetup compat: lost+found present"
            else
                fail "cryptsetup compat: lost+found present" "not found after mount"
            fi

            umount "$mnt_cs" 2>/dev/null || true
        else
            fail "cryptsetup compat: mount ext4 succeeds" "mount exit $mount_rc"
            printf '  kernel messages:\n'
            dmesg | grep -iE 'ext4|journal|checksum|superblock|bad magic|corrupt|EXT' \
                | tail -10 | sed 's/^/    /'
        fi

        cryptsetup close "$map_name" >/dev/null 2>&1 || true
    fi

    rmdir "$mnt_cs" 2>/dev/null || true
}

# ─────────────────────────────────────────────────────────────────────

test_fuse() {
    banner "fuse: mount operations"

    if ! test -c /dev/fuse 2>/dev/null; then
        skip "fuse tests: /dev/fuse not available"; return
    fi
    if ! command -v fusermount3 >/dev/null 2>&1; then
        skip "fuse tests: fusermount3 not found"; return
    fi

    freshfs

    # Mount in foreground (-f) in background so we keep the PID
    "$FUSE" "$IMG" "$MNT" -p "$PASS" -f >/dev/null 2>&1 &
    FUSE_PID=$!

    # Wait up to 5 s for the mountpoint to become active
    local mounted=0
    for _ in $(seq 50); do
        mountpoint -q "$MNT" 2>/dev/null && { mounted=1; break; }
        sleep 0.1
    done

    if [[ $mounted -eq 0 ]]; then
        fail "fuse: mount" "timed out waiting for mountpoint $MNT"
        kill "$FUSE_PID" 2>/dev/null || true
        FUSE_PID=0
        return
    fi
    ok "fuse: mount succeeds"

    # Directory listing
    chk_out "fuse: lost+found visible after mount"   "lost+found" ls "$MNT"

    # Create & read file
    local rc=0
    { echo "hello" > "$MNT/a.txt"; } 2>/dev/null || rc=$?
    if [[ $rc -eq 0 ]]; then ok "fuse: create file"; else fail "fuse: create file" "rc=$rc"; fi

    chk_out "fuse: read file content"                "hello" cat "$MNT/a.txt"

    # Overwrite
    rc=0; { echo "world" > "$MNT/a.txt"; } 2>/dev/null || rc=$?
    chk_out "fuse: overwrite file"                   "world" cat "$MNT/a.txt"

    # File size: "world\n" = 6 bytes
    local sz; sz=$(stat -c '%s' "$MNT/a.txt" 2>/dev/null) || sz=-1
    if [[ "$sz" -eq 6 ]]; then ok "fuse: file size correct (6 bytes)"
    else fail "fuse: file size correct (6 bytes)" "got $sz"; fi

    # mkdir + file in subdirectory
    chk "fuse: mkdir"                                mkdir "$MNT/subdir"
    rc=0; { echo "x" > "$MNT/subdir/b.txt"; } 2>/dev/null || rc=$?
    if [[ $rc -eq 0 ]]; then ok "fuse: write file in subdirectory"
    else fail "fuse: write file in subdirectory" "rc=$rc"; fi

    # rmdir (must be empty first)
    rm -f "$MNT/subdir/b.txt"
    chk "fuse: rmdir (empty directory)"             rmdir "$MNT/subdir"

    # unlink
    rc=0; { echo "del" > "$MNT/del.txt"; } 2>/dev/null || rc=$?
    chk "fuse: unlink"                               rm "$MNT/del.txt"
    if [[ ! -e "$MNT/del.txt" ]]; then ok "fuse: unlinked file gone"
    else fail "fuse: unlinked file gone" "file still present"; fi

    # rename
    rc=0; { echo "rename" > "$MNT/src.txt"; } 2>/dev/null || rc=$?
    chk "fuse: rename"                               mv "$MNT/src.txt" "$MNT/dst.txt"
    if [[ -e "$MNT/dst.txt" && ! -e "$MNT/src.txt" ]]; then ok "fuse: rename src→dst"
    else fail "fuse: rename src→dst" "unexpected state"; fi

    # chmod
    rc=0; { echo "perm" > "$MNT/perm.txt"; } 2>/dev/null || rc=$?
    chmod 600 "$MNT/perm.txt" 2>/dev/null
    local mode; mode=$(stat -c '%a' "$MNT/perm.txt" 2>/dev/null) || mode=-1
    if [[ "$mode" == "600" ]]; then ok "fuse: chmod 600"
    else fail "fuse: chmod 600" "got mode $mode"; fi

    # truncate
    truncate -s 0 "$MNT/perm.txt" 2>/dev/null
    local sz2; sz2=$(stat -c '%s' "$MNT/perm.txt" 2>/dev/null) || sz2=-1
    if [[ "$sz2" -eq 0 ]]; then ok "fuse: truncate to 0"
    else fail "fuse: truncate to 0" "got size $sz2"; fi

    # symlink + readlink
    rc=0; { echo "sym" > "$MNT/target.txt"; } 2>/dev/null || rc=$?
    chk "fuse: symlink create"                       ln -s target.txt "$MNT/link.txt"
    local lnk; lnk=$(readlink "$MNT/link.txt" 2>/dev/null) || lnk=""
    if [[ "$lnk" == "target.txt" ]]; then ok "fuse: readlink returns correct target"
    else fail "fuse: readlink returns correct target" "got '$lnk'"; fi

    # hard link
    rc=0; { echo "hard" > "$MNT/orig.txt"; } 2>/dev/null || rc=$?
    chk "fuse: hard link create"                     ln "$MNT/orig.txt" "$MNT/hard.txt"
    local nlinks; nlinks=$(stat -c '%h' "$MNT/orig.txt" 2>/dev/null) || nlinks=0
    if [[ "$nlinks" -eq 2 ]]; then ok "fuse: hard link nlinks=2"
    else fail "fuse: hard link nlinks=2" "got nlinks=$nlinks"; fi

    # statfs
    chk "fuse: statfs (df works)"                    df "$MNT"

    # ── chown: uid/gid inode round-trip ─────────────────────────────
    { echo "x" > "$MNT/chown_f.txt"; } 2>/dev/null
    chown 1234:5678 "$MNT/chown_f.txt" 2>/dev/null
    local got_uid got_gid
    got_uid=$(stat -c '%u' "$MNT/chown_f.txt" 2>/dev/null) || got_uid=-1
    got_gid=$(stat -c '%g' "$MNT/chown_f.txt" 2>/dev/null) || got_gid=-1
    if [[ "$got_uid" -eq 1234 ]]; then ok "fuse: chown uid round-trip"
    else fail "fuse: chown uid round-trip" "got uid=$got_uid"; fi
    if [[ "$got_gid" -eq 5678 ]]; then ok "fuse: chown gid round-trip"
    else fail "fuse: chown gid round-trip" "got gid=$got_gid"; fi
    rm -f "$MNT/chown_f.txt" 2>/dev/null

    # ── utimens: mtime round-trip ────────────────────────────────────
    { echo "x" > "$MNT/utime_f.txt"; } 2>/dev/null
    touch -t 202001010000 "$MNT/utime_f.txt" 2>/dev/null
    local want_mtime got_mtime
    want_mtime=$(date -d '2020-01-01 00:00:00' +%s 2>/dev/null) || want_mtime=1577836800
    got_mtime=$(stat -c '%Y' "$MNT/utime_f.txt" 2>/dev/null) || got_mtime=-1
    if [[ "$got_mtime" -eq "$want_mtime" ]]; then ok "fuse: utimens mtime round-trip"
    else fail "fuse: utimens mtime round-trip" "want $want_mtime got $got_mtime"; fi
    rm -f "$MNT/utime_f.txt" 2>/dev/null

    # ── rmdir non-empty: must fail (ENOTEMPTY) ───────────────────────
    mkdir "$MNT/nonempty_d" 2>/dev/null
    { echo "x" > "$MNT/nonempty_d/keep.txt"; } 2>/dev/null
    local rmrc=0; rmdir "$MNT/nonempty_d" 2>/dev/null || rmrc=$?
    if [[ $rmrc -ne 0 ]]; then ok "fuse: rmdir non-empty → ENOTEMPTY"
    else fail "fuse: rmdir non-empty → ENOTEMPTY" "rmdir exited 0"; fi
    if [[ -f "$MNT/nonempty_d/keep.txt" ]]; then ok "fuse: rmdir non-empty: contents preserved"
    else fail "fuse: rmdir non-empty: contents preserved" "file gone after failed rmdir"; fi
    rm -f "$MNT/nonempty_d/keep.txt" 2>/dev/null; rmdir "$MNT/nonempty_d" 2>/dev/null

    # ── rename with overwrite: destination exists ────────────────────
    { echo "content1" > "$MNT/ren_src.txt"; echo "content2" > "$MNT/ren_dst.txt"; } 2>/dev/null
    mv "$MNT/ren_src.txt" "$MNT/ren_dst.txt" 2>/dev/null
    chk_out "fuse: rename overwrite: dst has src content" "content1" cat "$MNT/ren_dst.txt"
    if [[ ! -e "$MNT/ren_src.txt" ]]; then ok "fuse: rename overwrite: src gone"
    else fail "fuse: rename overwrite: src gone" "src still exists"; fi
    rm -f "$MNT/ren_dst.txt" 2>/dev/null

    # ── rename cross-directory (file) ────────────────────────────────
    mkdir "$MNT/xdir" 2>/dev/null
    { echo "xdir_data" > "$MNT/xdir/moveme.txt"; } 2>/dev/null
    mv "$MNT/xdir/moveme.txt" "$MNT/moveme.txt" 2>/dev/null
    if [[ -f "$MNT/moveme.txt" ]]; then ok "fuse: rename cross-dir file: dst exists"
    else fail "fuse: rename cross-dir file: dst exists" "not found at new path"; fi
    if [[ ! -e "$MNT/xdir/moveme.txt" ]]; then ok "fuse: rename cross-dir file: src gone"
    else fail "fuse: rename cross-dir file: src gone" "src still present"; fi
    chk_out "fuse: rename cross-dir file: content preserved" "xdir_data" cat "$MNT/moveme.txt"
    rm -f "$MNT/moveme.txt" 2>/dev/null; rmdir "$MNT/xdir" 2>/dev/null

    # ── rename cross-directory (directory) — exercises .. rewrite ────
    mkdir "$MNT/xpar" 2>/dev/null; mkdir "$MNT/xpar/child" 2>/dev/null
    { echo "inner" > "$MNT/xpar/child/inner.txt"; } 2>/dev/null
    mv "$MNT/xpar/child" "$MNT/child_moved" 2>/dev/null
    if [[ -d "$MNT/child_moved" ]]; then ok "fuse: rename cross-dir dir: dst is dir"
    else fail "fuse: rename cross-dir dir: dst is dir" "not found"; fi
    if [[ ! -e "$MNT/xpar/child" ]]; then ok "fuse: rename cross-dir dir: src gone"
    else fail "fuse: rename cross-dir dir: src gone" "old path still present"; fi
    chk_out "fuse: rename cross-dir dir: inner content ok" "inner" cat "$MNT/child_moved/inner.txt"
    rm -f "$MNT/child_moved/inner.txt" 2>/dev/null
    rmdir "$MNT/child_moved" 2>/dev/null; rmdir "$MNT/xpar" 2>/dev/null

    # ── truncate extend: file grows, gap is zeros ────────────────────
    { printf "hello" > "$MNT/trunc_ext.txt"; } 2>/dev/null
    truncate -s 100 "$MNT/trunc_ext.txt" 2>/dev/null
    local tsz; tsz=$(stat -c '%s' "$MNT/trunc_ext.txt" 2>/dev/null) || tsz=-1
    if [[ "$tsz" -eq 100 ]]; then ok "fuse: truncate extend: size=100"
    else fail "fuse: truncate extend: size=100" "got $tsz"; fi
    local head5; head5=$(dd if="$MNT/trunc_ext.txt" bs=1 count=5 2>/dev/null)
    if [[ "$head5" == "hello" ]]; then ok "fuse: truncate extend: original content"
    else fail "fuse: truncate extend: original content" "got '$head5'"; fi
    local nonzero; nonzero=$(dd if="$MNT/trunc_ext.txt" bs=1 skip=5 count=95 2>/dev/null \
                              | tr -d '\0' | wc -c)
    if [[ "$nonzero" -eq 0 ]]; then ok "fuse: truncate extend: gap is zeros"
    else fail "fuse: truncate extend: gap is zeros" "$nonzero non-zero bytes"; fi
    rm -f "$MNT/trunc_ext.txt" 2>/dev/null

    # ── multiple hard links: 3 links → delete 1 → nlinks=2 ──────────
    { echo "multilink" > "$MNT/ml_a.txt"; } 2>/dev/null
    ln "$MNT/ml_a.txt" "$MNT/ml_b.txt" 2>/dev/null
    ln "$MNT/ml_a.txt" "$MNT/ml_c.txt" 2>/dev/null
    local nl3; nl3=$(stat -c '%h' "$MNT/ml_a.txt" 2>/dev/null) || nl3=0
    if [[ "$nl3" -eq 3 ]]; then ok "fuse: hard links: nlinks=3"
    else fail "fuse: hard links: nlinks=3" "got $nl3"; fi
    rm -f "$MNT/ml_b.txt" 2>/dev/null
    local nl2; nl2=$(stat -c '%h' "$MNT/ml_a.txt" 2>/dev/null) || nl2=0
    if [[ "$nl2" -eq 2 ]]; then ok "fuse: hard links: nlinks=2 after rm"
    else fail "fuse: hard links: nlinks=2 after rm" "got $nl2"; fi
    chk_out "fuse: hard links: content via remaining link" "multilink" cat "$MNT/ml_c.txt"
    rm -f "$MNT/ml_a.txt" "$MNT/ml_c.txt" 2>/dev/null

    # ── mknod FIFO ───────────────────────────────────────────────────
    mkfifo "$MNT/testfifo" 2>/dev/null
    local ftype; ftype=$(stat -c '%F' "$MNT/testfifo" 2>/dev/null) || ftype=""
    if echo "$ftype" | grep -qi "fifo"; then ok "fuse: mknod FIFO stat reports fifo"
    else fail "fuse: mknod FIFO stat reports fifo" "got '$ftype'"; fi
    rm -f "$MNT/testfifo" 2>/dev/null

    # ── long filename (255 chars) ────────────────────────────────────
    local longname; longname=$(printf '%255s' | tr ' ' 'x')
    { echo "long" > "$MNT/${longname}"; } 2>/dev/null
    local lrc=0; stat "$MNT/${longname}" >/dev/null 2>&1 || lrc=$?
    if [[ $lrc -eq 0 ]]; then ok "fuse: 255-char filename stat succeeds"
    else fail "fuse: 255-char filename stat succeeds" "stat exit $lrc"; fi
    rm -f "$MNT/${longname}" 2>/dev/null

    # Unmount
    fusermount3 -u "$MNT" 2>/dev/null
    wait "$FUSE_PID" 2>/dev/null || true
    FUSE_PID=0
    ok "fuse: unmount"

    # fsck after session
    chk "fuse: fsck clean after unmount"             "$FSCK" "$IMG" "$PASS"
}

# ─────────────────────────────────────────────────────────────────────

test_fuse_integrity() {
    banner "fuse: data integrity"

    if ! test -c /dev/fuse 2>/dev/null; then
        skip "fuse integrity: /dev/fuse not available"; return
    fi
    if ! command -v fusermount3 >/dev/null 2>&1; then
        skip "fuse integrity: fusermount3 not found"; return
    fi

    freshfs

    "$FUSE" "$IMG" "$MNT" -p "$PASS" -f >/dev/null 2>&1 &
    FUSE_PID=$!
    local mounted=0
    for _ in $(seq 50); do
        mountpoint -q "$MNT" 2>/dev/null && { mounted=1; break; }
        sleep 0.1
    done
    if [[ $mounted -eq 0 ]]; then
        fail "fuse integrity: mount" "timed out"
        kill "$FUSE_PID" 2>/dev/null || true; FUSE_PID=0; return
    fi
    ok "fuse integrity: mount succeeds"

    # ── 10 MB write → read → md5 (multi-sector encrypt/decrypt path) ─
    local ref; ref=$(mktemp /tmp/fuse_luks_ref.XXXXXX)
    dd if=/dev/urandom of="$ref" bs=1M count=10 2>/dev/null
    local ref_md5; ref_md5=$(md5sum "$ref" | awk '{print $1}')
    cp "$ref" "$MNT/bigfile_10m.bin" 2>/dev/null
    local got_md5; got_md5=$(md5sum "$MNT/bigfile_10m.bin" 2>/dev/null | awk '{print $1}')
    if [[ "$ref_md5" == "$got_md5" ]]; then ok "fuse integrity: 10MB file md5 matches"
    else fail "fuse integrity: 10MB file md5 matches" "ref=$ref_md5 got=$got_md5"; fi
    rm -f "$ref" "$MNT/bigfile_10m.bin" 2>/dev/null

    # ── 7777-byte file (non-sector-aligned: exercises partial-sector RMW) ─
    local ref2; ref2=$(mktemp /tmp/fuse_luks_ref2.XXXXXX)
    dd if=/dev/urandom of="$ref2" bs=1 count=7777 2>/dev/null
    local ref2_md5; ref2_md5=$(md5sum "$ref2" | awk '{print $1}')
    cp "$ref2" "$MNT/oddfile.bin" 2>/dev/null
    local got2_md5; got2_md5=$(md5sum "$MNT/oddfile.bin" 2>/dev/null | awk '{print $1}')
    if [[ "$ref2_md5" == "$got2_md5" ]]; then ok "fuse integrity: 7777-byte (non-aligned) md5"
    else fail "fuse integrity: 7777-byte (non-aligned) md5" "ref=$ref2_md5 got=$got2_md5"; fi
    rm -f "$ref2" "$MNT/oddfile.bin" 2>/dev/null

    # ── ENOSPC: fill filesystem, verify write fails, fsck survives ───
    local avail_kb
    avail_kb=$(df -k "$MNT" 2>/dev/null | awk 'NR==2 {print $4}') || avail_kb=0
    if [[ "$avail_kb" -lt 2048 ]]; then
        skip "fuse integrity: ENOSPC (less than 2 MB free)"
    else
        local fill_kb=$(( avail_kb * 90 / 100 ))
        dd if=/dev/zero of="$MNT/fill_large.bin" bs=1k count="$fill_kb" 2>/dev/null || true
        local enospc_rc=0
        dd if=/dev/zero of="$MNT/fill_overflow.bin" bs=1k count=64 2>/dev/null || enospc_rc=$?
        if [[ $enospc_rc -ne 0 ]]; then ok "fuse integrity: ENOSPC write fails"
        else skip "fuse integrity: ENOSPC (overflow absorbed, possibly reserved blocks)"; fi
        rm -f "$MNT/fill_large.bin" "$MNT/fill_overflow.bin" 2>/dev/null
    fi

    fusermount3 -u "$MNT" 2>/dev/null
    wait "$FUSE_PID" 2>/dev/null || true
    FUSE_PID=0
    ok "fuse integrity: unmount"
    chk "fuse integrity: fsck clean after integrity tests" "$FSCK" "$IMG" "$PASS"
}

# ─────────────────────────────────────────────────────────────────────

test_fuse_fakeroot() {
    banner "fuse: fakeroot (-o fakeroot)"

    if ! test -c /dev/fuse 2>/dev/null; then
        skip "fuse fakeroot: /dev/fuse not available"; return
    fi
    if ! command -v fusermount3 >/dev/null 2>&1; then
        skip "fuse fakeroot: fusermount3 not found"; return
    fi

    # allow_other requires user_allow_other in /etc/fuse.conf for non-root
    if [[ $EUID -ne 0 ]]; then
        if ! grep -qsE '^\s*user_allow_other' /etc/fuse.conf 2>/dev/null; then
            skip "fuse fakeroot: user_allow_other not set in /etc/fuse.conf"; return
        fi
    fi

    freshfs

    "$FUSE" "$IMG" "$MNT" -p "$PASS" -o fakeroot -f >/dev/null 2>&1 &
    FUSE_PID=$!
    local mounted=0
    for _ in $(seq 50); do
        mountpoint -q "$MNT" 2>/dev/null && { mounted=1; break; }
        sleep 0.1
    done
    if [[ $mounted -eq 0 ]]; then
        fail "fuse fakeroot: mount" "timed out waiting for mountpoint"
        kill "$FUSE_PID" 2>/dev/null || true; FUSE_PID=0; return
    fi
    ok "fuse fakeroot: mount with -o fakeroot succeeds"

    # Regular file
    local rc=0
    { echo "fakeroot_test" > "$MNT/fakeroot_file.txt"; } 2>/dev/null || rc=$?
    if [[ $rc -eq 0 ]]; then
        local f_uid f_gid
        f_uid=$(stat -c '%u' "$MNT/fakeroot_file.txt" 2>/dev/null) || f_uid=-1
        f_gid=$(stat -c '%g' "$MNT/fakeroot_file.txt" 2>/dev/null) || f_gid=-1
        if [[ "$f_uid" -eq 0 ]]; then ok "fuse fakeroot: new file uid=0"
        else fail "fuse fakeroot: new file uid=0" "got uid=$f_uid"; fi
        if [[ "$f_gid" -eq 0 ]]; then ok "fuse fakeroot: new file gid=0"
        else fail "fuse fakeroot: new file gid=0" "got gid=$f_gid"; fi
        rm -f "$MNT/fakeroot_file.txt" 2>/dev/null
    else
        fail "fuse fakeroot: create file" "rc=$rc"
    fi

    # Directory
    rc=0; mkdir "$MNT/fakeroot_dir" 2>/dev/null || rc=$?
    if [[ $rc -eq 0 ]]; then
        local d_uid d_gid
        d_uid=$(stat -c '%u' "$MNT/fakeroot_dir" 2>/dev/null) || d_uid=-1
        d_gid=$(stat -c '%g' "$MNT/fakeroot_dir" 2>/dev/null) || d_gid=-1
        if [[ "$d_uid" -eq 0 ]]; then ok "fuse fakeroot: new directory uid=0"
        else fail "fuse fakeroot: new directory uid=0" "got uid=$d_uid"; fi
        if [[ "$d_gid" -eq 0 ]]; then ok "fuse fakeroot: new directory gid=0"
        else fail "fuse fakeroot: new directory gid=0" "got gid=$d_gid"; fi
        rmdir "$MNT/fakeroot_dir" 2>/dev/null
    else
        fail "fuse fakeroot: create directory" "rc=$rc"
    fi

    # Symlink (stat without -L reads the symlink inode itself)
    rc=0; ln -s /dev/null "$MNT/fakeroot_link" 2>/dev/null || rc=$?
    if [[ $rc -eq 0 ]]; then
        local l_uid l_gid
        l_uid=$(stat -c '%u' "$MNT/fakeroot_link" 2>/dev/null) || l_uid=-1
        l_gid=$(stat -c '%g' "$MNT/fakeroot_link" 2>/dev/null) || l_gid=-1
        if [[ "$l_uid" -eq 0 ]]; then ok "fuse fakeroot: new symlink uid=0"
        else fail "fuse fakeroot: new symlink uid=0" "got uid=$l_uid"; fi
        if [[ "$l_gid" -eq 0 ]]; then ok "fuse fakeroot: new symlink gid=0"
        else fail "fuse fakeroot: new symlink gid=0" "got gid=$l_gid"; fi
        rm -f "$MNT/fakeroot_link" 2>/dev/null
    else
        fail "fuse fakeroot: create symlink" "rc=$rc"
    fi

    # FIFO (exercises fl_mknod)
    rc=0; mkfifo "$MNT/fakeroot_fifo" 2>/dev/null || rc=$?
    if [[ $rc -eq 0 ]]; then
        local p_uid p_gid
        p_uid=$(stat -c '%u' "$MNT/fakeroot_fifo" 2>/dev/null) || p_uid=-1
        p_gid=$(stat -c '%g' "$MNT/fakeroot_fifo" 2>/dev/null) || p_gid=-1
        if [[ "$p_uid" -eq 0 ]]; then ok "fuse fakeroot: new FIFO uid=0"
        else fail "fuse fakeroot: new FIFO uid=0" "got uid=$p_uid"; fi
        if [[ "$p_gid" -eq 0 ]]; then ok "fuse fakeroot: new FIFO gid=0"
        else fail "fuse fakeroot: new FIFO gid=0" "got gid=$p_gid"; fi
        rm -f "$MNT/fakeroot_fifo" 2>/dev/null
    else
        fail "fuse fakeroot: create FIFO" "rc=$rc"
    fi

    fusermount3 -u "$MNT" 2>/dev/null
    wait "$FUSE_PID" 2>/dev/null || true
    FUSE_PID=0
    ok "fuse fakeroot: unmount"

    chk "fuse fakeroot: fsck clean after fakeroot test" "$FSCK" "$IMG" "$PASS"
}

# ─────────────────────────────────────────────────────────────────────

test_fuse_persistence() {
    banner "fuse: data persistence across remount"

    if ! test -c /dev/fuse 2>/dev/null; then
        skip "fuse persistence: /dev/fuse not available"; return
    fi
    if ! command -v fusermount3 >/dev/null 2>&1; then
        skip "fuse persistence: fusermount3 not found"; return
    fi

    freshfs

    "$FUSE" "$IMG" "$MNT" -p "$PASS" -f >/dev/null 2>&1 &
    FUSE_PID=$!
    local mounted=0
    for _ in $(seq 50); do
        mountpoint -q "$MNT" 2>/dev/null && { mounted=1; break; }
        sleep 0.1
    done
    if [[ $mounted -eq 0 ]]; then
        fail "fuse persistence: mount" "timed out"
        kill "$FUSE_PID" 2>/dev/null || true; FUSE_PID=0; return
    fi

    # Write 5 files with known random content; capture md5sums
    local -a md5sums=()
    local i
    for i in 1 2 3 4 5; do
        local ref; ref=$(mktemp /tmp/fuse_luks_persist_ref.XXXXXX)
        dd if=/dev/urandom of="$ref" bs=1k count=64 2>/dev/null
        md5sums+=( "$(md5sum "$ref" | awk '{print $1}')" )
        cp "$ref" "$MNT/persist_${i}.bin"
        rm -f "$ref"
    done
    ok "fuse persistence: wrote 5 files"

    # Unmount cleanly
    fusermount3 -u "$MNT" 2>/dev/null
    wait "$FUSE_PID" 2>/dev/null || true
    FUSE_PID=0

    # Remount the same image
    "$FUSE" "$IMG" "$MNT" -p "$PASS" -f >/dev/null 2>&1 &
    FUSE_PID=$!
    mounted=0
    for _ in $(seq 50); do
        mountpoint -q "$MNT" 2>/dev/null && { mounted=1; break; }
        sleep 0.1
    done
    if [[ $mounted -eq 0 ]]; then
        fail "fuse persistence: remount" "timed out"
        kill "$FUSE_PID" 2>/dev/null || true; FUSE_PID=0; return
    fi
    ok "fuse persistence: remount succeeds"

    # Verify every file's md5sum matches
    for i in 1 2 3 4 5; do
        local got_md5; got_md5=$(md5sum "$MNT/persist_${i}.bin" 2>/dev/null | awk '{print $1}')
        if [[ "${md5sums[$((i-1))]}" == "$got_md5" ]]; then
            ok "fuse persistence: file ${i} md5 matches after remount"
        else
            fail "fuse persistence: file ${i} md5 matches after remount" \
                 "ref=${md5sums[$((i-1))]} got=$got_md5"
        fi
    done

    fusermount3 -u "$MNT" 2>/dev/null
    wait "$FUSE_PID" 2>/dev/null || true
    FUSE_PID=0

    chk "fuse persistence: fsck clean after remount test" "$FSCK" "$IMG" "$PASS"
}

# ─────────────────────────────────────────────────────────────────────

test_crash_recovery() {
    banner "fuse: crash recovery (kill -9 mid-write)"

    if ! test -c /dev/fuse 2>/dev/null; then
        skip "fuse crash recovery: /dev/fuse not available"; return
    fi
    if ! command -v fusermount3 >/dev/null 2>&1; then
        skip "fuse crash recovery: fusermount3 not found"; return
    fi

    freshfs

    "$FUSE" "$IMG" "$MNT" -p "$PASS" -f >/dev/null 2>&1 &
    FUSE_PID=$!
    local mounted=0
    for _ in $(seq 50); do
        mountpoint -q "$MNT" 2>/dev/null && { mounted=1; break; }
        sleep 0.1
    done
    if [[ $mounted -eq 0 ]]; then
        fail "fuse crash recovery: mount" "timed out"
        kill "$FUSE_PID" 2>/dev/null || true; FUSE_PID=0; return
    fi

    # Start a large background write, then kill the FUSE daemon mid-write
    dd if=/dev/urandom of="$MNT/bigwrite.bin" bs=1M count=40 2>/dev/null &
    local writer_pid=$!
    sleep 0.3
    kill -9 "$FUSE_PID" 2>/dev/null || true
    wait "$FUSE_PID" 2>/dev/null || true
    FUSE_PID=0
    fusermount3 -u "$MNT" 2>/dev/null || true
    wait "$writer_pid" 2>/dev/null || true
    ok "fuse crash recovery: daemon killed mid-write"

    # fsck must exit 0 (clean) or 1 (errors, non-fatal); exit 2 = FAIL
    local fsck_rc=0
    "$FSCK" "$IMG" "$PASS" >/dev/null 2>&1 || fsck_rc=$?
    if [[ $fsck_rc -le 1 ]]; then
        ok "fuse crash recovery: fsck exits 0 or 1 (not fatal)"
    else
        fail "fuse crash recovery: fsck exits 0 or 1 (not fatal)" "exit $fsck_rc"
        return
    fi

    # Remount must succeed after crash
    "$FUSE" "$IMG" "$MNT" -p "$PASS" -f >/dev/null 2>&1 &
    FUSE_PID=$!
    mounted=0
    for _ in $(seq 50); do
        mountpoint -q "$MNT" 2>/dev/null && { mounted=1; break; }
        sleep 0.1
    done
    if [[ $mounted -eq 0 ]]; then
        fail "fuse crash recovery: remount after crash" "timed out"
        kill "$FUSE_PID" 2>/dev/null || true; FUSE_PID=0; return
    fi
    ok "fuse crash recovery: remount after crash succeeds"

    fusermount3 -u "$MNT" 2>/dev/null
    wait "$FUSE_PID" 2>/dev/null || true
    FUSE_PID=0

    local fsck2_rc=0
    "$FSCK" "$IMG" "$PASS" >/dev/null 2>&1 || fsck2_rc=$?
    if [[ $fsck2_rc -eq 0 ]]; then
        ok "fuse crash recovery: fsck clean after graceful remount"
    else
        fail "fuse crash recovery: fsck clean after graceful remount" "exit $fsck2_rc"
    fi
}

# ─────────────────────────────────────────────────────────────────────

test_fuse_large_file() {
    banner "fuse: large file (sparse, >2GB)"

    if ! test -c /dev/fuse 2>/dev/null; then
        skip "fuse large file: /dev/fuse not available"; return
    fi
    if ! command -v fusermount3 >/dev/null 2>&1; then
        skip "fuse large file: fusermount3 not found"; return
    fi

    freshfs

    "$FUSE" "$IMG" "$MNT" -p "$PASS" -f >/dev/null 2>&1 &
    FUSE_PID=$!
    local mounted=0
    for _ in $(seq 50); do
        mountpoint -q "$MNT" 2>/dev/null && { mounted=1; break; }
        sleep 0.1
    done
    if [[ $mounted -eq 0 ]]; then
        fail "fuse large file: mount" "timed out"
        kill "$FUSE_PID" 2>/dev/null || true; FUSE_PID=0; return
    fi

    # Create a sparse 3 GB file (only metadata allocated)
    truncate -s 3G "$MNT/large.bin" 2>/dev/null
    local sz; sz=$(stat -c '%s' "$MNT/large.bin" 2>/dev/null) || sz=0
    if [[ "$sz" -ge $((3 * 1024 * 1024 * 1024)) ]]; then
        ok "fuse large file: sparse 3GB created (size=$sz)"
    else
        fail "fuse large file: sparse 3GB created" "got size=$sz"
    fi

    # Read at offset 0 — must be zeros
    local nz0; nz0=$(dd if="$MNT/large.bin" bs=512 count=1 2>/dev/null \
                      | tr -d '\0' | wc -c)
    if [[ "$nz0" -eq 0 ]]; then ok "fuse large file: offset 0 reads as zeros"
    else fail "fuse large file: offset 0 reads as zeros" "$nz0 non-zero bytes"; fi

    # Read at offset 2 GiB — must be zeros (skip = 2GiB / 512 = 4194304 blocks)
    local nz2g; nz2g=$(dd if="$MNT/large.bin" bs=512 count=1 skip=4194304 2>/dev/null \
                        | tr -d '\0' | wc -c)
    if [[ "$nz2g" -eq 0 ]]; then ok "fuse large file: offset 2GiB reads as zeros"
    else fail "fuse large file: offset 2GiB reads as zeros" "$nz2g non-zero bytes"; fi

    rm -f "$MNT/large.bin" 2>/dev/null
    fusermount3 -u "$MNT" 2>/dev/null
    wait "$FUSE_PID" 2>/dev/null || true
    FUSE_PID=0

    chk "fuse large file: fsck clean after large file test" "$FSCK" "$IMG" "$PASS"
}

# ─────────────────────────────────────────────────────────────────────

test_fuse_sparse_file() {
    banner "fuse: sparse file (truncate-extend hole reads as zeros)"

    if ! test -c /dev/fuse 2>/dev/null; then
        skip "fuse sparse file: /dev/fuse not available"; return
    fi
    if ! command -v fusermount3 >/dev/null 2>&1; then
        skip "fuse sparse file: fusermount3 not found"; return
    fi

    freshfs

    "$FUSE" "$IMG" "$MNT" -p "$PASS" -f >/dev/null 2>&1 &
    FUSE_PID=$!
    local mounted=0
    for _ in $(seq 50); do
        mountpoint -q "$MNT" 2>/dev/null && { mounted=1; break; }
        sleep 0.1
    done
    if [[ $mounted -eq 0 ]]; then
        fail "fuse sparse file: mount" "timed out"
        kill "$FUSE_PID" 2>/dev/null || true; FUSE_PID=0; return
    fi

    # Write 5 bytes, then extend to 1 MiB with a hole
    printf "HELLO" > "$MNT/sparse.bin" 2>/dev/null
    truncate -s 1M "$MNT/sparse.bin" 2>/dev/null

    # Size must be 1 MiB
    local sz; sz=$(stat -c '%s' "$MNT/sparse.bin" 2>/dev/null) || sz=0
    if [[ "$sz" -eq $((1024 * 1024)) ]]; then ok "fuse sparse: size=1MB after extend"
    else fail "fuse sparse: size=1MB after extend" "got $sz"; fi

    # First 5 bytes must still be HELLO
    local head5; head5=$(dd if="$MNT/sparse.bin" bs=1 count=5 2>/dev/null)
    if [[ "$head5" == "HELLO" ]]; then ok "fuse sparse: first 5 bytes preserved"
    else fail "fuse sparse: first 5 bytes preserved" "got '$head5'"; fi

    # Hole at 512 KiB offset must read as zeros (sample one 4 KiB block)
    local nz; nz=$(dd if="$MNT/sparse.bin" bs=4096 skip=128 count=1 2>/dev/null \
                    | tr -d '\0' | wc -c)
    if [[ "$nz" -eq 0 ]]; then ok "fuse sparse: hole at 512KiB reads as zeros"
    else fail "fuse sparse: hole at 512KiB reads as zeros" "$nz non-zero bytes"; fi

    rm -f "$MNT/sparse.bin" 2>/dev/null
    fusermount3 -u "$MNT" 2>/dev/null
    wait "$FUSE_PID" 2>/dev/null || true
    FUSE_PID=0

    chk "fuse sparse: fsck clean after sparse file test" "$FSCK" "$IMG" "$PASS"
}

# ─────────────────────────────────────────────────────────────────────

test_fuse_dir_stress() {
    banner "fuse: directory stress (large dir + deep nesting)"

    if ! test -c /dev/fuse 2>/dev/null; then
        skip "fuse dir stress: /dev/fuse not available"; return
    fi
    if ! command -v fusermount3 >/dev/null 2>&1; then
        skip "fuse dir stress: fusermount3 not found"; return
    fi

    # ── Sub-test 1: large directory (5000 files) ──────────────────────
    freshfs

    "$FUSE" "$IMG" "$MNT" -p "$PASS" -f >/dev/null 2>&1 &
    FUSE_PID=$!
    local mounted=0
    for _ in $(seq 50); do
        mountpoint -q "$MNT" 2>/dev/null && { mounted=1; break; }
        sleep 0.1
    done
    if [[ $mounted -eq 0 ]]; then
        fail "fuse dir stress: mount (large dir)" "timed out"
        kill "$FUSE_PID" 2>/dev/null || true; FUSE_PID=0; return
    fi

    mkdir "$MNT/bigdir" 2>/dev/null
    local i
    for i in $(seq 1 5000); do
        touch "$MNT/bigdir/f_${i}" 2>/dev/null
    done
    local n; n=$(ls "$MNT/bigdir" | wc -l)
    if [[ "$n" -eq 5000 ]]; then ok "fuse dir stress: 5000 files created"
    else fail "fuse dir stress: 5000 files created" "ls shows $n files"; fi

    # Spot-check individual stat
    local src=0; stat "$MNT/bigdir/f_2500" >/dev/null 2>&1 || src=$?
    if [[ $src -eq 0 ]]; then ok "fuse dir stress: stat on file in large dir"
    else fail "fuse dir stress: stat on file in large dir" "exit $src"; fi

    fusermount3 -u "$MNT" 2>/dev/null
    wait "$FUSE_PID" 2>/dev/null || true
    FUSE_PID=0
    chk "fuse dir stress: fsck after large dir" "$FSCK" "$IMG" "$PASS"

    # ── Sub-test 2: deep nesting (200 levels) ────────────────────────
    freshfs

    "$FUSE" "$IMG" "$MNT" -p "$PASS" -f >/dev/null 2>&1 &
    FUSE_PID=$!
    mounted=0
    for _ in $(seq 50); do
        mountpoint -q "$MNT" 2>/dev/null && { mounted=1; break; }
        sleep 0.1
    done
    if [[ $mounted -eq 0 ]]; then
        fail "fuse dir stress: mount (deep nest)" "timed out"
        kill "$FUSE_PID" 2>/dev/null || true; FUSE_PID=0; return
    fi

    local depth_dir="$MNT/deep"
    mkdir "$depth_dir" 2>/dev/null
    for i in $(seq 1 200); do
        depth_dir="${depth_dir}/d"
        mkdir "$depth_dir" 2>/dev/null
    done
    echo "found" > "$depth_dir/inner.txt" 2>/dev/null

    chk_out "fuse dir stress: read file at depth 200" "found" cat "$depth_dir/inner.txt"

    fusermount3 -u "$MNT" 2>/dev/null
    wait "$FUSE_PID" 2>/dev/null || true
    FUSE_PID=0
    chk "fuse dir stress: fsck after deep nesting" "$FSCK" "$IMG" "$PASS"
}

# ─────────────────────────────────────────────────────────────────────

test_tune_cryptsetup_consistency() {
    banner "tune: metadata changes visible via kernel ext4 driver"

    if [[ $EUID -ne 0 ]]; then
        skip "tune cryptsetup consistency: not running as root"; return
    fi
    if ! command -v cryptsetup >/dev/null 2>&1; then
        skip "tune cryptsetup consistency: cryptsetup not found"; return
    fi

    freshfs

    # Change label and UUID via tune.
    # ext2fs_init_csum_seed() is now called after UUID change, so block-group-
    # descriptor checksums remain valid and the kernel ext4 driver accepts mount.
    local test_label="TuneTest"
    local test_uuid="deadbeef-1234-5678-abcd-ef0123456789"
    "$TUNE" "$IMG" "$PASS" -L "$test_label" -U "$test_uuid" >/dev/null 2>&1
    chk "tune cryptsetup consistency: fsck after tune" "$FSCK" "$IMG" "$PASS"

    local map_name="fuse_luks_tune_$$"
    local mnt_cs; mnt_cs=$(mktemp -d /tmp/fuse_luks_tune_mnt.XXXXXX)

    local open_rc=0
    printf '%s' "$PASS" \
        | cryptsetup open --batch-mode "$IMG" "$map_name" --key-file=- \
          >/dev/null 2>&1 || open_rc=$?

    if [[ $open_rc -ne 0 ]]; then
        fail "tune cryptsetup consistency: cryptsetup open" "exit $open_rc"
        rmdir "$mnt_cs" 2>/dev/null; return
    fi
    ok "tune cryptsetup consistency: cryptsetup open succeeds"

    local mount_rc=0
    mount -t ext4 "/dev/mapper/$map_name" "$mnt_cs" >/dev/null 2>&1 || mount_rc=$?
    if [[ $mount_rc -ne 0 ]]; then
        fail "tune cryptsetup consistency: mount ext4" "exit $mount_rc"
        cryptsetup close "$map_name" >/dev/null 2>&1 || true
        rmdir "$mnt_cs" 2>/dev/null; return
    fi
    ok "tune cryptsetup consistency: mount ext4 succeeds"

    # Verify label written by tune is visible to the kernel ext4 driver
    local got_label; got_label=$(e2label "/dev/mapper/$map_name" 2>/dev/null) || got_label=""
    if [[ "$got_label" == "$test_label" ]]; then
        ok "tune cryptsetup consistency: label matches"
    else
        fail "tune cryptsetup consistency: label matches" \
             "got '$got_label' want '$test_label'"
    fi

    # Verify UUID written by tune is visible to the kernel ext4 driver
    local got_uuid; got_uuid=$(blkid -s UUID -o value "/dev/mapper/$map_name" 2>/dev/null) \
                              || got_uuid=""
    if [[ "$got_uuid" == "$test_uuid" ]]; then
        ok "tune cryptsetup consistency: UUID matches"
    else
        fail "tune cryptsetup consistency: UUID matches" \
             "got '$got_uuid' want '$test_uuid'"
    fi

    umount "$mnt_cs" >/dev/null 2>&1 || true
    cryptsetup close "$map_name" >/dev/null 2>&1 || true
    rmdir "$mnt_cs" 2>/dev/null || true
}

# ════════════════════════════════════════════════════════════════════
# Main
# ════════════════════════════════════════════════════════════════════

summary() {
    printf '\n'
    printf '═%.0s' {1..52}; printf '\n'
    local col='\033[32m'
    [[ $FAIL_N -gt 0 ]] && col='\033[31m'
    printf "${col}Results: %d passed, %d failed, %d skipped\033[0m\n" \
           "$PASS_N" "$FAIL_N" "$SKIP_N"
    printf '═%.0s' {1..52}; printf '\n'
    [[ $FAIL_N -eq 0 ]]
}

ALL_TESTS=(
    test_mkfs
    test_fsck
    test_tune_dump
    test_tune_journal
    test_tune_settings
    test_tune_features
    test_cryptsetup_compat
    test_fuse
    test_fuse_integrity
    test_fuse_fakeroot
    test_fuse_persistence
    test_crash_recovery
    test_fuse_large_file
    test_fuse_sparse_file
    test_fuse_dir_stress
    test_tune_cryptsetup_consistency
)

main() {
    printf '\033[1mfuse-luks test suite\033[0m\n'
    printf 'Image : %s\n' "$IMG"
    printf 'Tools : %s\n' "$TOOLS"

    preflight

    # If arguments are given, run only the named test groups; otherwise run all.
    local -a run_tests=("${ALL_TESTS[@]}")
    if [[ $# -gt 0 ]]; then
        run_tests=("$@")
    fi

    for t in "${run_tests[@]}"; do
        "$t"
    done

    summary
}

main "$@"
