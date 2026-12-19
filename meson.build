project(
  'dml',
  'c',
  version: '0.1.0',
  meson_version: '>=1.4',
  default_options: ['c_std=c11', 'warning_level=3'],
)

xxhash_proj = subproject('xxhash')
lmdb_proj = subproject('lmdb')
utf8proc_proj = subproject('utf8proc')
uriparser_proj = subproject('uriparser')

vendor_libraries = [
  xxhash_proj.get_variable('libxxhash'),
  lmdb_proj.get_variable('liblmdb'),
  utf8proc_proj.get_variable('utf8proc_lib'),
  uriparser_proj.get_variable('uriparser_lib'),
]
vendor_headers = []
foreach dep : [
  xxhash_proj.get_variable('xxhash_dep'),
  lmdb_proj.get_variable('lmdb_dep'),
  utf8proc_proj.get_variable('utf8proc_dep'),
  uriparser_proj.get_variable('uriparser_dep'),
]
  vendor_headers += [dep.partial_dependency(compile_args: true, includes: true)]
endforeach

threads_dep = dependency('threads')
platform_deps = []
if host_machine.system() == 'windows'
  platform_deps += meson.get_compiler('c').find_library('advapi32')
endif
dml_inc = include_directories('include')
structured_inc = include_directories('vendor/ryu')

libdml = static_library(
  'dml',
  files(
    'src/dml.c',
    'src/encoding.c',
    'src/error.c',
    'src/service.c',
    'src/sync_outcome.c',
    'src/sync.c',
    'src/sync_packed.c',
    'src/structured.c',
    'src/operation.c',
    'src/cas_metadata.c',
    'src/cas_frames.c',
    'src/cas_pack.c',
    'src/cas_publish.c',
    'src/cas_admin.c',
    'src/cas_gc.c',
    'src/cas_repack.c',
    'src/operation_state.c',
    'src/admin.c',
    'src/endpoint.c',
    'src/endpoint_repository.c',
    'src/fs_identity.c',
    'src/commit_graph.c',
    'src/history.c',
    'src/merge.c',
    'src/checked_dag.c',
    'src/profile.c',
    'src/builtin.c',
    'src/calls.c',
    'src/author.c',
    'src/author_wip.c',
    'src/author_finalize.c',
    'src/object.c',
    'src/object_id.c',
    'src/record.c',
    'src/repo.c',
    'src/receipt.c',
    'src/repo_check.c',
    'src/sha256.c',
    'src/text.c',
    'src/transfer.c',
    'src/transfer_file.c',
    'src/transfer_export.c',
    'src/manifest.c',
    'src/uri.c',
  ),
  include_directories: [dml_inc, structured_inc],
  # Install a complete archive without requiring separate vendor libraries.
  link_whole: vendor_libraries,
  dependencies: vendor_headers + [threads_dep] + platform_deps,
  install: true,
)

install_headers(
  'include/dml/dml.h',
  'include/dml/error.h',
  'include/dml/service.h',
  'include/dml/sync.h',
  'include/dml/structured.h',
  'include/dml/operation.h',
  'include/dml/admin.h',
  'include/dml/endpoint.h',
  'include/dml/cas.h',
  'include/dml/history.h',
  'include/dml/merge.h',
  'include/dml/profile.h',
  'include/dml/builtin.h',
  'include/dml/calls.h',
  'include/dml/author.h',
  'include/dml/object.h',
  'include/dml/record.h',
  'include/dml/repo.h',
  'include/dml/transfer.h',
  'include/dml/manifest.h',
  subdir: 'dml',
)

# Redistributing the installed static archive also redistributes these notices.
# Wheels carry their copies in dist-info/licenses via PEP 639 metadata.
install_data('vendor/miniz/LICENSE',
  install_dir: get_option('datadir') / 'licenses/dml/miniz', install_tag: 'devel')
install_data('vendor/yyjson/LICENSE',
  install_dir: get_option('datadir') / 'licenses/dml/yyjson', install_tag: 'devel')
install_data('vendor/ryu/LICENSE-Apache2', 'vendor/ryu/LICENSE-Boost',
  install_dir: get_option('datadir') / 'licenses/dml/ryu', install_tag: 'devel')

dml_dep = declare_dependency(
  link_with: libdml,
  include_directories: dml_inc,
  dependencies: [threads_dep] + platform_deps,
)
meson.override_dependency('dml', dml_dep)

# The installed archive contains the vendors. Describe only its public link
# requirements, not libdml's private vendor headers or implementation defines.
import('pkgconfig').generate(
  name: 'dml',
  version: meson.project_version(),
  description: 'DML content-addressed transactional repository',
  libraries: ['-L${libdir}', '-ldml'],
  libraries_private: [threads_dep] + platform_deps,
  subdirs: '.',
)

if get_option('python_bindings') or get_option('quint_tests')
  python = import('python').find_installation(pure: false)
  if not python.language_version().version_compare('>=3.10')
    error('DML Python bindings require CPython 3.10 or newer')
  endif
  python_dep = python.dependency()
  subdir('python/daggerml')
endif

if get_option('quint_tests')
  node = find_program(build_machine.system() == 'windows' ? 'node.exe' : 'node')
  quint_script = get_option('quint_script')
  quint_args = []
  if quint_script == ''
    quint = find_program('quint')
  else
    quint = node
    quint_script = meson.project_source_root() / quint_script
    if not import('fs').is_file(quint_script)
      error('Quint JavaScript entry point not found: ' + quint_script)
    endif
    quint_args = ['--quint-script', quint_script]
  endif
  # Group exclusive tests before parallel work without changing worker limits.
  test(
    'installed-c-consumers', python,
    args: ['-B', files('tests/check_installed_c.py'), quint.full_path(),
           '--log-dir', meson.current_build_dir() / 'meson-logs' / 'installed-c'] + quint_args,
    is_parallel: false,
    priority: 1,
    timeout: 600,
  )
  test(
    'installed-c-harness-controls', python,
    args: ['-B', files('tests/test_check_installed_c.py')],
    timeout: 30,
  )
  trace_interpreter = files('tests/run_histories.py')
  # Fault controls belong only to this test copy, never installed libdml.
  sync_outcome_subject = static_library(
    'sync_outcome_subject', 'src/sync_outcome.c', include_directories: dml_inc,
    c_args: ['-DDML_SYNC_TEST_ALLOCATOR=1'],
  )
  sync_outcome_test = executable(
    'sync_outcome', 'tests/installed_sync_outcome.c',
    objects: sync_outcome_subject.extract_all_objects(recursive: false),
    c_args: ['-DDML_SYNC_TEST_DRIVER=1'], dependencies: dml_dep,
  )
  test('native-sync-outcome', sync_outcome_test, timeout: 30)
  sync_driver_subject = static_library(
    'sync_driver_subject', ['src/sync.c', 'src/sync_packed.c'], include_directories: dml_inc,
    dependencies: vendor_headers, c_args: ['-DDML_DRIVER_TEST_ALLOCATOR=1'],
  )
  sync_driver_test = executable(
    'sync_driver', 'tests/installed_sync_driver.c',
    objects: sync_driver_subject.extract_all_objects(recursive: false),
    c_args: ['-DDML_DRIVER_TEST_ALLOCATOR=1'], dependencies: dml_dep,
  )
  test('native-sync-driver', python,
    args: ['-B', files('tests/run_sync_driver_native.py'), sync_driver_test.full_path()],
    timeout: 180)
  sync_driver_replay = executable('sync_driver_replay',
    'tests/sync_driver_replay.c', dependencies: dml_dep)
  test('sync-driver-core-replay', python,
    args: ['-B', files('tests/run_sync_driver_core.py'), quint.full_path(),
           sync_driver_replay.full_path(), files('spec/sync_driver_core_rules.qnt')] + quint_args,
    env: ['PYTHONPATH=' + meson.current_build_dir() / 'python'],
    depends: [public_python_core, sync_driver_replay], timeout: 180)
  packed_sync_replay = executable('packed_sync_replay',
    'tests/packed_sync_replay.c', dependencies: dml_dep)
  test('packed-sync-core-replay', python,
    args: ['-B', files('tests/run_packed_sync_core.py'), quint.full_path(),
           packed_sync_replay.full_path(), files('spec/packed_sync_core_rules.qnt')] + quint_args,
    depends: packed_sync_replay, timeout: 180)
  sync_outcome_replay = executable('sync_outcome_replay',
    'tests/sync_outcome_replay.c', dependencies: dml_dep)
  test('sync-outcome-core-replay', python,
    args: ['-B', files('tests/run_sync_outcome_core.py'), quint.full_path(),
           sync_outcome_replay.full_path(), files('spec/sync_outcome_core_rules.qnt')] + quint_args,
    env: ['PYTHONPATH=' + meson.current_build_dir() / 'python'],
    depends: [public_python_core, sync_outcome_replay], timeout: 180)
  cas_gc_replay = executable('cas_gc_replay',
    'tests/cas_gc_replay.c', dependencies: dml_dep)
  test('cas-gc-core-replay', python,
    args: ['-B', files('tests/run_cas_gc_core.py'), quint.full_path(),
           cas_gc_replay.full_path(), files('spec/cas_gc_core_rules.qnt')] + quint_args,
    depends: cas_gc_replay, timeout: 180)
  endpoint_subject = static_library(
    'endpoint_subject', 'src/endpoint.c', 'src/endpoint_repository.c',
    include_directories: dml_inc,
    c_args: ['-DDML_ENDPOINT_TEST_ALLOCATOR=1', '-DDML_ENDPOINT_TEST_LIMITS=1'],
  )
  endpoint_test = executable(
    'endpoint', 'tests/installed_endpoint.c',
    objects: endpoint_subject.extract_all_objects(recursive: false),
    c_args: ['-DDML_ENDPOINT_TEST_DRIVER=1'], dependencies: dml_dep,
  )
  test('native-endpoint', python,
    args: ['-B', files('tests/run_endpoint_native.py'), endpoint_test.full_path()],
    depends: endpoint_test, timeout: 180)
  admin_subject = static_library(
    'admin_subject', 'src/admin.c', 'src/fs_identity.c',
    include_directories: dml_inc,
    dependencies: vendor_headers,
    c_args: ['-DDML_ADMIN_TEST=1'],
  )
  admin_test = executable(
    'admin', 'tests/admin.c',
    objects: admin_subject.extract_all_objects(recursive: false),
    dependencies: dml_dep,
  )
  test('native-admin', admin_test, timeout: 180)
  admin_bounds_subject = static_library(
    'admin_bounds_subject', 'src/admin.c', 'src/fs_identity.c',
    include_directories: dml_inc,
    dependencies: vendor_headers,
    c_args: ['-DDML_ADMIN_TEST=1', '-DDML_ADMIN_TEST_LIMITS=1'],
  )
  admin_bounds_test = executable(
    'admin_bounds', 'tests/admin_bounds.c',
    objects: admin_bounds_subject.extract_all_objects(recursive: false),
    dependencies: dml_dep,
  )
  test('native-admin-bounds', admin_bounds_test, timeout: 120)
  private_python_core = python.extension_module(
    '_dml_core', 'python/dml_core.c', 'python/core_services.c', 'python/core_author_wip.c', 'python/core_builtin.c', 'python/core_structured.c', 'python/core_operation.c', 'python/core_admin.c', 'python/core_endpoint.c', 'python/core_sync.c', 'python/core_cas.c', 'python/core_calls.c', 'python/core_transfer.c', 'python/core_manifest.c',
    c_args: ['-DDML_PRIVATE_REPLAY'],
    dependencies: [python_dep, dml_dep],
    install: false,
  )
  binding_env = environment()
  binding_env.prepend('PYTHONPATH', meson.current_build_dir() / 'python')
  binding_env.set('DML_ADMIN_TEST_DRIVER', admin_test.full_path())
  test('sync-outcome-binding-allocation', python,
    args: ['-B', files('tests/test_sync_outcome_binding.py'), '--allocation-sweep'],
    env: binding_env, depends: public_python_core, timeout: 120)
  test('sync-outcome-binding-memory', python,
    args: ['-B', files('tests/test_sync_outcome_binding.py'), '--memory-sweep'],
    env: binding_env, depends: public_python_core, timeout: 120)
  test('endpoint-binding-allocation', python,
    args: ['-B', files('tests/test_endpoint_binding.py'), '--allocation-sweep'],
    env: binding_env, depends: public_python_core, timeout: 180)
  test('endpoint-binding-memory', python,
    args: ['-B', files('tests/test_endpoint_binding.py'), '--memory-sweep'],
    env: binding_env, depends: public_python_core, timeout: 180)
  test('admin-binding-allocation', python,
    args: ['-B', files('tests/test_admin_binding.py'), '--allocation-sweep'],
    env: binding_env, depends: public_python_core, timeout: 180)
  test('admin-binding-memory', python,
    args: ['-B', files('tests/test_admin_binding.py'), '--memory-sweep'],
    env: binding_env, depends: public_python_core, timeout: 180)
  test('native-manifest-allocation', python,
    args: ['-B', files('tests/test_native_manifest.py'), '--allocation-sweep'],
    env: binding_env, depends: public_python_core, timeout: 180)
  test('native-manifest-host-memory', python,
    args: ['-B', files('tests/test_native_manifest.py'), '--memory-sweep'],
    env: binding_env, depends: public_python_core, timeout: 180)
  test('operation-binding-allocation', python,
    args: ['-B', files('tests/test_operation_binding.py'), '--allocation-sweep'],
    env: binding_env, depends: public_python_core, timeout: 120)
  test('operation-binding-memory', python,
    args: ['-B', files('tests/test_operation_binding.py'), '--memory-sweep'],
    env: binding_env, depends: public_python_core, timeout: 120)
  test('cas-binding-allocation', python,
    args: ['-B', files('tests/test_cas_binding.py'), '--allocation-sweep'],
    env: binding_env, depends: public_python_core, timeout: 180)
  test('cas-binding-memory', python,
    args: ['-B', files('tests/test_cas_binding.py'), '--memory-sweep'],
    env: binding_env, depends: public_python_core, timeout: 180)
  test('cas-gc-binding-allocation', python,
    args: ['-B', files('tests/test_cas_gc_binding.py'), '--allocation-sweep'],
    env: binding_env, depends: public_python_core, timeout: 180)
  test('cas-gc-binding-memory', python,
    args: ['-B', files('tests/test_cas_gc_binding.py'), '--memory-sweep'],
    env: binding_env, depends: public_python_core, timeout: 180)
  test('sync-driver-binding-allocation', python,
    args: ['-B', files('tests/test_sync_driver_binding.py'), '--allocation-sweep'],
    env: binding_env, depends: public_python_core, timeout: 180)
  test('sync-driver-binding-memory', python,
    args: ['-B', files('tests/test_sync_driver_binding.py'), '--memory-sweep'],
    env: binding_env, depends: public_python_core, timeout: 180)
  foreach suite : ['test_sync_driver_binding', 'test_sync_outcome_binding', 'test_endpoint_binding', 'test_admin_binding', 'test_structured_binding', 'test_operation_binding', 'test_cas_binding', 'test_cas_gc_binding', 'test_native_manifest', 'test_snapshot_export', 'test_author_binding', 'test_author_wip_binding', 'test_builtin_binding', 'test_calls_binding', 'test_native_primitives', 'test_porcelain', 'test_porcelain_tags', 'test_porcelain_tracking', 'test_porcelain_remotes', 'test_porcelain_sync', 'test_atomic_sync', 'test_stream_grammar', 'test_porcelain_nodes', 'test_porcelain_authoring', 'test_porcelain_datums', 'test_multiset_equality', 'test_porcelain_collections', 'test_porcelain_merge']
    test(
      suite, python,
      args: ['-B', files('tests/' + suite + '.py')],
      env: binding_env,
      depends: public_python_core,
      # Deep mixed authoring validates each complete native profile closure.
      timeout: suite == 'test_porcelain_collections' ? 300 : 120,
    )
  endforeach
  test('builtin-allocation-sweep', python,
    args: ['-B', files('tests/test_builtin_binding.py'), '--allocation-sweep'],
    env: binding_env, depends: public_python_core, timeout: 120)
  test('builtin-memory-sweep', python,
    args: ['-B', files('tests/test_builtin_binding.py'), '--memory-sweep'],
    env: binding_env, depends: public_python_core, timeout: 120)
  test('calls-allocation-sweep', python,
    args: ['-B', files('tests/test_calls_binding.py'), '--allocation-sweep'],
    env: binding_env, depends: public_python_core, timeout: 120)
  test('calls-memory-sweep', python,
    args: ['-B', files('tests/test_calls_binding.py'), '--memory-sweep'],
    env: binding_env, depends: public_python_core, timeout: 120)
  lmdb_inventory = executable(
    'lmdb_inventory', 'tests/lmdb_inventory.c',
    dependencies: lmdb_proj.get_variable('lmdb_dep'),
  )
  # Includes history loading and live replay in addition to Quint verdicts.
  # Keep headroom above the Intel macOS verdict timeout in run_histories.py.
  intel_macos = host_machine.system() == 'darwin' and host_machine.cpu_family() == 'x86_64'
  replay_timeout = intel_macos ? 330 : 210
  test(
    'interpreter-conformance', node,
    args: [files('tests/check_interpreter.mjs'), python.full_path(), quint.full_path(), lmdb_inventory] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )
  test(
    'quint-refs', python,
    args: ['-B', trace_interpreter, quint.full_path(), 'daggerml.core', lmdb_inventory,
           files('spec/ref_histories.qnt', 'spec/ref_rules.qnt'), '--init', 'init', '--init', 'changedInit',
           '--ref-inspection-fixture'] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )
  test(
    'quint-guarded-refs', python,
    args: ['-B', files('tests/run_guarded_refs.py'), quint.full_path(),
           files('spec/guarded_refs_rules.qnt')] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )
  test(
    'quint-local-tags', python,
    args: ['-B', trace_interpreter, quint.full_path(), 'daggerml.core', lmdb_inventory,
           files('spec/local_tags_histories.qnt', 'spec/local_tags_rules.qnt'),
           '--quint-module', files('spec/local_tags_histories.qnt'),
           '--quint-module', files('spec/python_binding_fixture.qnt')] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )
  test(
    'quint-native-index-error', python,
    args: ['-B', trace_interpreter, quint.full_path(), 'daggerml.core', lmdb_inventory,
           files('spec/native_index_error_histories.qnt', 'spec/native_index_error_rules.qnt'), '--index-error-fixture',
           '--quint-module', files('spec/native_index_error_fixture.qnt'),
           '--quint-module', files('spec/native_index_error_histories.qnt'),
           '--quint-module', files('spec/python_binding_fixture.qnt')] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )
  test(
    'native-index-error-workflow', python,
    args: ['-B', files('tests/run_native_index_error_workflow.py'), quint.full_path(),
           files('spec/native_index_error_workflow_rules.qnt')] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )
  test(
    'quint-tag-transport', python,
    args: ['-B', trace_interpreter, quint.full_path(), private_python_core, lmdb_inventory,
           files('spec/tag_transport_histories.qnt', 'spec/tag_transport_rules.qnt'),
           '--quint-module', files('spec/tag_transport_histories.qnt'),
           '--quint-module', files('spec/transfer_histories.qnt'),
           '--quint-module', files('spec/transfer_rules.qnt'),
           '--quint-module', files('spec/transfer_fixture.qnt')] + quint_args,
    timeout: replay_timeout,
  )
  test(
    'quint-named-tracking', python,
    args: ['-B', trace_interpreter, quint.full_path(), private_python_core, lmdb_inventory,
           files('spec/named_tracking_histories.qnt', 'spec/named_tracking_rules.qnt'),
           '--quint-module', files('spec/named_tracking_histories.qnt'),
           '--quint-module', files('spec/transfer_histories.qnt'),
           '--quint-module', files('spec/transfer_rules.qnt'),
           '--quint-module', files('spec/transfer_fixture.qnt')] + quint_args,
    timeout: replay_timeout,
  )
  test(
    'quint-typed-tracking', python,
    args: ['-B', trace_interpreter, quint.full_path(), 'daggerml.core', lmdb_inventory,
           files('spec/typed_tracking_histories.qnt', 'spec/typed_tracking_rules.qnt'),
           '--quint-module', files('spec/typed_tracking_histories.qnt'),
           '--quint-module', files('spec/python_binding_fixture.qnt')] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )
  test(
    'quint-named-remotes', python,
    args: ['-B', trace_interpreter, quint.full_path(), 'daggerml.core', lmdb_inventory,
           files('spec/named_remotes_histories.qnt', 'spec/named_remotes_rules.qnt'),
           '--remote-inspection-fixture',
           '--quint-module', files('spec/ref_histories.qnt'),
           '--quint-module', files('spec/ref_rules.qnt'),
           '--quint-module', files('spec/named_remotes_histories.qnt')] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )
  test(
    'named-remotes-workflow', python,
    args: ['-B', files('tests/run_named_remotes.py'), quint.full_path(),
           files('spec/named_remotes_workflow_rules.qnt')] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )
  test(
    'remote-descriptors-workflow', python,
    args: ['-B', files('tests/run_remote_descriptors.py'), quint.full_path(), lmdb_inventory,
           files('spec/remote_descriptors_workflow_rules.qnt')] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )
  test(
    'quint-python-binding', python,
    args: ['-B', trace_interpreter, quint.full_path(), 'daggerml.core', lmdb_inventory,
           files('spec/python_binding_histories.qnt', 'spec/python_binding_rules.qnt'), '--python-boundary',
           '--quint-module', files('spec/python_binding_fixture.qnt'),
           '--quint-module', files('spec/python_binding_histories.qnt')] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )
  test(
    'quint-maintenance-core', python,
    args: ['-B', trace_interpreter, quint.full_path(), 'daggerml.core', lmdb_inventory,
           files('spec/maintenance_histories.qnt', 'spec/maintenance_rules.qnt'),
           '--quint-module', files('spec/maintenance_fixture.qnt'),
           '--quint-module', files('spec/ref_rules.qnt')] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )
  test(
    'workflow-maintenance', python,
    args: ['-B', files('tests/run_maintenance_workflow.py'), quint.full_path(), lmdb_inventory,
           files('spec/maintenance_workflow_rules.qnt')] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )

  retention_modules = ['--quint-module', files('spec/retention_fixture.qnt'),
                       '--quint-module', files('spec/retention_rules.qnt')]
  foreach suite : [
    ['transfer', 'transfer', ['--quint-module', files('spec/transfer_fixture.qnt')]],
    ['staged-import', 'staged_import', retention_modules],
    ['gc', 'gc', retention_modules],
  ]
    test(
      'quint-' + suite[0], python,
      args: ['-B', trace_interpreter, quint.full_path(), private_python_core, lmdb_inventory,
             files('spec/' + suite[1] + '_histories.qnt', 'spec/' + suite[1] + '_rules.qnt')] + suite[2] + quint_args,
      timeout: replay_timeout,
    )
  endforeach

  test(
    'quint-atomic-batch-core', python,
    args: ['-B', files('tests/run_atomic_batch_core.py'), quint.full_path(), private_python_core, lmdb_inventory,
           files('spec/atomic_batch_core_rules.qnt')] + quint_args,
    timeout: replay_timeout,
  )
  frames_replay = executable('frames_replay', 'tests/frames_replay.c', dependencies: dml_dep)
  test('quint-frames-core', python,
    args: ['-B', files('tests/run_frames_core.py'), quint.full_path(), frames_replay,
           files('spec/frames_rules.qnt')] + quint_args,
    timeout: replay_timeout,
  )
  test('frames-python-binding', python,
    args: ['-B', files('tests/test_frames_binding.py')],
    env: binding_env, depends: public_python_core, timeout: 120,
  )
  test(
    'quint-file-transfer', python,
    args: ['-B', trace_interpreter, quint.full_path(), private_python_core, lmdb_inventory,
           files('spec/file_transfer_histories.qnt', 'spec/file_transfer_rules.qnt'),
           '--quint-module', files('spec/transfer_histories.qnt'),
           '--quint-module', files('spec/transfer_rules.qnt'),
           '--quint-module', files('spec/transfer_fixture.qnt')] + quint_args,
    timeout: replay_timeout,
  )

  adapter_testrepo = executable('dml-remote-testrepo', 'tests/remote_adapter_launcher.c', install: false)
  test('session-outcome-workflow', python,
    args: ['-B', files('tests/run_session_outcome.py'), quint.full_path(),
           files('spec/session_outcome_workflow_rules.qnt'),
           '--adapter-exe', adapter_testrepo.full_path()] + quint_args,
    env: binding_env, depends: [public_python_core, adapter_testrepo], timeout: 180)
  adapter_testcas = executable('dml-remote-testcas', 'tests/remote_adapter_launcher.c', install: false)
  adapter_testnative = executable('dml-remote-testnative', 'tests/remote_adapter_launcher.c', install: false)
  process_launcher = executable('dml-test-process-tree', 'tests/process_tree_launcher.c', install: false)
  test(
    'process-watchdog', python,
    args: ['-B', files('tests/test_process_watchdog.py'), '--process-launcher', process_launcher],
    timeout: replay_timeout,
  )
  windows_tree_controls = executable(
    'dml-test-windows-process-tree-controls', 'tests/test_process_tree_windows.c', install: false,
  )
  test('windows-process-tree-controls', windows_tree_controls, timeout: replay_timeout)
  test(
    'ci-inventory-controls', python,
    args: ['-B', files('tests/test_check_ci_inventory.py')],
    timeout: replay_timeout,
  )
  cli_ssh = executable('cli-ssh', 'tests/cli_ssh_launcher.c', install: false)
  foreach suite : ['test_state_admin', 'test_porcelain_readonly']
    test(
      suite, python,
      args: ['-B', files('tests/' + suite + '.py')],
      env: binding_env,
      depends: public_python_core,
      is_parallel: false,
      priority: 1,
      timeout: replay_timeout,
    )
  endforeach
  foreach workflow : ['state_cleanup', 'porcelain_maintenance']
    test(
      'workflow-' + workflow, python,
      args: ['-B', files('tests/run_' + workflow + '.py'), quint.full_path(),
             files('spec/' + workflow + '_workflow_rules.qnt')] + quint_args,
      env: binding_env,
      depends: public_python_core,
      is_parallel: false,
      priority: 1,
      timeout: replay_timeout,
    )
  endforeach
  test(
    'test_porcelain_maintenance', python,
    args: ['-B', files('tests/test_porcelain_maintenance.py'),
           '--testnative-exe', adapter_testnative, '--testcas-exe', adapter_testcas,
           '--ssh-exe', cli_ssh],
    env: binding_env,
    depends: [public_python_core, adapter_testnative, adapter_testcas, cli_ssh],
    is_parallel: false,
    priority: 1,
    timeout: replay_timeout,
  )
  test(
    'staging-admin-boundaries', python,
    args: ['-B', files('tests/run_staging_boundaries.py'), quint.full_path(),
           files('spec/staging_boundary_rules.qnt')] + quint_args,
    env: binding_env,
    depends: public_python_core,
    # Keep the no-follow scan isolated regardless of equal-priority ordering.
    is_parallel: false,
    priority: 1,
    timeout: replay_timeout,
  )
  test(
    'remote-maintenance-transport', python,
    args: ['-B', files('tests/test_remote_maintenance_transport.py')],
    env: binding_env,
    depends: [public_python_core, adapter_testnative, cli_ssh],
    # Stable ancestor entries are part of the no-follow staging precondition.
    # Do not let other test fixtures churn /tmp during these quiescent scans.
    is_parallel: false,
    priority: 1,
    timeout: replay_timeout,
  )
  test(
    'remote-native-maintenance-workflow', python,
    args: ['-B', files('tests/run_remote_native_maintenance.py'), quint.full_path(), lmdb_inventory,
           files('spec/remote_native_maintenance_rules.qnt')] + quint_args,
    env: binding_env,
    depends: public_python_core,
    is_parallel: false,
    priority: 1,
    timeout: replay_timeout,
  )
  test(
    'staging-admin-workflow', python,
    args: ['-B', files('tests/run_staging_workflow.py'), quint.full_path(), lmdb_inventory,
           files('spec/staging_workflow_rules.qnt'), '--ssh-exe', cli_ssh] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )
  test(
    'cli-help', python,
    args: ['-B', files('tests/test_cli_help.py')],
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )
  test(
    'cli-completion', python,
    args: ['-B', files('tests/test_cli_completion.py')],
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )
  test(
    'cli-workflow', python,
    args: ['-B', files('tests/run_cli_workflow.py'), quint.full_path(), lmdb_inventory,
           files('spec/cli_workflow_histories.qnt', 'spec/cli_workflow_rules.qnt'),
           '--testrepo-exe', adapter_testrepo, '--testcas-exe', adapter_testcas,
           '--ssh-exe', cli_ssh] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )
  test(
    'push-receipts-workflow', python,
    args: ['-B', files('tests/run_push_receipts.py'), quint.full_path(), lmdb_inventory,
           files('spec/push_receipts_workflow_rules.qnt'),
           '--testrepo-exe', adapter_testrepo, '--testcas-exe', adapter_testcas,
           '--testnative-exe', adapter_testnative, '--ssh-exe', cli_ssh] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )
  test(
    'cas-receipt-expiry-workflow', python,
    args: ['-B', files('tests/run_cas_receipt_expiry.py'), quint.full_path(),
           files('spec/cas_receipt_expiry_workflow_rules.qnt')] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )
  test(
    'atomic-sync-concurrency-controls', python,
    args: ['-B', files('tests/test_atomic_sync_controls.py')],
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )
  test(
    'atomic-sync-workflow', python,
    args: ['-B', files('tests/run_atomic_sync.py'), quint.full_path(),
           files('spec/atomic_sync_workflow_rules.qnt'), '--testnative-exe', adapter_testnative,
           '--testcas-exe', adapter_testcas, '--ssh-exe', cli_ssh] + quint_args,
    env: binding_env,
    depends: public_python_core,
    # The atomic oracle has twice the verdict budget; retain live-workflow
    # headroom outside that subprocess bound as well.
    timeout: 2 * replay_timeout,
  )
  test(
    'force-receipt-expiry-workflow', python,
    args: ['-B', files('tests/run_force_receipt_expiry.py'), quint.full_path(), lmdb_inventory,
           files('spec/force_receipt_expiry_workflow_rules.qnt'),
           '--testcas-exe', adapter_testcas, '--testnative-exe', adapter_testnative,
           '--ssh-exe', cli_ssh] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )
  test(
    'remote-head-delete-workflow', python,
    args: ['-B', files('tests/run_remote_head_delete.py'), quint.full_path(), lmdb_inventory,
           files('spec/remote_head_delete_workflow_rules.qnt'),
           '--testrepo-exe', adapter_testrepo, '--testcas-exe', adapter_testcas,
           '--testnative-exe', adapter_testnative, '--ssh-exe', cli_ssh] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )
  test(
    'remote-head-delete-cas', python,
    args: ['-B', files('tests/run_remote_head_delete_cas.py'), quint.full_path(),
           files('spec/remote_head_delete_cas_rules.qnt'), '--testcas-exe', adapter_testcas] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )
  test(
    'remote-tag-delete-workflow', python,
    args: ['-B', files('tests/run_remote_tag_delete.py'), quint.full_path(), lmdb_inventory,
           files('spec/remote_tag_delete_workflow_rules.qnt'),
           '--testcas-exe', adapter_testcas, '--testnative-exe', adapter_testnative,
           '--ssh-exe', cli_ssh] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )
  test(
    'remote-tag-delete-cas', python,
    args: ['-B', files('tests/run_remote_tag_delete_cas.py'), quint.full_path(),
           files('spec/remote_tag_delete_cas_rules.qnt'), '--testcas-exe', adapter_testcas] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )
  test(
    'cas-gc-workflow', python,
    args: ['-B', files('tests/run_cas_gc_workflow.py'), quint.full_path(),
           files('spec/cas_gc_workflow_rules.qnt'), '--testcas-exe', adapter_testcas,
           '--testrepo-exe', adapter_testrepo] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )
  test('packed-repack-workflow', python,
    args: ['-B', files('tests/run_packed_repack.py'), quint.full_path(),
           files('spec/packed_repack_workflow_rules.qnt'), '--testcas-exe', adapter_testcas,
           '--testrepo-exe', adapter_testrepo] + quint_args,
    env: binding_env, depends: [public_python_core, adapter_testcas, adapter_testrepo], timeout: replay_timeout)
  test(
    'remote-adapters', python,
    args: ['-B', files('tests/run_remote_adapter.py'), quint.full_path(),
           files('spec/remote_adapter_histories.qnt', 'spec/remote_adapter_rules.qnt'),
           '--testrepo-exe', adapter_testrepo, '--testcas-exe', adapter_testcas] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )
  test(
    'remote-adapter-fixtures', python,
    args: ['-B', files('tests/test_remote_adapter_fixture.py')],
    timeout: replay_timeout,
  )
  test(
    'remote-adapter-black-box', python,
    args: ['-B', files('tests/test_remote_adapter_conformance.py'),
           '--testrepo-exe', adapter_testrepo, '--testcas-exe', adapter_testcas,
           '--testnative-exe', adapter_testnative],
    env: binding_env,
    depends: public_python_core,
    # Eight configurations include guarded deletion sessions; Windows stays
    # serial and needs a larger aggregate bound, not fewer cases.
    timeout: 2 * replay_timeout,
  )
  test(
    'remote-adapter-concurrency-controls', python,
    args: ['-B', files('tests/test_remote_adapter_conformance_controls.py')],
    timeout: replay_timeout,
  )
  test(
    'remote-adapter-black-box-controls', process_launcher,
    args: [python.full_path(), '-B', files('tests/test_check_remote_adapter.py'),
           '--testcas-exe', adapter_testcas, '--process-launcher', process_launcher],
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )
  test(
    's3-store-fixture', python,
    args: ['-B', files('tests/test_s3_fixture.py')],
    timeout: replay_timeout,
  )
  test(
    'standalone-s3-adapter', python,
    args: ['-B', '-m', 'unittest', 'discover', '-s',
           meson.project_source_root() / 'adapters/dml-remote-s3/tests', '-v'],
    timeout: replay_timeout,
  )

  test(
    'wheel-audit-controls', python,
    args: ['-B', files('tests/test_check_packaging.py')],
    timeout: replay_timeout,
  )

  # These test-only executable wrappers use Unix shell shebangs and symlinks;
  # this does not claim Windows or real OpenSSH/SDK loopback coverage in CI.
  if host_machine.system() != 'windows'
    test(
      's3-loopback-support', python,
      args: ['-B', files('tests/test_s3_loopback_support.py')],
      timeout: replay_timeout,
    )
  endif

  test(
    'incremental-sync-s3', python,
    args: ['-B', files('tests/run_incremental_s3.py'), quint.full_path(),
           files('spec/incremental_s3_rules.qnt')] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )

  test(
    'quint-incremental-native', python,
    args: ['-B', trace_interpreter, quint.full_path(), private_python_core, lmdb_inventory,
           files('spec/incremental_native_histories.qnt', 'spec/incremental_native_rules.qnt'),
           '--quint-module', files('spec/incremental_native_histories.qnt'),
           '--quint-module', files('spec/file_transfer_rules.qnt'),
           '--quint-module', files('spec/transfer_histories.qnt'),
           '--quint-module', files('spec/transfer_rules.qnt'),
           '--quint-module', files('spec/transfer_fixture.qnt')] + quint_args,
    timeout: replay_timeout,
  )

  # Instrument the test copies only, never the installed library.
  cas_pack_test = executable('cas_pack', 'tests/cas_pack.c', dependencies: [dml_dep, lmdb_proj.get_variable('lmdb_dep')])
  cas_pack_fault_subject = static_library('cas_pack_fault_subject', 'src/cas_pack.c',
    include_directories: dml_inc, dependencies: vendor_headers,
    c_args: ['-DDML_CAS_PACK_TEST'])
  cas_pack_fault_test = executable('cas_pack_faults', 'tests/cas_pack.c',
    objects: cas_pack_fault_subject.extract_all_objects(recursive: false),
    dependencies: [dml_dep, lmdb_proj.get_variable('lmdb_dep')])
  cas_pack_reduced_subject = static_library('cas_pack_reduced_subject', 'src/cas_pack.c',
    include_directories: dml_inc, dependencies: vendor_headers,
    c_args: ['-DDML_CAS_PACK_MAP_SIZE=65536'])
  cas_pack_reduced_test = executable('cas_pack_reduced', 'tests/cas_pack.c',
    objects: cas_pack_reduced_subject.extract_all_objects(recursive: false),
    dependencies: [dml_dep, lmdb_proj.get_variable('lmdb_dep')])
  cas_pack_bounds_subject = static_library('cas_pack_bounds_subject', 'src/cas_pack.c',
    include_directories: dml_inc, dependencies: vendor_headers,
    c_args: ['-DDML_CAS_PACK_INDEX_MAX=432', '-DDML_CAS_PACK_TAIL_MAX=476'])
  cas_pack_bounds_test = executable('cas_pack_bounds', 'tests/cas_pack.c',
    objects: cas_pack_bounds_subject.extract_all_objects(recursive: false),
    dependencies: [dml_dep, lmdb_proj.get_variable('lmdb_dep')])
  test('native-cas-pack-vectors', python,
    args: ['-B', files('tests/pack_vectors.py'), cas_pack_test, cas_pack_fault_test, cas_pack_reduced_test, cas_pack_bounds_test], timeout: 300)

  structured_subject = static_library(
    'structured_subject', 'src/structured.c',
    include_directories: [dml_inc, structured_inc],
    dependencies: vendor_headers,
    c_args: ['-DDML_STRUCTURED_TEST_ALLOCATOR'],
  )
  structured_test = executable(
    'structured', 'tests/structured.c',
    objects: structured_subject.extract_all_objects(recursive: false),
    dependencies: dml_dep,
  )
  test('native-structured', structured_test, timeout: 120)

  operation_subject = static_library(
    'operation_subject', 'src/operation.c',
    include_directories: dml_inc,
    dependencies: vendor_headers,
    c_args: ['-DDML_OPERATION_TEST_ALLOCATOR'],
  )
  operation_test = executable(
    'operation', 'tests/operation.c',
    objects: operation_subject.extract_all_objects(recursive: false),
    dependencies: dml_dep,
  )
  test('native-operation', operation_test, timeout: 120)
  operation_state_subject = static_library(
    'operation_state_subject', 'src/operation_state.c', 'src/fs_identity.c',
    include_directories: dml_inc,
    dependencies: vendor_headers,
    c_args: ['-DDML_OPERATION_STATE_TEST'],
  )
  operation_state_test = executable(
    'operation_state', 'tests/operation_state.c',
    objects: operation_state_subject.extract_all_objects(recursive: false),
    dependencies: dml_dep,
  )
  test('native-operation-state', operation_state_test, timeout: 180)

  cas_subject = static_library(
    'cas_subject', ['src/cas_metadata.c', 'src/cas_frames.c', 'src/cas_publish.c', 'src/cas_admin.c', 'src/cas_gc.c'],
    include_directories: dml_inc,
    dependencies: vendor_headers,
    c_args: ['-DDML_CAS_TEST_ALLOCATOR'],
  )
  cas_fault_header = meson.current_source_dir() / 'tests/cas_faults.h'
  cas_force_header = ['-include', cas_fault_header]
  if meson.get_compiler('c').get_argument_syntax() == 'msvc'
    cas_force_header = ['/FI' + cas_fault_header]
  endif
  cas_graph_subject = static_library(
    'cas_graph_subject', 'src/commit_graph.c',
    include_directories: dml_inc,
    dependencies: vendor_headers,
    c_args: ['-Dmdb_env_create=dml_cas_env_create', '-Dmdb_env_set_mapsize=dml_cas_mapsize',
      '-Dmdb_env_open=dml_cas_env_open', '-Dmdb_env_close=dml_cas_env_close',
      '-Dmdb_txn_begin=dml_cas_begin', '-Dmdb_dbi_open=dml_cas_dbi',
      '-Dmdb_get=dml_cas_get', '-Dmdb_put=dml_cas_put', '-Dmdb_txn_commit=dml_cas_commit',
      '-Dmdb_cursor_open=dml_cas_cursor_open', '-Dmdb_cursor_get=dml_cas_cursor_get'] + cas_force_header,
  )
  cas_test = executable(
    'cas_metadata', 'tests/cas_metadata.c',
    objects: [cas_subject.extract_all_objects(recursive: false),
              cas_graph_subject.extract_all_objects(recursive: false)],
    dependencies: [dml_dep, lmdb_proj.get_variable('lmdb_dep')],
  )
  test('native-cas-metadata', python,
    args: ['-B', files('tests/run_sync_driver_native.py'), cas_test.full_path()],
    depends: cas_test, timeout: 180)
  repack_subject = static_library('repack_subject', 'src/cas_repack.c',
    include_directories: dml_inc, dependencies: vendor_headers,
    c_args: ['-DDML_CAS_REPACK_TEST'])
  repack_test = executable('cas_repack', 'tests/cas_repack.c',
    objects: [repack_subject.extract_all_objects(recursive: false),
              cas_subject.extract_all_objects(recursive: false),
              cas_graph_subject.extract_all_objects(recursive: false)],
    dependencies: [dml_dep, lmdb_proj.get_variable('lmdb_dep')])
  test('native-cas-repack', python,
    args: ['-B', files('tests/run_sync_driver_native.py'), repack_test.full_path()],
    depends: repack_test, timeout: 300)

  fault_header = meson.current_source_dir() / 'tests/fault_allocators.h'
  force_fault_header = ['-include', fault_header]
  if meson.get_compiler('c').get_argument_syntax() == 'msvc'
    force_fault_header = ['/FI' + fault_header]
  endif
  dependency_fault_header = meson.current_source_dir() / 'tests/dependencies_faults.h'
  dependency_force_header = ['-include', dependency_fault_header]
  if meson.get_compiler('c').get_argument_syntax() == 'msvc'
    dependency_force_header = ['/FI' + dependency_fault_header]
  endif
  dependency_fault_subject = static_library(
    'dependency_fault_subject', 'src/object.c',
    include_directories: dml_inc,
    c_args: dependency_force_header,
  )
  dependencies_test = executable(
    'dependencies', 'tests/dependencies.c',
    objects: dependency_fault_subject.extract_all_objects(recursive: false),
    c_args: ['-DDML_DEPENDENCY_FAULT_TEST'],
    dependencies: dml_dep,
  )
  test('native-dependencies', dependencies_test, timeout: 120)
  multiset_test = executable('multiset', 'tests/installed_multiset.c', dependencies: dml_dep)
  test('native-multiset', python,
    args: ['-B', files('tests/run_sync_driver_native.py'), multiset_test.full_path()],
    depends: multiset_test, timeout: 120)

  export_force_header = ['-include', meson.current_source_dir() / 'tests/export_faults.h']
  if meson.get_compiler('c').get_id() == 'msvc'
    export_force_header = ['/FI' + meson.current_source_dir() / 'tests/export_faults.h']
  endif
  export_binaries = []
  foreach variant : ['full', 'small-map', 'small-total', 'small-count', 'memory']
    export_bounds = []
    if variant == 'small-map'
      export_bounds = ['-DDML_GRAPH_MAP_SIZE=8192']
    elif variant == 'small-total'
      export_bounds = ['-DDML_EXPORT_TOTAL_LIMIT=100']
    elif variant == 'small-count'
      export_bounds = ['-DDML_EXPORT_COUNT_LIMIT=3']
    elif variant == 'memory'
      export_bounds = ['-DDML_GRAPH_MAP_SIZE=8388608']
    endif
    export_subject = static_library(
      'export_subject_' + variant, 'src/transfer_export.c', 'src/commit_graph.c',
      include_directories: dml_inc, dependencies: vendor_headers,
      c_args: ['-D_POSIX_C_SOURCE=200809L',
        '-Dmdb_env_create=dml_export_env_create', '-Dmdb_env_open=dml_export_env_open',
        '-Dmdb_env_close=dml_export_env_close', '-Dmdb_env_set_mapsize=dml_export_mapsize',
        '-Dmdb_txn_begin=dml_export_begin', '-Dmdb_dbi_open=dml_export_dbi',
        '-Dmdb_get=dml_export_get', '-Dmdb_put=dml_export_put', '-Dmdb_txn_commit=dml_export_commit',
        '-Ddml_dependencies_open=dml_export_dependencies_open', '-Ddml_dependencies_next=dml_export_dependencies_next',
        '-Ddml_txn_borrow_object=dml_export_borrow'] + export_force_header + export_bounds)
    export_binary = executable('export_' + variant, 'tests/export_native.c',
      objects: export_subject.extract_all_objects(recursive: false),
      dependencies: [dml_dep, lmdb_proj.get_variable('lmdb_dep')])
    if variant != 'memory'
      export_binaries += export_binary
    endif
  endforeach
  test('native-snapshot-export', python,
    args: ['-B', files('tests/run_export_native.py')] + export_binaries, timeout: 120)
  test('quint-snapshot-export', python,
    args: ['-B', files('tests/run_snapshot_export.py'), quint.full_path(),
      files('spec/snapshot_export_rules.qnt')] + quint_args,
    env: binding_env, depends: public_python_core, timeout: replay_timeout)

  manifest_fault_header = meson.current_source_dir() / 'tests/manifest_faults.h'
  manifest_force_header = ['-include', manifest_fault_header]
  if meson.get_compiler('c').get_id() == 'msvc'
    manifest_force_header = ['/FI' + manifest_fault_header]
  endif
  manifest_binaries = []
  foreach variant : ['full', 'small-map', 'small-total', 'small-count', 'small-deps', 'small-manifest', 'memory']
    manifest_bounds = []
    if variant == 'small-total'
      manifest_bounds = ['-DDML_MANIFEST_TOTAL_LIMIT=100']
    elif variant == 'small-count'
      manifest_bounds = ['-DDML_MANIFEST_COUNT_LIMIT=3']
    elif variant == 'small-deps'
      manifest_bounds = ['-DDML_MANIFEST_DEPENDENCY_LIMIT=3']
    elif variant == 'small-manifest'
      manifest_bounds = ['-DDML_MANIFEST_BYTE_LIMIT=100']
    elif variant == 'memory'
      manifest_bounds = ['-DDML_GRAPH_MAP_SIZE=8388608']
    endif
    manifest_subject = static_library(
      'manifest_subject_' + variant, 'src/manifest.c', 'src/commit_graph.c',
      include_directories: dml_inc, dependencies: vendor_headers,
      c_args: ['-D_POSIX_C_SOURCE=200809L',
        '-Dmdb_env_create=dml_manifest_env_create', '-Dmdb_env_open=dml_manifest_env_open',
        '-Dmdb_env_close=dml_manifest_env_close', '-Dmdb_env_set_mapsize=dml_manifest_mapsize',
        '-Dmdb_txn_begin=dml_manifest_begin', '-Dmdb_dbi_open=dml_manifest_dbi',
        '-Dmdb_get=dml_manifest_get', '-Dmdb_put=dml_manifest_put',
        '-Dmdb_txn_commit=dml_manifest_commit'] + manifest_force_header + manifest_bounds)
    manifest_binary = executable('manifest_' + variant, 'tests/manifest_native.c',
      objects: manifest_subject.extract_all_objects(recursive: false),
      dependencies: [dml_dep, lmdb_proj.get_variable('lmdb_dep')])
    if variant != 'memory'
      manifest_binaries += manifest_binary
    endif
  endforeach
  test('native-manifest', python,
    args: ['-B', files('tests/run_manifest_native.py')] + manifest_binaries, timeout: 180)

  history_fault_header = meson.current_source_dir() / 'tests/history_faults.h'
  history_force_header = ['-include', history_fault_header]
  if meson.get_compiler('c').get_id() == 'msvc'
    history_force_header = ['/FI' + history_fault_header]
  endif
  history_binaries = []
  foreach variant : ['full', 'small-map', 'small-bytes', 'small-count', 'small-edges', 'small-pending', 'memory']
    history_bounds = []
    if variant == 'small-map'
      # Sixteen pages even at LMDB's 32-KiB page-size ceiling: leave room for
      # the small walks' copy-on-write/free-list pages before deep exhaustion.
      history_bounds = ['-DDML_GRAPH_MAP_SIZE=524288']
    elif variant == 'small-bytes'
      history_bounds = ['-DDML_HISTORY_BYTE_LIMIT=200']
    elif variant == 'small-count'
      history_bounds = ['-DDML_HISTORY_VISIT_LIMIT=128']
    elif variant == 'small-edges'
      history_bounds = ['-DDML_HISTORY_EDGE_LIMIT=128']
    elif variant == 'small-pending'
      history_bounds = ['-DDML_GRAPH_PENDING_LIMIT=128']
    elif variant == 'memory'
      history_bounds = ['-DDML_GRAPH_MAP_SIZE=8388608']
    endif
    history_subject = static_library(
      'history_subject_' + variant, 'src/history.c', 'src/commit_graph.c',
      include_directories: dml_inc,
      dependencies: vendor_headers,
      c_args: ['-D_POSIX_C_SOURCE=200809L',
               '-Dmdb_env_create=dml_history_env_create', '-Dmdb_env_open=dml_history_env_open',
               '-Dmdb_env_close=dml_history_env_close', '-Dmdb_env_set_mapsize=dml_history_set_mapsize',
               '-Dmdb_txn_begin=dml_history_txn_begin', '-Dmdb_dbi_open=dml_history_dbi_open',
               '-Dmdb_get=dml_history_get', '-Dmdb_put=dml_history_put', '-Dmdb_del=dml_history_del',
               '-Dmdb_txn_commit=dml_history_commit', '-Ddml_txn_borrow_object=dml_history_borrow'] +
              history_force_header + history_bounds,
    )
    history_binary = executable(
      'history_' + variant, 'tests/history.c',
      objects: history_subject.extract_all_objects(recursive: false),
      dependencies: [dml_dep, lmdb_proj.get_variable('lmdb_dep')],
    )
    # The memory-check executable runs the full suite with a test-only smaller
    # map, avoiding repeated 8-GiB shadow-map initialization under Valgrind.
    if variant != 'memory'
      history_binaries += history_binary
    endif
  endforeach
  test('native-history', python,
    args: ['-B', files('tests/run_history_native.py')] + history_binaries,
    timeout: 120,
  )
  test('quint-history', python,
    args: ['-B', files('tests/run_history.py'), quint.full_path(),
           files('spec/history_rules.qnt')] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )

  test('quint-merge', python,
    args: ['-B', files('tests/run_merge.py'), quint.full_path(),
           files('spec/merge_rules.qnt')] + quint_args,
    env: binding_env, depends: public_python_core, timeout: replay_timeout)

  merge_fault_header = meson.current_source_dir() / 'tests/merge_faults.h'
  merge_force_header = ['-include', merge_fault_header]
  if meson.get_compiler('c').get_id() == 'msvc'
    merge_force_header = ['/FI' + merge_fault_header]
  endif
  merge_repo_subject = static_library('merge_repo_subject', 'src/repo.c',
    include_directories: dml_inc, dependencies: vendor_headers,
    c_args: ['-D_XOPEN_SOURCE=700', '-Dmdb_put=dml_merge_repo_put', '-Dmdb_txn_commit=dml_merge_repo_commit'] + merge_force_header)
  merge_binaries = []
  foreach variant : ['full', 'memory', 'nodes', 'edges', 'depth', 'bytes', 'pending', 'map', 'names', 'output']
    merge_bounds = []
    if variant == 'nodes'
      merge_bounds = ['-DDML_MERGE_NODE_LIMIT=128']
    elif variant == 'edges'
      merge_bounds = ['-DDML_MERGE_EDGE_LIMIT=128']
    elif variant == 'depth'
      merge_bounds = ['-DDML_MERGE_DEPTH_LIMIT=128']
    elif variant == 'bytes'
      merge_bounds = ['-DDML_MERGE_BYTE_LIMIT=200']
    elif variant == 'pending'
      merge_bounds = ['-DDML_GRAPH_PENDING_LIMIT=128']
    elif variant == 'map'
      merge_bounds = ['-DDML_GRAPH_MAP_SIZE=16384']
    elif variant == 'names'
      merge_bounds = ['-DDML_MERGE_NAME_LIMIT=4']
    elif variant == 'output'
      merge_bounds = ['-DDML_MERGE_RECORD_LIMIT=128']
    elif variant == 'memory'
      merge_bounds = ['-DDML_GRAPH_MAP_SIZE=8388608']
    endif
    merge_fault_args = []
    merge_objects = []
    merge_test_source = 'tests/merge_bounds.c'
    if variant == 'full' or variant == 'memory'
      merge_fault_args = ['-DDML_MERGE_FAULT_LIBC',
        '-Dmdb_env_create=dml_merge_env_create', '-Dmdb_env_open=dml_merge_env_open',
        '-Dmdb_env_set_mapsize=dml_merge_set_mapsize', '-Dmdb_txn_begin=dml_merge_txn_begin',
        '-Dmdb_dbi_open=dml_merge_dbi_open', '-Dmdb_get=dml_merge_get', '-Dmdb_put=dml_merge_put',
        '-Dmdb_del=dml_merge_del', '-Dmdb_cursor_open=dml_merge_cursor_open',
        '-Dmdb_cursor_get=dml_merge_cursor_get', '-Dmdb_txn_commit=dml_merge_commit',
        '-Ddml_txn_borrow_object=dml_merge_borrow'] + merge_force_header
      merge_objects = [merge_repo_subject.extract_all_objects(recursive: false)]
      merge_test_source = 'tests/merge.c'
    endif
    merge_subject = static_library('merge_subject_' + variant, 'src/merge.c', 'src/commit_graph.c',
      include_directories: dml_inc, dependencies: vendor_headers, c_args: ['-D_POSIX_C_SOURCE=200809L'] + merge_bounds + merge_fault_args)
    merge_test_args = variant == 'map' ? ['-DDML_MERGE_TEST_MAP'] : []
    if variant == 'names' or variant == 'output'
      merge_test_args += ['-DDML_MERGE_TEST_TREES']
    endif
    merge_binary = executable('merge_' + variant, merge_test_source,
      objects: [merge_subject.extract_all_objects(recursive: false)] + merge_objects,
      c_args: merge_test_args, dependencies: [dml_dep, lmdb_proj.get_variable('lmdb_dep')])
    if variant != 'memory'
      merge_binaries += merge_binary
    endif
  endforeach
  test('native-merge', python,
    args: ['-B', files('tests/run_merge_native.py')] + merge_binaries, timeout: 180)

  profile_fault_header = meson.current_source_dir() / 'tests/profile_faults.h'
  profile_force_header = ['-include', profile_fault_header]
  if meson.get_compiler('c').get_argument_syntax() == 'msvc'
    profile_force_header = ['/FI' + profile_fault_header]
  endif
  profile_binaries = []
  foreach variant : ['full', 'visits', 'edges', 'depth', 'bytes', 'record', 'steps', 'provenance', 'map']
    profile_args = []
    profile_test_source = 'tests/profile_bounds.c'
    if variant == 'full'
      profile_test_source = 'tests/profile.c'
      profile_args = [
        '-Dmdb_env_create=dml_profile_env_create', '-Dmdb_env_open=dml_profile_env_open',
        '-Dmdb_env_set_mapsize=dml_profile_set_mapsize', '-Dmdb_txn_begin=dml_profile_txn_begin',
        '-Dmdb_dbi_open=dml_profile_dbi_open', '-Dmdb_get=dml_profile_get',
        '-Dmdb_put=dml_profile_put', '-Dmdb_txn_commit=dml_profile_commit',
        '-Ddml_txn_borrow_object=dml_profile_borrow',
        '-Ddml_object_view_binding=dml_profile_scan_binding'] + profile_force_header
    elif variant == 'visits'
      profile_args = ['-DDML_PROFILE_VISIT_LIMIT=32']
    elif variant == 'edges'
      profile_args = ['-DDML_PROFILE_EDGE_LIMIT=32']
    elif variant == 'depth'
      profile_args = ['-DDML_PROFILE_DEPTH_LIMIT=32']
    elif variant == 'bytes'
      profile_args = ['-DDML_PROFILE_BYTE_LIMIT=128']
    elif variant == 'record'
      profile_args = ['-DDML_PROFILE_RECORD_LIMIT=32']
    elif variant == 'steps'
      profile_args = ['-DDML_PROFILE_STEP_LIMIT=32']
    elif variant == 'provenance'
      profile_args = ['-DDML_PROFILE_PROVENANCE_LIMIT=32']
    elif variant == 'map'
      profile_args = ['-DDML_GRAPH_MAP_SIZE=16384']
    endif
    profile_subject = static_library('profile_subject_' + variant,
      'src/profile.c', 'src/checked_dag.c', 'src/commit_graph.c',
      include_directories: dml_inc, dependencies: vendor_headers,
      c_args: ['-D_POSIX_C_SOURCE=200809L'] + profile_args)
    profile_test_args = []
    if variant == 'map'
      profile_test_args = ['-DDML_PROFILE_TEST_MAP']
    elif variant == 'provenance'
      profile_test_args = ['-DDML_PROFILE_TEST_PROVENANCE']
    endif
    profile_binary = executable('profile_' + variant, profile_test_source,
      objects: profile_subject.extract_all_objects(recursive: false),
      c_args: profile_test_args,
      dependencies: [dml_dep, lmdb_proj.get_variable('lmdb_dep')])
    profile_binaries += profile_binary
  endforeach
  test('native-profile', python,
    args: ['-B', files('tests/run_profile_native.py')] + profile_binaries, timeout: 180)

  builtin_fault_header = meson.current_source_dir() / 'tests/builtin_faults.h'
  builtin_force_header = ['-include', builtin_fault_header]
  if meson.get_compiler('c').get_argument_syntax() == 'msvc'
    builtin_force_header = ['/FI' + builtin_fault_header]
  endif
  builtin_repo_subject = static_library('builtin_repo_subject', 'src/repo.c',
    include_directories: dml_inc, dependencies: vendor_headers,
    c_args: ['-D_XOPEN_SOURCE=700', '-Dmdb_put=dml_builtin_put'] + builtin_force_header)
  builtin_subject = static_library('builtin_subject',
    'src/builtin.c', 'src/checked_dag.c', 'src/commit_graph.c',
    include_directories: dml_inc, dependencies: vendor_headers,
    c_args: ['-D_POSIX_C_SOURCE=200809L', '-DDML_BUILTIN_FAULT_LIBC',
      '-Ddml_datum_encode=dml_builtin_datum_encode', '-Ddml_object_encode=dml_builtin_object_encode',
      '-Dmdb_get=dml_builtin_get', '-Dmdb_put=dml_builtin_put', '-Dmdb_txn_commit=dml_builtin_commit'] + builtin_force_header)
  builtin_full = executable('builtin_full', 'tests/builtin.c',
    objects: [builtin_subject.extract_all_objects(recursive: false), builtin_repo_subject.extract_all_objects(recursive: false)],
    dependencies: [dml_dep, lmdb_proj.get_variable('lmdb_dep')])
  test('native-builtin', python, args: ['-B', files('tests/run_builtin_native.py'), builtin_full], timeout: 180)

  calls_fault_header = meson.current_source_dir() / 'tests/calls_faults.h'
  calls_force_header = ['-include', calls_fault_header]
  if meson.get_compiler('c').get_argument_syntax() == 'msvc'
    calls_force_header = ['/FI' + calls_fault_header]
  endif
  calls_repo_subject = static_library('calls_repo_subject', 'src/repo.c',
    include_directories: dml_inc, dependencies: vendor_headers,
    c_args: ['-D_XOPEN_SOURCE=700', '-Dmdb_put=dml_calls_put',
      '-Dmdb_txn_commit=dml_calls_commit'] + calls_force_header)
  calls_subject = static_library('calls_subject', 'src/calls.c', 'src/checked_dag.c', 'src/commit_graph.c',
    include_directories: dml_inc, dependencies: vendor_headers,
    c_args: ['-D_POSIX_C_SOURCE=200809L', '-DDML_CALLS_FAULT_LIBC',
      '-Ddml_datum_encode=dml_calls_datum_encode', '-Ddml_object_encode=dml_calls_object_encode',
      '-Dmdb_get=dml_calls_get', '-Dmdb_put=dml_calls_put', '-Dmdb_txn_commit=dml_calls_commit'] + calls_force_header)
  calls_full = executable('calls_full', 'tests/calls.c',
    objects: [calls_subject.extract_all_objects(recursive: false), calls_repo_subject.extract_all_objects(recursive: false)],
    dependencies: [dml_dep, lmdb_proj.get_variable('lmdb_dep')])
  test('native-calls', python, args: ['-B', files('tests/run_calls_native.py'), calls_full], timeout: 180)

  author_fault_header = meson.current_source_dir() / 'tests/author_faults.h'
  author_force_header = ['-include', author_fault_header]
  if meson.get_compiler('c').get_argument_syntax() == 'msvc'
    author_force_header = ['/FI' + author_fault_header]
  endif
  author_subject = static_library('author_subject',
    'src/author.c', 'src/profile.c', 'src/checked_dag.c', 'src/commit_graph.c',
    include_directories: dml_inc, dependencies: vendor_headers,
    c_args: ['-D_POSIX_C_SOURCE=200809L',
      '-Ddml_datum_encode=dml_author_datum_encode', '-Ddml_object_encode=dml_author_object_encode',
      '-Ddml_txn_put_datum=dml_author_put_datum', '-Ddml_txn_put_object=dml_author_put_object'] + author_force_header)
  author_binaries = [executable('author_full', 'tests/author.c',
    objects: author_subject.extract_all_objects(recursive: false),
    dependencies: [dml_dep, lmdb_proj.get_variable('lmdb_dep')])]
  foreach variant : ['values', 'members', 'depth', 'bytes', 'record', 'record_small']
    author_kind = variant == 'record_small' ? 'record' : variant
    author_limit = variant == 'bytes' or variant == 'record' ? '128' : '32'
    author_bounds_subject = static_library('author_subject_' + variant, 'src/author.c',
      include_directories: dml_inc, dependencies: vendor_headers,
      c_args: ['-DDML_AUTHOR_' + author_kind.to_upper().replace('VALUES', 'VALUE').replace('MEMBERS', 'MEMBER').replace('BYTES', 'BYTE') + '_LIMIT=' + author_limit])
    author_binaries += executable('author_' + variant, 'tests/author_bounds.c',
      objects: author_bounds_subject.extract_all_objects(recursive: false),
      c_args: ['-DDML_AUTHOR_TEST_' + author_kind.to_upper()], dependencies: dml_dep)
  endforeach
  test('native-author', python,
    args: ['-B', files('tests/run_author_native.py')] + author_binaries, timeout: 180)

  author_wip_fault_header = meson.current_source_dir() / 'tests/author_wip_faults.h'
  author_wip_force_header = ['-include', author_wip_fault_header]
  if meson.get_compiler('c').get_argument_syntax() == 'msvc'
    author_wip_force_header = ['/FI' + author_wip_fault_header]
  endif
  author_wip_repo_subject = static_library('author_wip_repo_subject', 'src/repo.c',
    include_directories: dml_inc, dependencies: vendor_headers,
    c_args: ['-D_XOPEN_SOURCE=700', '-Dmdb_txn_commit=dml_author_wip_repo_commit'] + author_wip_force_header)
  author_wip_subject = static_library('author_wip_subject',
    'src/author_wip.c', 'src/author_finalize.c', 'src/author.c', 'src/profile.c', 'src/checked_dag.c', 'src/commit_graph.c',
    include_directories: dml_inc, dependencies: vendor_headers,
    c_args: ['-D_POSIX_C_SOURCE=200809L', '-DDML_AUTHOR_WIP_FAULT_LIBC',
      '-Ddml_datum_encode=dml_author_wip_datum_encode', '-Ddml_object_encode=dml_author_wip_object_encode',
      '-Ddml_txn_put_datum=dml_author_wip_put_datum', '-Ddml_txn_put_object=dml_author_wip_put_object',
      '-Ddml_txn_ref_update_expected=dml_author_wip_update',
      '-Dmdb_get=dml_author_wip_scratch_get', '-Dmdb_put=dml_author_wip_scratch_put'] + author_wip_force_header)
  author_wip_binaries = [executable('author_wip_full', 'tests/author_wip.c',
    objects: [author_wip_subject.extract_all_objects(recursive: false),
      author_wip_repo_subject.extract_all_objects(recursive: false)],
    dependencies: [dml_dep, lmdb_proj.get_variable('lmdb_dep')])]
  foreach variant : ['values', 'members', 'depth', 'bytes', 'record', 'pins']
    author_wip_kind = variant.to_upper().replace('VALUES', 'VALUE').replace('MEMBERS', 'MEMBER').replace('BYTES', 'BYTE')
    author_wip_kind = variant == 'pins' ? 'PIN' : author_wip_kind
    author_wip_limit = variant == 'bytes' ? '512' : '32'
    if variant == 'pins'
      author_wip_limit = '2'
    endif
    author_wip_bounds_subject = static_library('author_wip_subject_' + variant, 'src/author_wip.c',
      include_directories: dml_inc, dependencies: vendor_headers,
      c_args: ['-DDML_AUTHOR_' + author_wip_kind + '_LIMIT=' + author_wip_limit])
    author_wip_binaries += executable('author_wip_' + variant, 'tests/author_wip_bounds.c',
      objects: author_wip_bounds_subject.extract_all_objects(recursive: false),
      c_args: ['-DDML_AUTHOR_TEST_' + variant.to_upper()], dependencies: dml_dep)
  endforeach
  test('native-author-wip', python,
    args: ['-B', files('tests/run_author_wip_native.py')] + author_wip_binaries, timeout: 240)

  author_finalize_binaries = []
  foreach variant : ['parents', 'values', 'bytes', 'pins']
    terminal_kind = 'PIN'
    terminal_limit = '0'
    if variant == 'parents'
      terminal_kind = 'PARENT'
    elif variant == 'values'
      terminal_kind = 'VALUE'
      terminal_limit = '2'
    elif variant == 'bytes'
      terminal_kind = 'BYTE'
      terminal_limit = '128'
    endif
    terminal_subject = static_library('author_finalize_subject_' + variant,
      'src/author_wip.c', 'src/author_finalize.c',
      include_directories: dml_inc, dependencies: vendor_headers,
      c_args: ['-DDML_AUTHOR_' + terminal_kind + '_LIMIT=' + terminal_limit])
    author_finalize_binaries += executable('author_finalize_' + variant,
      'tests/author_finalize_bounds.c', objects: terminal_subject.extract_all_objects(recursive: false),
      c_args: ['-DDML_AUTHOR_TEST_' + variant.to_upper()], dependencies: dml_dep)
  endforeach
  test('native-author-finalize-bounds', python,
    args: ['-B', files('tests/run_author_finalize_native.py')] + author_finalize_binaries, timeout: 120)

  receipts_test = executable('receipts', 'tests/installed_receipts.c', dependencies: dml_dep)
  test('native-receipts', receipts_test, timeout: 120)

  maintenance_fault_subject = static_library(
    'maintenance_fault_subject', 'src/repo.c', 'src/receipt.c', 'src/repo_check.c',
    include_directories: dml_inc,
    dependencies: vendor_headers,
    c_args: ['-DDML_TEST_MALLOC=dml_maintenance_malloc', '-DDML_TEST_CALLOC=dml_maintenance_calloc',
             '-DDML_TEST_REALLOC=dml_maintenance_realloc', '-Dmdb_dbi_flags=dml_maintenance_flags',
             '-Dmdb_stat=dml_maintenance_stat', '-Dmdb_env_info=dml_maintenance_info',
             '-Dmdb_cursor_open=dml_maintenance_cursor_open',
             '-Dmdb_cursor_get=dml_maintenance_cursor_get', '-Dmdb_env_copy2=dml_maintenance_copy'] + force_fault_header,
  )
  repo_maintenance = executable(
    'repo_maintenance', 'tests/repo_maintenance.c',
    objects: maintenance_fault_subject.extract_all_objects(recursive: false),
    dependencies: [dml_dep, lmdb_proj.get_variable('lmdb_dep')],
  )
  test(
    'native-repo-maintenance', python,
    args: ['-c', '''
from pathlib import Path
import subprocess
import sys
import tempfile

with tempfile.TemporaryDirectory() as tmp:
    subprocess.run([sys.argv[1], Path(tmp)], check=True)
''', repo_maintenance],
  )

  tag_fault_header = meson.current_source_dir() / 'tests/local_tags_faults.h'
  tag_force_header = ['-include', tag_fault_header]
  if meson.get_compiler('c').get_argument_syntax() == 'msvc'
    tag_force_header = ['/FI' + tag_fault_header]
  endif
  local_tags_fault_subject = static_library(
    'local_tags_fault_subject', 'src/repo.c', 'src/receipt.c',
    include_directories: dml_inc,
    dependencies: vendor_headers,
    c_args: ['-Dmdb_put=dml_tag_fault_put', '-Dmdb_del=dml_tag_fault_del',
             '-Dmdb_cursor_open=dml_tag_fault_cursor_open',
             '-Dmdb_cursor_get=dml_tag_fault_cursor_get'] + tag_force_header,
  )
  local_tags = executable(
    'local_tags', 'tests/local_tags.c',
    objects: local_tags_fault_subject.extract_all_objects(recursive: false),
    dependencies: [dml_dep, lmdb_proj.get_variable('lmdb_dep')],
  )
  test(
    'native-local-tags', python,
    args: ['-c', '''
from pathlib import Path
import subprocess
import sys
import tempfile
with tempfile.TemporaryDirectory() as tmp:
    subprocess.run([sys.argv[1], Path(tmp)], check=True)
''', local_tags],
  )

  native_index_error = executable(
    'native_index_error', 'tests/native_index_error.c',
    objects: local_tags_fault_subject.extract_all_objects(recursive: false),
    dependencies: [dml_dep, lmdb_proj.get_variable('lmdb_dep')],
  )
  test(
    'native-index-error', python,
    args: ['-c', '''
from pathlib import Path
import subprocess
import sys
import tempfile
with tempfile.TemporaryDirectory() as tmp:
    subprocess.run([sys.argv[1], Path(tmp)], check=True)
''', native_index_error],
  )

  typed_tracking = executable(
    'typed_tracking', 'tests/typed_tracking.c',
    objects: local_tags_fault_subject.extract_all_objects(recursive: false),
    dependencies: [dml_dep, lmdb_proj.get_variable('lmdb_dep')],
  )
  test(
    'native-typed-tracking', python,
    args: ['-c', '''
from pathlib import Path
import subprocess
import sys
import tempfile
with tempfile.TemporaryDirectory() as tmp:
    subprocess.run([sys.argv[1], Path(tmp)], check=True)
''', typed_tracking],
  )

  guarded_refs_header = meson.current_source_dir() / 'tests/guarded_refs_faults.h'
  guarded_refs_force_header = ['-include', guarded_refs_header]
  if meson.get_compiler('c').get_argument_syntax() == 'msvc'
    guarded_refs_force_header = ['/FI' + guarded_refs_header]
  endif
  guarded_refs_subject = static_library(
    'guarded_refs_subject', 'src/repo.c', 'src/receipt.c', 'src/object.c',
    include_directories: dml_inc,
    dependencies: vendor_headers,
    c_args: ['-Dmdb_put=dml_guard_put',
             '-Dmdb_del=dml_guard_del', '-Dmdb_txn_commit=dml_guard_commit',
             '-Dmdb_cursor_open=dml_guard_cursor_open',
             '-Dmdb_cursor_get=dml_guard_cursor_get', '-Dmdb_dbi_flags=dml_guard_flags'] + guarded_refs_force_header,
  )
  guarded_refs = executable(
    'guarded_refs', 'tests/guarded_refs.c',
    objects: guarded_refs_subject.extract_all_objects(recursive: false),
    dependencies: [dml_dep, lmdb_proj.get_variable('lmdb_dep')],
  )
  test(
    'native-guarded-refs', python,
    args: ['-c', '''
from pathlib import Path
import subprocess
import sys
import tempfile
with tempfile.TemporaryDirectory() as tmp:
    subprocess.run([sys.argv[1], Path(tmp)], check=True)
''', guarded_refs],
    timeout: 120,
  )

  repo_check_fault_subject = static_library(
    'repo_check_fault_subject', 'src/repo_check.c', 'src/object_id.c', 'src/repo.c', 'src/receipt.c',
    include_directories: dml_inc,
    dependencies: vendor_headers,
    c_args: ['-DDML_TEST_MALLOC=dml_check_fault_malloc', '-DDML_TEST_REALLOC=dml_check_fault_realloc',
             '-Dmdb_del=dml_check_fault_del', '-Dmdb_cursor_open=dml_check_fault_cursor_open',
             '-Dmdb_cursor_get=dml_check_fault_cursor_get'] + force_fault_header,
  )
  repo_check = executable(
    'repo_check', 'tests/repo_check.c',
    objects: repo_check_fault_subject.extract_all_objects(recursive: false),
    dependencies: [dml_dep, lmdb_proj.get_variable('lmdb_dep')],
  )
  test(
    'native-repo-integrity', python,
    args: ['-c', '''
from pathlib import Path
import subprocess
import sys
import tempfile

with tempfile.TemporaryDirectory() as tmp:
    subprocess.run([sys.argv[1], Path(tmp)], check=True)
''', repo_check],
  )

  transfer_file_boundaries = executable(
    'transfer_file_boundaries', 'tests/transfer_file_boundaries.c',
    dependencies: [dml_dep, lmdb_proj.get_variable('lmdb_dep')],
  )
  test(
    'native-file-transfer-boundaries', python,
    args: ['-c', '''
from pathlib import Path
import subprocess
import sys
import tempfile
with tempfile.TemporaryDirectory() as tmp:
    subprocess.run([sys.argv[1], Path(tmp)], check=True)
''', transfer_file_boundaries],
  )

  incremental_transfer_boundaries = executable(
    'incremental_transfer_boundaries', 'tests/incremental_transfer_boundaries.c',
    dependencies: [dml_dep, lmdb_proj.get_variable('lmdb_dep')],
  )
  test(
    'native-incremental-transfer-boundaries', python,
    args: ['-c', '''
from pathlib import Path
import subprocess
import sys
import tempfile
with tempfile.TemporaryDirectory() as tmp:
    subprocess.run([sys.argv[1], Path(tmp)], check=True)
''', incremental_transfer_boundaries],
  )

  provenance_handoff = executable(
    'provenance_handoff', 'examples/provenance_handoff.c',
    dependencies: dml_dep,
  )
  handoff_fixture = executable(
    'handoff_fixture', 'tests/handoff_fixture.c',
    dependencies: dml_dep,
  )
  test(
    'provenance-handoff', python,
    args: ['-B', files('tests/run_provenance_handoff.py'), quint.full_path(), provenance_handoff, handoff_fixture,
           files('spec/handoff_histories.qnt', 'spec/handoff_rules.qnt')] + quint_args,
    timeout: replay_timeout,
  )

  test(
    'incremental-sync-protocol', python,
    args: ['-B', files('tests/run_incremental_protocol.py'), quint.full_path(), lmdb_inventory,
           files('spec/incremental_protocol_rules.qnt')] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )

  test(
    'incremental-sync-filesystem', python,
    args: ['-B', files('tests/run_incremental_sync.py'), quint.full_path(), lmdb_inventory,
           files('spec/incremental_sync_rules.qnt')] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )

  test(
    'tag-transport-workflow', python,
    args: ['-B', files('tests/run_tag_transport.py'), quint.full_path(), lmdb_inventory,
           files('spec/tag_transport_workflow_rules.qnt'), '--ssh-exe', cli_ssh] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )

  test(
    'cas-tags-workflow', python,
    args: ['-B', files('tests/run_cas_tags.py'), quint.full_path(),
           files('spec/cas_tags_rules.qnt')] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )

  test(
    'adapter-tags-workflow', python,
    args: ['-B', files('tests/run_adapter_tags.py'), quint.full_path(),
           files('spec/adapter_tags_workflow_rules.qnt'), '--testnative-exe', adapter_testnative,
           '--testcas-exe', adapter_testcas] + quint_args,
    env: binding_env,
    depends: [public_python_core, adapter_testnative, adapter_testcas],
    timeout: replay_timeout,
  )

  test(
    'adapter-tags-smoke', python,
    args: ['-B', files('tests/adapter_tags_smoke.py'), '--testnative-exe', adapter_testnative,
           '--testcas-exe', adapter_testcas],
    env: binding_env,
    depends: [public_python_core, adapter_testnative, adapter_testcas],
    timeout: replay_timeout,
  )

  test(
    'porcelain-spike2-smoke', python,
    args: ['-B', files('tests/porcelain_spike2_smoke.py')],
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )
  test(
    'public-sync-driver-workflow', python,
    args: ['-B', files('tests/public_sync_driver_smoke.py')],
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )
  test(
    'porcelain-sync-workflow', python,
    args: ['-B', files('tests/run_porcelain_sync.py'), quint.full_path(), lmdb_inventory,
           files('spec/porcelain_sync_workflow_rules.qnt'), '--ssh-exe', cli_ssh,
           '--testnative-exe', adapter_testnative, '--testcas-exe', adapter_testcas,
           '--process-launcher', process_launcher] + quint_args,
    env: binding_env,
    depends: [public_python_core, adapter_testnative, adapter_testcas, cli_ssh, process_launcher],
    timeout: replay_timeout,
  )
  test(
    'tag-transport-smoke', python,
    args: ['-B', files('tests/tag_transport_smoke.py')],
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )

  test(
    'recorded-scale-ssh', python,
    args: ['-B', files('tests/run_recorded_scale_ssh.py'), quint.full_path(), files('examples/recorded_calls.py'),
           lmdb_inventory, files('spec/recorded_scale_ssh_histories.qnt', 'spec/recorded_scale_ssh_rules.qnt',
                                 'spec/recorded_transport_histories.qnt', 'spec/recorded_transport_rules.qnt')] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )

  test(
    'recorded-scale-tracked-receipt', python,
    args: ['-B', files('tests/run_recorded_scale_ssh.py'), quint.full_path(), files('examples/recorded_calls.py'),
           lmdb_inventory, files('spec/recorded_tracked_scale_receipt_histories.qnt',
                                 'spec/recorded_tracked_scale_receipt_rules.qnt',
                                 'spec/recorded_transport_histories.qnt', 'spec/recorded_transport_rules.qnt',
                                 'spec/recorded_scale_ssh_histories.qnt', 'spec/recorded_scale_ssh_rules.qnt')] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )

  test(
    'recorded-scale-path', python,
    args: ['-B', files('tests/run_recorded_scale_ssh.py'), quint.full_path(), files('examples/recorded_calls.py'),
           lmdb_inventory, files('spec/recorded_scale_path_histories.qnt', 'spec/recorded_scale_path_rules.qnt',
                                 'spec/recorded_transport_histories.qnt', 'spec/recorded_transport_rules.qnt',
                                 'spec/recorded_scale_ssh_histories.qnt', 'spec/recorded_scale_ssh_rules.qnt')] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )

  recorded_calls_modules = files('spec/recorded_calls_fixtures.qnt', 'spec/recorded_calls_stored_histories.qnt',
                                 'spec/recorded_calls_outbound_histories.qnt')
  test(
    'recorded-calls', python,
    args: ['-B', files('tests/run_recorded_calls.py'), quint.full_path(),
           files('examples/recorded_calls.py', 'spec/recorded_calls_histories.qnt', 'spec/recorded_calls_rules.qnt')]
          + recorded_calls_modules + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )

  # Keep the durable plan/receipt verdict input separate to bound replay time.
  test(
    'recorded-calls-durable', python,
    args: ['-B', files('tests/run_recorded_calls.py'), quint.full_path(),
           files('examples/recorded_calls.py', 'spec/recorded_calls_durable_histories.qnt',
                 'spec/recorded_calls_durable_rules.qnt', 'spec/recorded_calls_histories.qnt',
                 'spec/recorded_calls_rules.qnt', 'spec/recorded_calls_plan_histories.qnt',
                 'spec/recorded_calls_plan_rules.qnt', 'spec/recorded_calls_receipt_histories.qnt',
                 'spec/recorded_calls_receipt_rules.qnt')] + recorded_calls_modules + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )

  # Bound wide Linux verdicts independently of Meson's outer worker count.
  # Keep unmeasured macOS and the original Windows timeout workaround serial.
  recorded_call_slots_args = []
  if host_machine.system() == 'linux'
    recorded_call_slots_args = ['--suite-slots', meson.current_build_dir() / 'recorded-call-slots']
  endif
  adoption_fixture_modules = files('spec/recorded_calls_adoption_fixture.qnt', 'spec/recorded_calls_adoption_checks.qnt')
  foreach suite : ['reuse', 'selection', 'adoption', 'policy', 'intent', 'supersession', 'supersession-invalid',
                   'table-capacity', 'table-scope', 'intent-table-edit', 'intent-table-route', 'python', 'identity']
    extra_modules = []
    if suite in ['adoption', 'intent', 'supersession-invalid']
      extra_modules += adoption_fixture_modules
    endif
    if suite == 'adoption'
      extra_modules += files('spec/recorded_calls_adoption_validation.qnt')
    elif suite == 'supersession-invalid'
      extra_modules += files('spec/recorded_calls_intent_histories.qnt', 'spec/recorded_calls_intent_rules.qnt')
    elif suite in ['table-capacity', 'table-scope', 'intent-table-edit', 'intent-table-route']
      extra_modules += files('spec/recorded_calls_table_fixture.qnt')
      if suite == 'intent-table-edit'
        extra_modules += files('spec/recorded_calls_table_capacity_histories.qnt')
      endif
    endif
    module_suffix = suite.replace('-', '_')
    test(
      'recorded-calls-' + suite, python,
      args: ['-B', files('tests/run_recorded_calls.py'), quint.full_path(),
             files('examples/recorded_calls.py', 'spec/recorded_calls_' + module_suffix + '_histories.qnt',
                   'spec/recorded_calls_' + module_suffix + '_rules.qnt', 'spec/recorded_calls_histories.qnt',
                   'spec/recorded_calls_rules.qnt')] + recorded_calls_modules + extra_modules + quint_args
          + recorded_call_slots_args,
      env: binding_env,
      depends: public_python_core,
      is_parallel: host_machine.system() == 'linux',
      priority: 1,
      timeout: replay_timeout,
    )
  endforeach
  if host_machine.system() == 'linux'
    test(
      'recorded-call-slot-controls', python,
      args: ['-B', files('tests/test_recorded_call_slots.py')],
      env: binding_env,
      depends: public_python_core,
      timeout: 60,
    )
  endif

  test(
    'argument-map-trace', python,
    args: ['-B', files('tests/run_argument_maps.py'), quint.full_path(),
           files('examples/recorded_argument_maps.py'), lmdb_inventory,
           files('spec/argument_map_trace_histories.qnt', 'spec/argument_map_trace_rules.qnt'), '--native'] + quint_args,
    env: binding_env,
    depends: public_python_core,
    is_parallel: false,
    priority: 1,
    timeout: replay_timeout,
  )
  test(
    'argument-maps', python,
    args: ['-B', files('tests/run_argument_maps.py'), quint.full_path(),
           files('examples/recorded_argument_maps.py'), lmdb_inventory,
           files('spec/argument_maps_histories.qnt', 'spec/argument_maps_rules.qnt')] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )

  # Check the larger returned-source graph separately so its observations do not
  # share Quint's evidence evaluation deadline with the other argument-map histories.
  test(
    'argument-map-budget', python,
    args: ['-B', files('tests/run_argument_maps.py'), quint.full_path(),
           files('examples/recorded_argument_maps.py'), lmdb_inventory,
           files('spec/argument_map_budget_histories.qnt', 'spec/argument_map_budget_rules.qnt')] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )

  test(
    'argument-map-poison', python,
    args: ['-B', files('tests/run_argument_map_poison.py'), quint.full_path(),
           files('examples/recorded_argument_maps.py'), lmdb_inventory,
           files('spec/argument_map_poison_histories.qnt', 'spec/argument_map_poison_rules.qnt')] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )

  test(
    'argument-map-request-integrity', python,
    args: ['-B', files('tests/run_argument_map_request_integrity.py'), quint.full_path(),
           files('examples/recorded_argument_maps.py'), lmdb_inventory,
           files('spec/argument_map_request_integrity_histories.qnt',
                 'spec/argument_map_request_integrity_rules.qnt')] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )

  test(
    'argument-map-returned-source', python,
    args: ['-B', files('tests/run_argument_map_returned_source.py'), quint.full_path(),
           files('examples/recorded_argument_maps.py'), lmdb_inventory,
           files('spec/argument_map_returned_source_histories.qnt',
                 'spec/argument_map_returned_source_rules.qnt')] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )

  test(
    'recorded-builtins', python,
    args: ['-B', files('tests/run_builtins.py'), quint.full_path(),
           files('examples/recorded_builtins.py'), lmdb_inventory,
           files('spec/builtins_histories.qnt', 'spec/builtins_rules.qnt')] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )

  test(
    'builtin-identities', python,
    args: ['-B', files('tests/test_builtin_identities.py')],
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )

  test(
    'builtin-primitives', python,
    args: ['-B', files('tests/run_builtin_primitives.py'), quint.full_path(), lmdb_inventory,
           files('spec/builtin_primitive_histories.qnt', 'spec/builtin_primitive_rules.qnt',
                 'spec/builtin_primitive_fixture.qnt', 'spec/builtin_primitive_evidence.qnt',
                 'spec/builtins_profile_histories.qnt', 'spec/builtins_profile_rules.qnt',
                 'spec/builtins_values_histories.qnt', 'spec/builtins_values_rules.qnt')] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )

  test(
    'recorded-composition', python,
    args: ['-B', files('tests/run_composition.py'), quint.full_path(),
           files('examples/recorded_composition.py'), lmdb_inventory,
           files('spec/composition_histories.qnt', 'spec/composition_rules.qnt')] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )

  test(
    'recorded-closures', python,
    args: ['-B', files('tests/run_closures.py'), quint.full_path(),
           files('examples/recorded_closures.py'), lmdb_inventory,
           files('spec/closure_histories.qnt', 'spec/closure_rules.qnt')] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )

  test(
    'recorded-ordinary-calls', python,
    args: ['-B', files('tests/run_ordinary_calls.py'), quint.full_path(),
           files('examples/recorded_ordinary_calls.py'), lmdb_inventory,
           files('spec/ordinary_histories.qnt', 'spec/ordinary_rules.qnt')] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )

  test(
    'live-call-scopes', python,
    args: ['-B', files('tests/run_builtin_primitives.py'), quint.full_path(), lmdb_inventory,
           files('spec/live_scope_histories.qnt', 'spec/live_scope_rules.qnt',
                 'spec/builtin_primitive_fixture.qnt', 'spec/builtin_primitive_evidence.qnt')] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )
  test(
    'implementation-bound-calls', python,
    args: ['-B', files('tests/run_implementation_bound.py'), quint.full_path(),
           files('examples/recorded_ordinary_calls.py'), lmdb_inventory,
           files('spec/implementation_bound_histories.qnt', 'spec/implementation_bound_rules.qnt')] + quint_args,
    env: binding_env,
    depends: public_python_core,
    timeout: replay_timeout,
  )

  transfer_features = host_machine.system() == 'windows' ? [] : ['-D_POSIX_C_SOURCE=200809L', '-D_FILE_OFFSET_BITS=64']
  transfer_fault_subject = static_library(
    'transfer_fault_subject', 'src/transfer.c', 'src/transfer_file.c', 'src/object.c', 'src/repo.c', 'src/receipt.c',
    include_directories: dml_inc,
    dependencies: vendor_headers,
    c_args: ['-DDML_TEST_MALLOC=dml_fault_malloc', '-DDML_TEST_CALLOC=dml_fault_calloc', '-DDML_TEST_REALLOC=dml_fault_realloc',
             '-DDML_TEST_FREAD=dml_fault_fread', '-DDML_TEST_FWRITE=dml_fault_fwrite',
             '-DDML_TEST_FOPEN=dml_fault_fopen', '-DDML_TEST_FCLOSE=dml_fault_fclose',
             '-DDML_TEST_FERROR=dml_fault_ferror', '-DDML_TEST_FGETC=dml_fault_fgetc',
             '-DDML_TEST_FRAMES_MAX_TOTAL=1048576',
             '-Dmdb_get=dml_fault_get', '-Ddml_mdb_txn_spill=dml_fault_spill',
             '-Dmdb_put=dml_fault_put', '-Dmdb_del=dml_fault_del',
             '-Dmdb_cursor_del=dml_fault_cursor_del', '-Dmdb_txn_commit=dml_fault_commit'] + transfer_features + force_fault_header,
  )
  transfer_faults = executable(
    'transfer_faults', 'tests/transfer_faults.c',
    objects: transfer_fault_subject.extract_all_objects(recursive: false),
    dependencies: [dml_dep, lmdb_proj.get_variable('lmdb_dep')],
  )
  test(
    'native-transfer-faults', python,
    args: ['-c', '''
from pathlib import Path
import subprocess
import sys
import tempfile

with tempfile.TemporaryDirectory() as tmp:
    subprocess.run([sys.argv[1], *(Path(tmp) / name for name in ('source', 'dest', 'receipt-dest'))], check=True)
''', transfer_faults],
  )
endif
