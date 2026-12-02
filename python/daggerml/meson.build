package_init = configure_file(input: '__init__.py', output: '__init__.py', copy: true)
package_builtin = configure_file(input: 'builtin.py', output: 'builtin.py', copy: true)
package_calls = configure_file(input: 'calls.py', output: 'calls.py', copy: true)
package_ssh_transfer = configure_file(input: 'ssh_transfer.py', output: 'ssh_transfer.py', copy: true)
package_push_receipt = configure_file(input: '_push_receipt.py', output: '_push_receipt.py', copy: true)
package_s3_transfer = configure_file(input: 's3_transfer.py', output: 's3_transfer.py', copy: true)
public_python_core = python.extension_module(
  'core', '../dml_core.c',
  dependencies: [python_dep, dml_dep],
  subdir: 'daggerml',
  install: get_option('python_bindings'),
  install_tag: 'python-runtime',
)
if get_option('python_bindings')
  python.install_sources(package_init, package_builtin, package_calls, package_ssh_transfer,
                         package_push_receipt, package_s3_transfer,
                         subdir: 'daggerml', install_tag: 'python-runtime')
endif
