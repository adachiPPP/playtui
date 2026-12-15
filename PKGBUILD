pkgname=playtui
pkgver=0.1.0
pkgrel=3
pkgdesc='terminal media player tui with kitty cover art and cava visualizer'
arch=('x86_64')
url='https://kyonlinux.adachip.dev/'
license=('Apache-2.0')
depends=('playerctl' 'chafa' 'curl' 'cava' 'zlib')
makedepends=('gcc' 'meson' 'ninja')
source=('playtui.c' 'meson.build' 'LICENSE' 'NOTICE')
sha256sums=('SKIP' 'SKIP' 'SKIP' 'SKIP')

build() {
  meson setup build --prefix=/usr --buildtype=release
  meson compile -C build
}

package() {
  meson install -C build --destdir "$pkgdir"
}
