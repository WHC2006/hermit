# lazybox — the shell bundled with the Windows build

`lazybox.exe` is the multi-call shell and applet set that `run_shell` uses on
Windows. It replaces busybox-w32 (GPLv2) with a MIT-licensed binary of the same
shape: `lazybox sh -c "…"`, POSIX syntax, and the applets an agent turn actually
reaches for.

It is built with lazybox's **full profile** — 446 registered names, the same
preset upstream's `make check` runs — so the Windows shell is not a cut-down
subset. That covers text handling (`cat`, `head`, `tail`, `wc`, `sort`, `uniq`,
`cut`, `tr`, `sed`, `awk`, `diff`), search (`grep`, `find`, `xargs`, `which`),
files (`cp`, `mv`, `rm`, `mkdir`, `ln`, `stat`, `readlink`, `realpath`,
`mktemp`), archives (`tar`, `gzip`, `gunzip`, `zcat`, `cpio`), hashing
(`sha256sum`, `md5sum`), processes (`ps`, `kill`, `pgrep`, `pkill`, `timeout`,
`nohup`, `nice`), environment (`env`, `id`, `whoami`, `uname`, `date`,
`hostname`, `printenv`), disks (`dd`, `df`, `du`, `blkid`) and network
(`wget`, `nc`, `ping`) — plus a working `sh`.

`awk` is a practical subset (no arrays, user functions or `getline`); `tar -z`
and `gzip` use the bundled DEFLATE codec, which reads and writes GNU gzip
streams.

Source: https://github.com/WHC2006/lazybox (MIT, see `LICENSE.lazybox`).
Pinned in `scripts/build_third_party_mingw.sh` by commit
`2fcb9c8` (shell expansion / redirection / compound-command boundary fixes).

```bash
# rebuild the binary this directory ships
git clone https://github.com/WHC2006/lazybox.git third_party/lazybox-src
make -C third_party/lazybox-src PROFILE=full windows   # WIN_CC=… for another mingw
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

On Unix nothing changes for `run_shell`: it prefers `CST_SHELL`, then
`<exe_dir>/busybox`, then `$PREFIX/bin/sh` (Termux), then `/bin/sh`.

### Interactive PTY (WebUI / Android WebView)

The WebView terminal (`POST /api/pty/open`) is a **real PTY**: Hermit owns the
master (`posix_openpt` / Android `/dev/ptmx`, or Windows **ConPTY**). The slave
runs a **spawned** shell — preferably `lazybox sh` beside the executable or on
`PATH` (`CST_PTY_SHELL` overrides). This path does **not** call
`lb_shell_run_fds`; job control stays with a real tty slave.

Ship `lazybox` / `lazybox.exe` next to the Hermit binary (Windows release
already does) so the terminal picks it up before falling back to the system
shell.
