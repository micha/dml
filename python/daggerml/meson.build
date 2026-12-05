package_init = configure_file(input: '__init__.py', output: '__init__.py', copy: true)
package_builtin = configure_file(input: 'builtin.py', output: 'builtin.py', copy: true)
package_calls = configure_file(input: 'calls.py', output: 'calls.py', copy: true)
package_remotes = configure_file(input: 'remotes.py', output: 'remotes.py', copy: true)
package_cli = configure_file(input: 'cli.py', output: 'cli.py', copy: true)
package_main = configure_file(input: '__main__.py', output: '__main__.py', copy: true)
package_ssh_transfer = configure_file(input: 'ssh_transfer.py', output: 'ssh_transfer.py', copy: true)
package_push_receipt = configure_file(input: '_push_receipt.py', output: '_push_receipt.py', copy: true)
package_s3_transfer = configure_file(input: 's3_transfer.py', output: 's3_transfer.py', copy: true)
package_full_sync = configure_file(input: 'full_sync.py', output: 'full_sync.py', copy: true)
package_sync_files = configure_file(input: '_sync_files.py', output: '_sync_files.py', copy: true)
package_sync_ssh = configure_file(input: '_sync_ssh.py', output: '_sync_ssh.py', copy: true)
package_sync_s3 = configure_file(input: '_sync_s3.py', output: '_sync_s3.py', copy: true)
package_incremental_sync = configure_file(input: 'incremental_sync.py', output: 'incremental_sync.py', copy: true)
package_incremental_files = configure_file(input: '_incremental_files.py', output: '_incremental_files.py', copy: true)
package_incremental_ssh = configure_file(input: '_incremental_ssh.py', output: '_incremental_ssh.py', copy: true)
package_incremental_s3 = configure_file(input: '_incremental_s3.py', output: '_incremental_s3.py', copy: true)
package_object_store = configure_file(input: '_object_store.py', output: '_object_store.py', copy: true)
package_remote_adapter = configure_file(input: 'remote_adapter.py', output: 'remote_adapter.py', copy: true)
public_python_core = python.extension_module(
  'core', '../dml_core.c',
  dependencies: [python_dep, dml_dep],
  subdir: 'daggerml',
  install: get_option('python_bindings'),
  install_tag: 'python-runtime',
)
if get_option('python_bindings')
  python.install_sources(package_init, package_builtin, package_calls, package_remotes, package_cli, package_main, package_ssh_transfer,
                         package_push_receipt, package_s3_transfer, package_full_sync,
                         package_sync_files, package_sync_ssh, package_sync_s3,
                         package_incremental_sync, package_incremental_files,
                         package_incremental_ssh, package_incremental_s3,
                         package_object_store, package_remote_adapter,
                         subdir: 'daggerml', install_tag: 'python-runtime')
endif
