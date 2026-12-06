# Builds virtdisk_shim64.dll, ni-wine's virtdisk.dll for the NTK daemon (README.md).
# Needs a 64-bit mingw-w64 cross compiler (Arch: mingw-w64-gcc; Debian:
# gcc-mingw-w64-x86-64; Fedora: mingw64-gcc; Nix: pkgsCross.mingwW64, see
# flake.nix). No CRT is linked: the DLL imports kernel32 and user32 only.

CC = x86_64-w64-mingw32-gcc
# Not CFLAGS: the DLL has no CRT, so the host's flags (makepkg exports LTO,
# stack protection, fortify) must not reach it.
SHIM_CFLAGS = -O2 -Wall -Wextra -fno-builtin -ffreestanding -fno-stack-protector \
    -fno-asynchronous-unwind-tables -fno-tree-loop-distribute-patterns -fno-lto
DATADIR = ../src/ni_wine/data

all: virtdisk_shim64.dll

virtdisk_shim64.dll: virtdisk_shim.c virtdisk.def
	$(CC) $(SHIM_CFLAGS) -shared -nostdlib -nostartfiles -Wl,--entry,DllMain \
	    -o $@ virtdisk.def virtdisk_shim.c -lkernel32 -luser32 -lgcc

install: all
	install -m644 virtdisk_shim64.dll $(DATADIR)

clean:
	rm -f virtdisk_shim64.dll

.PHONY: all install clean
