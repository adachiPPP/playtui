pkgname=playtui
pkgver=0.1.0
pkgrel=4
pkgdesc='terminal media player tui with kitty cover art and cava visualizer'
arch=('x86_64')
url='https://kyonlinux.adachip.dev/'
license=('Apache-2.0')
depends=('playerctl' 'chafa' 'curl' 'cava' 'zlib')
makedepends=('gcc' 'meson' 'ninja')
_static=false
if [[ ${playtui_static:-false} == 1 || ${playtui_static:-false} == true ]]; then
  _static=true
  makedepends+=('zlib-static')
fi
source=('playtui.c' 'meson.build' 'meson_options.txt' 'LICENSE' 'NOTICE')
sha256sums=('SKIP' 'SKIP' 'SKIP' 'SKIP' 'SKIP')

build() {
  meson setup build --prefix=/usr --buildtype=release -Dstatic="$_static"
  meson compile -C build
}

package() {
  meson install -C build --destdir "$pkgdir"
}
