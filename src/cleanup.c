/* Signal handling removed — fuse-luks relies on libfuse's built-in
 * SIGINT/SIGTERM handlers, which call fuse_session_exit() for a clean
 * shutdown through fl_destroy() → ext2_close() → ext2fs_flush(). */
