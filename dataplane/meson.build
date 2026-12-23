project('korslab-dataplane', 'c',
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
isa_inc = include_directories('../third_party/spdk/isa-l-crypto/include')
isa_libdir = meson.project_source_root() / '../third_party/spdk/isa-l-crypto/.libs'
isa_base_libdir = meson.project_source_root() / '../third_party/spdk/isa-l/.libs'
runtime_rpath = ':'.join([spdk_libdir, dpdk_libdir, isa_libdir, isa_base_libdir])

executable('korslab-smoke', 'app/korslab-smoke.c',
  include_directories : include_directories('include'),
  dependencies : spdk,
  build_rpath : ':'.join([spdk_libdir, dpdk_libdir]))

# ---------------------------------------------------------------- crash simulator
# libspdk_util.so is underlinked (needs env, ISA-L, OpenSSL): pull those in explicitly.
spdk_util = [dependency('spdk_util'), dependency('spdk_log'), dependency('spdk_env_dpdk'),
             dependency('spdk_syslibs')]
nvx_inc = include_directories('include')

crashsim_lib = static_library('nvx_crashsim',
  'src/crashsim/crashsim.c', 'src/crashsim/ackcheck.c',
  include_directories : nvx_inc,
  dependencies : spdk_util)
crashsim_dep = declare_dependency(link_with : crashsim_lib, include_directories : nvx_inc,
  dependencies : spdk_util)

format_lib = static_library('nvx_format',
  'src/format/format.c', 'src/format/slabmap.c', 'src/format/blkdev.c',
  include_directories : nvx_inc,
  dependencies : [crashsim_dep])
format_dep = declare_dependency(link_with : format_lib, dependencies : crashsim_dep)

# ---------------------------------------------------------------- pool engine (Weeks 7-12)
pool_lib = static_library('nvx_pool',
  'src/pool/journal.c', 'src/pool/ett.c', 'src/pool/bptree.c', 'src/pool/pool.c',
  include_directories : nvx_inc,
  dependencies : [format_dep])
pool_dep = declare_dependency(link_with : pool_lib, dependencies : format_dep)

# AES-256-XTS data-unit encryption (ISA-L crypto from the same SPDK build).
crypto_lib = static_library('nvx_crypto', 'src/crypto/xts.c',
  include_directories : [nvx_inc, isa_inc],
  dependencies : [dependency('spdk_syslibs')])
crypto_dep = declare_dependency(link_with : crypto_lib, include_directories : nvx_inc,
  dependencies : [dependency('spdk_syslibs')])

# Nexus: per-volume segment -> PG -> target routing (Phase 1: one local shard).
nexus_lib = static_library('nvx_nexus',
  'src/nexus/nexus.c',
  include_directories : nvx_inc,
  dependencies : [crypto_dep])
nexus_dep = declare_dependency(link_with : nexus_lib, include_directories : nvx_inc,
  dependencies : [crypto_dep])

qos_lib = static_library('nvx_qos', 'src/qos/qos.c', include_directories : nvx_inc)
qos_dep = declare_dependency(link_with : qos_lib, include_directories : nvx_inc)

cunit = dependency('cunit')
test_crashsim = executable('test_crashsim', '../tests/unit/test_crashsim.c',
  dependencies : [crashsim_dep, cunit],
  build_rpath : ':'.join([spdk_libdir, dpdk_libdir]))
test('crashsim', test_crashsim, timeout : 300)

test_format = executable('test_format', '../tests/unit/test_format.c',
  dependencies : [format_dep, cunit],
  build_rpath : ':'.join([spdk_libdir, dpdk_libdir]))
test('format', test_format, timeout : 300)

test_pool = executable('test_pool', '../tests/unit/test_pool.c',
  dependencies : [pool_dep, cunit],
  build_rpath : ':'.join([spdk_libdir, dpdk_libdir]))
test('pool', test_pool, timeout : 1200)

# Argobots (user-level threads): the Nexus thread of replicated volumes, and the
# concurrent model test. Static, from .tools/argobots (make argobots).
abt = dependency('argobots', static : true)

test_nexus = executable('test_nexus', '../tests/unit/test_nexus.c',
  dependencies : [nexus_dep, cunit, abt],
  build_rpath : runtime_rpath)
test('nexus', test_nexus, timeout : 600)

test_qos = executable('test_qos', '../tests/unit/test_qos.c',
  dependencies : [qos_dep, cunit],
  build_rpath : ':'.join([spdk_libdir, dpdk_libdir]))
test('qos', test_qos, timeout : 60)

test_crypto = executable('test_crypto', '../tests/unit/test_crypto.c',
  dependencies : [crypto_dep, cunit],
  build_rpath : runtime_rpath)
test('crypto', test_crypto, timeout : 60)

# scripts/test-tls.sh: a host that uses its own TLS key but another host's name (3.7).
executable('tls_connect_as', '../tests/tls/tls_connect_as.c',
  include_directories : include_directories('../third_party/spdk/include'),  # spdk_internal/nvme_tcp.h
  c_args : ['-Wno-pointer-sign', '-Wno-unused-function'],
  dependencies : spdk + [dependency('spdk_nvme'), dependency('spdk_sock'), dependency('spdk_util'), dependency('spdk_log'),
    dependency('openssl')],
  build_rpath : runtime_rpath)

# ---------------------------------------------------------------- crashsim SPDK bdev module
spdk_bdev_deps = spdk + [dependency('spdk_bdev'), dependency('spdk_rpc'), dependency('spdk_jsonrpc'),
  dependency('spdk_json'), dependency('spdk_thread'), dependency('spdk_util'), dependency('spdk_log')]

bdev_crashsim_lib = static_library('nvx_bdev_crashsim',
  'src/bdev_crashsim/bdev_crashsim.c', 'src/bdev_crashsim/bdev_crashsim_rpc.c',
  include_directories : nvx_inc,
  dependencies : [crashsim_dep, spdk_bdev_deps])
# link_whole: the module registers itself from constructors, nothing references it by name
bdev_crashsim_dep = declare_dependency(link_whole : bdev_crashsim_lib,
  dependencies : [crashsim_dep, spdk_bdev_deps])

crashsim_stress = executable('nvx_crashsim_stress', '../tests/crashsim/nvx_crashsim_stress.c',
  dependencies : bdev_crashsim_dep,
  build_rpath : ':'.join([spdk_libdir, dpdk_libdir]))

crashsim_json = meson.project_source_root() / '../tests/crashsim/crashsim.json'
test('crashsim-spdk', crashsim_stress, timeout : 600, is_parallel : false,
  args : ['--no-huge', '-s', '512', '--json', crashsim_json, '--cycles', '2000'])
test('crashsim-spdk-detects-tearing', crashsim_stress, timeout : 300, is_parallel : false,
  args : ['--no-huge', '-s', '512', '--json', crashsim_json, '--cycles', '200', '--tear'])

# ---------------------------------------------------------------- pool volumes as SPDK bdevs (Week 13)
# Remote Nexus members: SPDK NVMe/TCP initiator (Phase 2 M3).
spdk_nvme_deps = [dependency('spdk_nvme'), dependency('spdk_keyring'), dependency('spdk_sock_posix'), dependency('spdk_sock')]
nexus_remote_lib = static_library('nvx_nexus_remote',
  'src/nexus/remote.c',
  include_directories : nvx_inc,
  dependencies : [spdk_nvme_deps, spdk_bdev_deps])
nexus_remote_dep = declare_dependency(link_with : nexus_remote_lib,
  dependencies : [nexus_dep, spdk_nvme_deps])

bdev_nvxvol_lib = static_library('nvx_bdev_nvxvol',
  'src/bdev_nvxvol/bdev_nvxvol.c', 'src/bdev_nvxvol/bdev_nvxvol_rpc.c', 'src/bdev_nvxvol/rvol.c',
  'src/bdev_nvxvol/pr.c', 'src/bdev_nvxvol/tls.c',
  include_directories : nvx_inc,
  dependencies : [pool_dep, nexus_dep, nexus_remote_dep, qos_dep, spdk_bdev_deps, abt, dependency('spdk_nvmf')])
bdev_nvxvol_dep = declare_dependency(link_whole : bdev_nvxvol_lib,
  dependencies : [pool_dep, nexus_dep, nexus_remote_dep, qos_dep, spdk_bdev_deps, abt, dependency('spdk_nvmf')])

# ---------------------------------------------------------------- node daemon
# NVMe-oF target (TCP) + POSIX sockets: volumes are exported with the nvmf_* RPCs.
spdk_nvmf_deps = [dependency('spdk_event_nvmf'), dependency('spdk_nvmf'), dependency('spdk_sock_posix'),
  dependency('spdk_event_sock'), dependency('spdk_sock')]
# Phase 3.5: nbd_start_disk/nbd_stop_disk give the NFS gateway a local block device for
# a volume's Nexus (no network hop, independent of the network namespace).
spdk_nbd_deps = [dependency('spdk_event_nbd'), dependency('spdk_nbd')]

executable('korslab-dataplane', 'app/korslab-dataplane.c',
  dependencies : [bdev_crashsim_dep, bdev_nvxvol_dep, spdk_nvmf_deps, spdk_nbd_deps],
  build_rpath : runtime_rpath)

executable('korslab-disk', 'app/korslab-disk.c',
  dependencies : pool_dep,
  build_rpath : ':'.join([spdk_libdir, dpdk_libdir]))
