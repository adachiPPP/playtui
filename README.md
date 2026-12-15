# playtui

meow mrrp mreow mrow :3 a terminal music player with cover art, cava bars, and word-by-word lyrics.

## runtime deps (meow)

- `playerctl` — mrrp, talks to the music player over mpris
- `chafa` — mreow, turns cover art into terminal pixels
- `curl` — mrow, fetches lyrics from lrc.red, lrclib, and kugou
- `cava` — meow, draws the dancing bars
- `zlib` — mrrp, unpacks kugou krc word timings

## build deps (mrrp)

- a c compiler, like `gcc` — meow
- `make` — mreow, for the simple build
- `meson` and `ninja` — mrow, for the fancy build
- `pkgconf` / `pkg-config` — :3, helps meson find zlib
- `zlib-static` — meow, for static builds on arch

## build with make (meow)

```sh
make
./playtui
```

install it with:

```sh
make install
```

## build statically with make (meow)

```sh
make static
./playtui
```

install the static build with:

```sh
doas make static install
```

## build with meson + ninja (mrrp)

```sh
meson setup build
(cd build && meson compile)
./build/playtui
```

install it with:

```sh
(cd build && meson install)
```

build it statically instead with:

```sh
meson setup build -Dstatic=true
(cd build && meson compile)
```

## arch linux package (mrow)

the pkgbuild uses meson + ninja, meow:

```sh
makepkg -si
```

build the static package instead with:

```sh
playtui_static=1 makepkg -si
```

## license (mrow)

meow, playtui uses the apache license, version 2.0 in the license file, mrrp. it's permissive and not gpl, and redistributors gotta keep the playtui credit notice, no matter what :3
