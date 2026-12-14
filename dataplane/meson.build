project('sds-dataplane', 'c',
  version : '0.0.1',
  default_options : ['c_std=c11', 'warning_level=2', 'werror=true', 'buildtype=debugoptimized'])

add_project_arguments('-D_GNU_SOURCE', language : 'c')
# RPATH (not RUNPATH) so SPDK's own shared-library dependencies resolve too.
# SPDK's .so files carry their own RUNPATH (which hides ours), so every SPDK library we
# need must be a direct dependency of the executable: keep them all with --no-as-needed.
add_project_link_arguments('-Wl,--disable-new-dtags', '-Wl,--no-as-needed', language : 'c')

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
  build_rpath : ':'.join([spdk_libdir, dpdk_libdir]))

# ---------------------------------------------------------------- crash simulator
# libspdk_util.so is underlinked (needs env, ISA-L, OpenSSL): pull those in explicitly.
spdk_util = [dependency('spdk_util'), dependency('spdk_log'), dependency('spdk_env_dpdk'),
             dependency('spdk_syslibs')]
sds_inc = include_directories('include')

crashsim_lib = static_library('sds_crashsim',
  'src/crashsim/crashsim.c', 'src/crashsim/ackcheck.c',
  include_directories : sds_inc,
  dependencies : spdk_util)
crashsim_dep = declare_dependency(link_with : crashsim_lib, include_directories : sds_inc,
  dependencies : spdk_util)

cunit = dependency('cunit')
test_crashsim = executable('test_crashsim', '../tests/unit/test_crashsim.c',
  dependencies : [crashsim_dep, cunit],
  build_rpath : ':'.join([spdk_libdir, dpdk_libdir]))
test('crashsim', test_crashsim, timeout : 300)
