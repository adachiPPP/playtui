project('playtui', 'c',
  version: '0.1.0',
  license: 'Apache-2.0',
  default_options: [
    'c_std=c11',
    'warning_level=2',
    'buildtype=release',
  ])

cc = meson.get_compiler('c')

m_dep = cc.find_library('m', required: false)
threads_dep = dependency('threads')
zlib_dep = dependency('zlib')

executable('playtui', 'playtui.c',
  dependencies: [m_dep, threads_dep, zlib_dep],
  install: true)

install_data(['LICENSE', 'NOTICE'],
  install_dir: get_option('datadir') / 'licenses' / 'playtui')
