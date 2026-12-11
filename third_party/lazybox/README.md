# lazybox — the shell bundled with the Windows build

`lazybox.exe` is the multi-call shell and applet set that `run_shell` uses on
Windows. It replaces busybox-w32 (GPLv2) with a MIT-licensed binary of the
same shape: `lazybox sh -c "…"`, POSIX syntax, and the applets an agent turn
usually reaches for (`ls`, `cat`, `grep`, `sed`, `find`, `xargs`, `head`,
`tail`, `wc`, `sort`, `uniq`, `cut`, `tr`, `cp`, `mv`, `rm`, `mkdir`,
`touch`, `env`, `which`, `dirname`, `basename`, `sha256sum`, `md5sum`,
`printf`, `seq`, `tee`, `sleep`, `true`, `false`, `yes`, `date`, `uname`,
`expr`, `time`, `diff`, `awk`, `tar`, `gzip`).

`awk` is a practical subset (no arrays, user functions or `getline`); `tar -z`
and `gzip` use the bundled DEFLATE codec, which reads and writes GNU gzip
streams.

Source: https://github.com/WHC2006/lazybox (MIT, see `LICENSE.lazybox`).

```bash
# rebuild the binary this directory ships
git clone https://github.com/WHC2006/lazybox.git third_party/lazybox-src
make -C third_party/lazybox-src windows        # WIN_CC=… for another mingw
cp third_party/lazybox-src/lazybox.exe third_party/lazybox/
```

or, what CI does:

```bash
./scripts/build_third_party_mingw.sh lazybox
# → third_party/lazybox/lazybox.exe
```

Ship it next to `hermit.exe`. `src/os_compat.c` looks for `lazybox.exe` in the
executable's directory first, keeps `busybox.exe` as a fallback for older
installs, and then falls back to `lazybox.exe` on `PATH`.

On Unix nothing changes: `run_shell` prefers `CST_SHELL`, then `<exe_dir>/busybox`,
then `$PREFIX/bin/sh` (Termux), then `/bin/sh`.
