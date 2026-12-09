project('parawall', ['c', 'cpp'],
  version: '1.1.0',
  license: 'MIT',
  meson_version: '>=0.60.0',
  default_options: ['cpp_std=c++20', 'warning_level=2', 'buildtype=release'])

fs = import('fs')

wl_client = dependency('wayland-client')
wl_egl    = dependency('wayland-egl')
egl       = dependency('egl')
gles      = dependency('glesv2')
wl_protos = dependency('wayland-protocols')
scanner   = find_program('wayland-scanner', native: true)

# Generate client code for the protocols we use.
# layer-shell references xdg_popup, so xdg-shell is needed as well.
protodir = wl_protos.get_variable('pkgdatadir')
protocols = [
  protodir / 'stable' / 'xdg-shell' / 'xdg-shell.xml',
  'protocol' / 'wlr-layer-shell-unstable-v1.xml',
]

proto_src = []
foreach p : protocols
  name = fs.stem(p)
  proto_src += custom_target(name + '-client-header',
    input: p, output: name + '-client-protocol.h',
    command: [scanner, 'client-header', '@INPUT@', '@OUTPUT@'])
  proto_src += custom_target(name + '-code',
    input: p, output: name + '-protocol.c',
    command: [scanner, 'private-code', '@INPUT@', '@OUTPUT@'])
endforeach

stb_inc = include_directories('third_party', is_system: true)
stb_lib = static_library('stbimage', 'src/stb_image_impl.cpp',
  include_directories: stb_inc,
  override_options: ['warning_level=0'])

executable('parawall',
  ['src/main.cpp'] + proto_src,
  include_directories: stb_inc,
  link_with: stb_lib,
  dependencies: [wl_client, wl_egl, egl, gles],
  cpp_args: ['-DPARAWALL_VERSION="@0@"'.format(meson.project_version())],
  install: true)

install_data('scripts/parawall-run',
  install_dir: get_option('bindir'),
  install_mode: 'rwxr-xr-x')

install_data('config.example.toml',
  install_dir: get_option('datadir') / 'parawall')

install_data('LICENSE', 'third_party/LICENSES.md',
  install_dir: get_option('datadir') / 'licenses' / 'parawall')
