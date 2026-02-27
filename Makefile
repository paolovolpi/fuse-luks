CC      = gcc
CFLAGS  = -Wall -Wextra -O2 -g \
          $(shell pkg-config --cflags fuse3) \
          $(shell pkg-config --cflags ext2fs) \
          $(shell pkg-config --cflags libcryptsetup) \
          $(shell pkg-config --cflags libcrypto) \
          -DFUSE_USE_VERSION=35
LDFLAGS = $(shell pkg-config --libs fuse3) \
          $(shell pkg-config --libs ext2fs) \
          $(shell pkg-config --libs libcryptsetup) \
          $(shell pkg-config --libs libcrypto) \
          -lpthread

# Shared link flags for the non-FUSE tools (fsck, mkfs, tune)
TOOL_LDFLAGS = $(shell pkg-config --libs fuse3) \
               $(shell pkg-config --libs ext2fs) \
               $(shell pkg-config --libs libcryptsetup) \
               $(shell pkg-config --libs libcrypto) \
               -lcom_err -luuid -lpthread

TARGET  = fuse-luks
CHECK   = fuse-luks-fsck
MKFS    = fuse-luks-mkfs
TUNE    = fuse-luks-tune

SRCDIR  = src

# Shared object files (no FUSE-only code)
SHARED_SRCS = $(SRCDIR)/luks.c \
              $(SRCDIR)/ext2.c \
              $(SRCDIR)/util.c \
              $(SRCDIR)/cleanup.c \
              $(SRCDIR)/crypto_io.c

SRCS        = $(SRCDIR)/main.c $(SRCDIR)/fuse_ops.c $(SHARED_SRCS)
OBJS        = $(SRCS:.c=.o)

CHECK_SRCS  = $(SRCDIR)/check.c $(SHARED_SRCS)
CHECK_OBJS  = $(CHECK_SRCS:.c=.o)

MKFS_SRCS   = $(SRCDIR)/mkfs.c $(SHARED_SRCS)
MKFS_OBJS   = $(MKFS_SRCS:.c=.o)

TUNE_SRCS   = $(SRCDIR)/tune.c $(SHARED_SRCS)
TUNE_OBJS   = $(TUNE_SRCS:.c=.o)

all: $(TARGET) $(CHECK) $(MKFS) $(TUNE)

$(TARGET): $(OBJS)
	$(CC) -o $@ $^ $(LDFLAGS)

$(CHECK): $(CHECK_OBJS)
	$(CC) -o $@ $^ $(TOOL_LDFLAGS)

$(MKFS): $(MKFS_OBJS)
	$(CC) -o $@ $^ $(TOOL_LDFLAGS)

$(TUNE): $(TUNE_OBJS)
	$(CC) -o $@ $^ $(TOOL_LDFLAGS)

$(SRCDIR)/%.o: $(SRCDIR)/%.c
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -f $(OBJS) $(CHECK_OBJS) $(MKFS_OBJS) $(TUNE_OBJS) \
	      $(TARGET) $(CHECK) $(MKFS) $(TUNE)

test: all
	@tests/run_tests.sh

.PHONY: all clean test
