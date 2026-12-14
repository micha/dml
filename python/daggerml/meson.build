# Current host adapters only; tests/packaging_audit.py checks this exact surface.
package_sources = []
foreach name : ['__init__', '_operation', '_state_admin', '_porcelain_maintenance', '_atomic_sync', '_porcelain_batch', '_merge', '_porcelain', '_porcelain_remotes', '_porcelain_sync', '_porcelain_errors', '_porcelain_datums', '_porcelain_nodes', '_porcelain_builder', '_porcelain_profiles', '_porcelain_tracking',
                'builtin', 'calls', 'remotes', 'cli', '_completion', '__main__', '_sync_outcome', '_sync_driver',
                '_sync_files', '_sync_ssh', '_record_stream', '_incremental_sync',
                '_incremental_files', '_incremental_ssh', '_object_store', '_push_receipts', '_staging_admin', '_remote_admin', 'remote_adapter']
  package_sources += configure_file(input: name + '.py', output: name + '.py', copy: true)
endforeach
public_python_core = python.extension_module(
  'core', '../dml_core.c', '../core_services.c', '../core_author_wip.c', '../core_builtin.c', '../core_structured.c', '../core_operation.c', '../core_admin.c', '../core_endpoint.c', '../core_sync.c', '../core_cas.c', '../core_calls.c', '../core_transfer.c', '../core_manifest.c',
  dependencies: [python_dep, dml_dep],
  subdir: 'daggerml',
  install: get_option('python_bindings'),
  install_tag: 'python-runtime',
)
if get_option('python_bindings')
  python.install_sources(package_sources, subdir: 'daggerml', install_tag: 'python-runtime')
endif
