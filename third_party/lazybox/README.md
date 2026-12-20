# lazybox — embedded shell for Hermit

Upstream: https://github.com/WHC2006/lazybox (MIT, see `LICENSE.lazybox`).

Hermit **statically links** `liblazybox*.a` when built with `CST_EMBED_LAZYBOX=1`
(auto-on when `third_party/lazybox-src/liblazybox.a` exists). Interactive PTY
still uses a **real tty slave**; the slave process is the same `hermit`
binary via `hermit --lazybox-sh` → `lb_dispatch_main`. Sidecar `lazybox.exe`
is optional for older installs.

```bash
scripts/build_lazybox_embed.sh host
make hermit   # CST_EMBED_LAZYBOX=auto picks up the archive
```

Release packaging always builds the archive (`linux-*` musl, `mingw`,
`android-*`). The embed dispatch API is applied from
`0001-Expose-embed-dispatch-API-for-single-file-hosts.patch` on top of
`LAZYBOX_REV` until that commit lands on
https://github.com/WHC2006/lazybox.

Windows still builds `lazybox.exe` as a sidecar fallback for the NSIS
installer; `hermit.exe` itself links `liblazybox-win.a`.
