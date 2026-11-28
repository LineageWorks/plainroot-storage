project(
  'plainroot-storage', ['c', 'cpp'],
  version: '0.1.0',
  license: 'LGPL-3.0-or-later',
  license_files: ['LICENSE', 'COPYING'],
  meson_version: '>= 1.3.0',
  default_options: [
    'warning_level=3',
    'c_std=c11',
    'cpp_std=c++23',
    'default_library=shared',
  ],
)

udev_dep = dependency('libudev', method: 'pkg-config')
mount_dep = dependency('mount', method: 'pkg-config')
threads_dep = dependency('threads')
systemd_dep = dependency('libsystemd', method: 'pkg-config')
public_inc = include_directories('include')

storage_library = library(
  'plainroot-storage',
  'src/storage.cpp',
  include_directories: [public_inc, include_directories('src')],
  dependencies: [udev_dep, mount_dep, threads_dep],
  cpp_args: ['-DPLAINROOT_STORAGE_BUILD', '-fvisibility-inlines-hidden'],
  gnu_symbol_visibility: 'hidden',
  version: meson.project_version(),
  soversion: '0',
  link_args: ['-Wl,--version-script=' +
    (meson.current_source_dir() / 'plainroot-storage.map')],
  link_depends: files('plainroot-storage.map'),
  install: true,
)

install_headers(
  'include/plainroot/storage/export.h',
  'include/plainroot/storage/storage.h',
  subdir: 'plainroot/storage',
)

install_headers(
  'include/plainroot/storage/client_export.h',
  'include/plainroot/storage/client.h',
  subdir: 'plainroot/storage',
)

install_headers(
  'include/plainroot/storage/network_client_export.h',
  'include/plainroot/storage/network_client.h',
  subdir: 'plainroot/storage',
)

pkg = import('pkgconfig')
pkg.generate(
  storage_library,
  name: 'plainroot-storage',
  description: 'Read-only device, filesystem, and mount catalog for PlainrootDE',
  version: meson.project_version(),
  subdirs: '.',
  requires_private: [udev_dep, mount_dep],
)

storage_client_library = shared_library(
  'plainroot-storage-client',
  'src/storage_client.cpp',
  include_directories: public_inc,
  dependencies: systemd_dep,
  cpp_args: ['-DPLAINROOT_STORAGE_CLIENT_BUILD', '-fvisibility-inlines-hidden'],
  gnu_symbol_visibility: 'hidden',
  version: meson.project_version(),
  soversion: '0',
  link_args: ['-Wl,--version-script=' +
    (meson.current_source_dir() / 'plainroot-storage-client.map')],
  link_depends: files('plainroot-storage-client.map'),
  install: true,
)

storage_network_client_library = shared_library(
  'plainroot-storage-network-client',
  'src/network_client.cpp',
  include_directories: public_inc,
  dependencies: systemd_dep,
  cpp_args: ['-DPLAINROOT_STORAGE_NETWORK_CLIENT_BUILD',
             '-fvisibility-inlines-hidden'],
  gnu_symbol_visibility: 'hidden',
  version: meson.project_version(),
  soversion: '0',
  link_args: ['-Wl,--version-script=' +
    (meson.current_source_dir() / 'plainroot-storage-network-client.map')],
  link_depends: files('plainroot-storage-network-client.map'),
  install: true,
)

pkg.generate(
  storage_network_client_library,
  name: 'plainroot-storage-network-client',
  description: 'Asynchronous sd-bus client for user network mounts',
  version: meson.project_version(),
  subdirs: '.',
  requires: ['plainroot-storage >= 0.1.0'],
  requires_private: [systemd_dep],
)

pkg.generate(
  storage_client_library,
  name: 'plainroot-storage-client',
  description: 'Asynchronous sd-bus client for Plainroot storage snapshots',
  version: meson.project_version(),
  subdirs: '.',
  requires_private: ['plainroot-storage >= 0.1.0', systemd_dep],
)

storage_client_tests = executable(
  'plainroot-storage-client-tests',
  'tests/storage_client_test.cpp',
  include_directories: public_inc,
  dependencies: systemd_dep,
  link_with: storage_client_library,
  build_by_default: get_option('build_tests'),
)
test(
  'Storage client receives snapshots and operation events',
  find_program('bash'),
  args: [files('tests/run_storage_client_test.sh'),
         storage_client_tests],
  timeout: 15,
)

storage_network_client_tests = executable(
  'plainroot-storage-network-client-tests',
  'tests/network_client_test.cpp',
  include_directories: public_inc,
  dependencies: systemd_dep,
  link_with: storage_network_client_library,
  build_by_default: get_option('build_tests'),
)
test(
  'Network storage client receives operations and mount events',
  find_program('bash'),
  args: [files('tests/run_storage_client_test.sh'),
         storage_network_client_tests],
  timeout: 20,
)

executable(
  'plainroot-storage-inspect',
  'src/storage_inspect.cpp',
  include_directories: public_inc,
  link_with: storage_library,
  dependencies: threads_dep,
  install: true,
)

storage_catalog_mount_watch_tests = executable(
  'plainroot-storage-catalog-mount-watch-tests',
  'tests/catalog_mount_watch_test.cpp',
  include_directories: public_inc,
  link_with: storage_library,
  build_by_default: get_option('build_tests'),
)
test(
  'Storage catalog observes private mount addition and removal',
  find_program('bash'),
  args: [files('tests/run_catalog_mount_watch_test.sh'),
         storage_catalog_mount_watch_tests],
  timeout: 30,
)

storage_device_event_tests = executable(
  'plainroot-storage-device-event-tests',
  'tests/device_events_test.cpp',
  include_directories: [public_inc, include_directories('src')],
  link_with: storage_library,
  build_by_default: get_option('build_tests'),
)
test('Storage catalog device event identity handling', storage_device_event_tests)
