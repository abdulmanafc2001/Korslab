project('sds-dataplane', 'c',
  version : '0.0.1',
  default_options : ['c_std=c11', 'warning_level=2', 'werror=true', 'buildtype=debugoptimized'])

add_project_arguments('-D_GNU_SOURCE', language : 'c')

# SPDK is built as shared libraries. --no-as-needed keeps modules whose only
# entry points are constructors (bdev modules, subsystems) in the link.
spdk = [
  dependency('spdk_event'),
  dependency('spdk_event_bdev'),
  dependency('spdk_bdev_malloc'),
  dependency('spdk_env_dpdk'),
  dependency('spdk_syslibs'),
]
spdk_libdir = run_command('pkg-config', '--variable=libdir', 'spdk_event', check : true).stdout().strip()
dpdk_libdir = run_command('pkg-config', '--variable=libdir', 'libdpdk', check : false).stdout().strip()

executable('sds_smoke', 'app/sds_smoke.c',
  include_directories : include_directories('include'),
  dependencies : spdk,
  link_args : ['-Wl,--no-as-needed'],
  build_rpath : ':'.join([spdk_libdir, dpdk_libdir]))
