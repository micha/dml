"""Build a C-only installation and verify external consumers via pkg-config.

Python orchestrates builds and the existing Quint process workflow; the installed
library and compiled consumers do not import or link the Python binding. All
consumer sources and build outputs live outside the checkout.
"""

import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory

ROOT = Path(__file__).resolve().parents[1]
HEADERS = ("sync.h", "endpoint.h", "admin.h", "author.h", "builtin.h", "calls.h", "cas.h", "dml.h", "error.h", "history.h", "manifest.h", "merge.h", "object.h", "profile.h", "record.h", "repo.h", "service.h", "structured.h", "operation.h", "transfer.h")
SOURCES = ("tests/installed_frames.c", "tests/installed_sync_driver.c", "tests/installed_sync_outcome.c", "tests/installed_endpoint.c", "tests/installed_discovery.c", "tests/installed_maintenance.c", "tests/dependencies.c",
           "tests/installed_guarded_refs.c", "tests/installed_receipts.c", "tests/installed_history.c", "tests/installed_merge.c",
           "tests/installed_profile.c", "tests/installed_author.c", "tests/installed_multiset.c", "tests/installed_builtin.c", "tests/installed_structured.c", "tests/installed_operation.c", "tests/installed_admin.c", "tests/packed_admin_cases.h", "tests/installed_cas.c", "tests/installed_pack.c", "tests/cas_gc_cases.h", "tests/cas_admin_cases.h", "tests/installed_calls.c", "tests/installed_manifest.c",
           "tests/handoff_fixture.c", "examples/provenance_handoff.c",
           "examples/handoff_request.h", "examples/transfer_stream.h",
           "examples/transfer_example.h", "examples/lineage.h")
CONSUMER = """project('installed-dml-consumers', 'c',
  meson_version: '>=1.4', default_options: ['c_std=c11', 'warning_level=3'])
dml = dependency('dml', method: 'pkg-config', static: true)
cc = meson.get_compiler('c')
# Compile probes, not #ifdef: removed record kinds were enum members.
foreach symbol : ['DML_REC_REF', 'DML_REC_TOMBSTONE', 'DML_REC_EXEC', 'DML_REC_EXEC_REQUEST']
  if cc.compiles('#include <dml/dml.h>\\nint main(void) { return ' + symbol + '; }',
                 dependencies: dml, name: 'removed public kind ' + symbol)
    error('unsupported public record-kind constant remains installed: ' + symbol)
  endif
endforeach
executable('installed_discovery', 'tests/installed_discovery.c', dependencies: dml)
executable('installed_endpoint', 'tests/installed_endpoint.c', dependencies: dml)
executable('installed_sync_outcome', 'tests/installed_sync_outcome.c', dependencies: dml)
executable('installed_sync_driver', 'tests/installed_sync_driver.c', dependencies: dml)
executable('installed_maintenance', 'tests/installed_maintenance.c', dependencies: dml)
executable('installed_dependencies', 'tests/dependencies.c', dependencies: dml)
executable('installed_frames', 'tests/installed_frames.c', dependencies: dml)
executable('installed_guarded_refs', 'tests/installed_guarded_refs.c', dependencies: dml)
executable('installed_receipts', 'tests/installed_receipts.c', dependencies: dml)
executable('installed_history', 'tests/installed_history.c', dependencies: dml)
executable('installed_merge', 'tests/installed_merge.c', dependencies: dml)
executable('installed_profile', 'tests/installed_profile.c', dependencies: dml)
executable('installed_author', 'tests/installed_author.c', dependencies: dml)
executable('installed_multiset', 'tests/installed_multiset.c', dependencies: dml)
executable('installed_builtin', 'tests/installed_builtin.c', dependencies: dml)
executable('installed_structured', 'tests/installed_structured.c', dependencies: dml)
executable('installed_operation', 'tests/installed_operation.c', dependencies: dml)
executable('installed_admin', 'tests/installed_admin.c', dependencies: dml)
executable('installed_cas', 'tests/installed_cas.c', dependencies: dml)
executable('installed_pack', 'tests/installed_pack.c', dependencies: dml)
executable('installed_calls', 'tests/installed_calls.c', dependencies: dml)
executable('installed_manifest', 'tests/installed_manifest.c', dependencies: dml)
executable('provenance_handoff', 'examples/provenance_handoff.c', dependencies: dml)
executable('handoff_fixture', 'tests/handoff_fixture.c', dependencies: dml)
"""


def require(condition, message):
    if not condition:
        raise ValueError(message)


def audit_private_symbols(output):
    # Scan the full nm output: Darwin/Mach-O adds a leading underscore, unlike
    # ELF. Substrings catch both without depending on GNU-only nm options.
    require(not any(token in output for token in
                    (b"yyjson_", b"d2s_buffered", b"s2d_n", b"ryu_", b"mz_", b"miniz", b"tinfl_", b"tdefl_",
                     b"dml_pack_test_", b"dml_endpoint_test_", b"dml_admin_test_", b"dml_sync_test_")),
            "installed archive exports private vendor or test symbols")


def consumer_environment(environ, pkgconfig):
    """Prevent inherited include/library/pkg-config paths from hiding a bad install."""
    env = dict(environ)
    for key in ("PYTHONPATH", "PYTHONHOME", "CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH",
                "LIBRARY_PATH", "CFLAGS", "CPPFLAGS", "LDFLAGS", "DESTDIR",
                "PKG_CONFIG", "PKG_CONFIG_SYSROOT_DIR", "PKG_CONFIG_TOP_BUILD_DIR",
                "PKG_CONFIG_PATH_FOR_BUILD", "PKG_CONFIG_LIBDIR_FOR_BUILD",
                "PKG_CONFIG_SYSROOT_DIR_FOR_BUILD"):
        env.pop(key, None)
    env.update(PKG_CONFIG_PATH="", PKG_CONFIG_LIBDIR=str(pkgconfig),
               PKG_CONFIG_ALLOW_SYSTEM_CFLAGS="1", PKG_CONFIG_ALLOW_SYSTEM_LIBS="1")
    return env


class Commands:
    def __init__(self, logs, work):
        self.logs, self.work, self.rows = logs, work, []
        logs.mkdir(parents=True, exist_ok=True)
        # Do not leave a previous success report after a failed rerun.
        (logs / "result.json").unlink(missing_ok=True)

    def run(self, label, command, *, env=None, expected=0, timeout=300):
        command = [str(part) for part in command]
        stem = self.logs / f"{len(self.rows) + 1:02d}-{label}"
        stem.with_suffix(".command.json").write_text(json.dumps(command) + "\n", encoding="utf-8")
        print(f"[{label}] {subprocess.list2cmdline(command)}", flush=True)
        try:
            result = subprocess.run(command, cwd=self.work, env=env, capture_output=True, timeout=timeout)
        except subprocess.TimeoutExpired as error:
            stem.with_suffix(".stdout").write_bytes(error.stdout or b"")
            stem.with_suffix(".stderr").write_bytes(error.stderr or b"")
            raise
        stem.with_suffix(".stdout").write_bytes(result.stdout)
        stem.with_suffix(".stderr").write_bytes(result.stderr)
        print(result.stdout.decode("utf-8", errors="replace"), end="", flush=True)
        if result.stderr:
            print(result.stderr.decode("utf-8", errors="replace"), end="", file=sys.stderr, flush=True)
        require(result.returncode == expected,
                f"{label}: exit {result.returncode}, expected {expected}; see {stem}.*")
        self.rows.append({"label": label, "status": "passed", "exit": result.returncode})
        return result


def run(args, work):
    # Resolve only our newly created private workspace, not untrusted API input.
    # Darwin's /tmp and /var aliases otherwise violate native no-follow rules.
    work = work.resolve()
    require(not work.is_relative_to(ROOT), "consumer workspace must be outside checkout")
    commands = Commands(args.log_dir, work)
    meson = shutil.which("meson")
    pkgconfig = shutil.which("pkg-config")
    require(meson is not None and pkgconfig is not None, "installed C checks require Meson and pkg-config")
    core, prefix = work / "core-build", work / "installed prefix"
    temp_env = {**os.environ, "TMPDIR": str(work), "TEMP": str(work), "TMP": str(work)}
    build_env = consumer_environment(temp_env, work / "no-pkgconfig")
    commands.run("configure-core-only", [meson, "setup", core, ROOT, "--wrap-mode=forcefallback",
                 "--buildtype=debug", "--prefix", prefix, "--libdir=lib",
                 "-Dpython_bindings=false", "-Dquint_tests=false"], env=build_env)
    commands.run("compile-core-only", [meson, "compile", "-C", core], env=build_env)
    commands.run("install-core-only", [meson, "install", "-C", core, "--no-rebuild"], env=build_env)
    expected = {"lib/libdml.a", "lib/pkgconfig/dml.pc", *("include/dml/" + name for name in HEADERS),
                "share/licenses/dml/yyjson/LICENSE", "share/licenses/dml/ryu/LICENSE-Apache2",
                "share/licenses/dml/ryu/LICENSE-Boost", "share/licenses/dml/miniz/LICENSE"}
    installed = {path.relative_to(prefix).as_posix() for path in prefix.rglob("*") if path.is_file()}
    require(installed == expected, f"unexpected C-only installed artifacts: {sorted(installed ^ expected)}")
    shutil.copyfile(prefix / "lib/pkgconfig/dml.pc", args.log_dir / "dml.pc")
    pc = (prefix / "lib/pkgconfig/dml.pc").read_bytes().lower()
    require(not any(token in pc for token in (b"miniz", b"zlib", b"-lz", b"-dminiz")),
            "installed dml.pc exposes compression implementation")
    require(sha256((prefix / "share/licenses/dml/miniz/LICENSE").read_bytes()).hexdigest() ==
            "0115478d567121238cf6cc1c0c361926cf07a49d9e4c9e66da97fac6a01646b3",
            "installed miniz notice is not the pinned exact MIT bytes")
    for vendor, names in (("yyjson", ("LICENSE",)), ("ryu", ("LICENSE-Apache2", "LICENSE-Boost")),
                          ("miniz", ("LICENSE",))):
        for name in names:
            require((prefix / "share/licenses/dml" / vendor / name).read_bytes() ==
                    (ROOT / "vendor" / vendor / name).read_bytes(), "installed vendor notice differs")

    env = consumer_environment(temp_env, prefix / "lib/pkgconfig")
    version = commands.run("installed-package-version", [pkgconfig, "--modversion", "dml"], env=env).stdout.strip()
    require(version, "installed pkg-config version is empty")
    found = commands.run("installed-package-prefix", [pkgconfig, "--variable=prefix", "dml"], env=env)
    # Meson escapes spaces in variable values; pkg-config 0.29 preserves those
    # escapes for --variable, while pkgconf may return the unescaped spelling.
    found_prefix = os.fsdecode(found.stdout).strip().replace("\\ ", " ")
    require(Path(found_prefix).resolve() == prefix.resolve(),
            "pkg-config selected a different DML installation")
    flags = commands.run("installed-package-flags", [pkgconfig, "--cflags", "--libs", "--static", "dml"], env=env)
    require(str(ROOT).encode() not in flags.stdout and str(core).encode() not in flags.stdout,
            "pkg-config leaks checkout/build paths")
    require(not any(token in flags.stdout.lower() for token in
                    (b"xxhash", b"lmdb", b"utf8proc", b"uri_static", b"uri_no_unicode", b"uriparser", b"yyjson", b"ryu", b"miniz", b"zlib", b"-lz")),
            "pkg-config leaks private vendor requirements")
    if os.name != "nt":
        nm = shutil.which("nm")
        require(nm is not None, "vendor symbol audit requires nm")
        symbols = commands.run("installed-private-structured-symbols", [nm, "-g", prefix / "lib/libdml.a"], env=env)
        audit_private_symbols(symbols.stdout)
        for suffix in ("open", "apply", "finish", "inspect", "close"):
            require(("dml_cas_repack_" + suffix).encode() in symbols.stdout,
                    "installed library omits public CAS repack symbol: " + suffix)
    missing = work / "missing-pkgconfig"
    missing.mkdir()
    commands.run("no-system-package-fallback", [pkgconfig, "--exists", "dml"],
                 env=consumer_environment({**temp_env, "PKG_CONFIG_PATH": str(prefix / "lib/pkgconfig")},
                                          missing), expected=1)

    consumer = work / "consumer"
    for name in SOURCES:
        target = consumer / name
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(ROOT / name, target)
    (consumer / "meson.build").write_text(CONSUMER, encoding="utf-8")
    consumer_build = work / "consumer-build"
    commands.run("configure-external-consumers", [meson, "setup", consumer_build, consumer,
                 "--wrap-mode=nofallback"], env=env)
    # Real negative controls: inherited discovery paths cannot compensate for
    # missing installed development artifacts, and no in-tree objects are used.
    header = prefix / "include/dml/dml.h"
    saved_header = work / "saved-dml.h"
    header.rename(saved_header)
    try:
        failure = commands.run("missing-installed-header", [meson, "compile", "-C", consumer_build],
                               env=env, expected=1)
        require(b"dml/dml.h" in failure.stdout + failure.stderr, "missing-header rejection lacks header diagnostic")
    finally:
        saved_header.rename(header)
    archive = prefix / "lib/libdml.a"
    saved_archive = work / "saved-libdml.a"
    archive.rename(saved_archive)
    try:
        failure = commands.run("missing-installed-library", [meson, "compile", "-C", consumer_build],
                               env=env, expected=1)
        require(b"libdml" in failure.stdout + failure.stderr, "missing-library rejection lacks library diagnostic")
    finally:
        saved_archive.rename(archive)
    commands.run("compile-external-consumers", [meson, "compile", "-C", consumer_build], env=env)
    suffix = ".exe" if os.name == "nt" else ""
    executable = lambda name: consumer_build / (name + suffix)
    discovery = commands.run("installed-header-library-version", [executable("installed_discovery")], env=env)
    require(discovery.stdout.strip() == version, "pkg-config/header/library versions disagree")
    commands.run("installed-dependencies", [executable("installed_dependencies")], env=env)
    commands.run("installed-frames", [executable("installed_frames"), work / "frames"], env=env)
    commands.run("installed-receipts", [executable("installed_receipts")], env=env)
    commands.run("installed-history", [executable("installed_history"), work / "history"], env=env)
    commands.run("installed-merge", [executable("installed_merge"), work / "merge"], env=env)
    commands.run("installed-profile", [executable("installed_profile"), work / "profile"], env=env)
    commands.run("installed-author", [executable("installed_author"), work / "author"], env=env)
    commands.run("installed-multiset", [executable("installed_multiset"), work / "multiset"], env=env)
    commands.run("installed-builtin", [executable("installed_builtin"), work / "builtin"], env=env)
    commands.run("installed-structured", [executable("installed_structured")], env=env)
    commands.run("installed-operation", [executable("installed_operation")], env=env)
    commands.run("installed-admin", [executable("installed_admin"), work / "admin"], env=env)
    commands.run("installed-cas", [executable("installed_cas"), work / "cas"], env=env)
    commands.run("installed-pack", [executable("installed_pack"), work], env=env)
    commands.run("installed-calls", [executable("installed_calls"), work / "calls"], env=env)
    commands.run("installed-manifest", [executable("installed_manifest"), work / "manifest"], env=env)
    commands.run("installed-endpoint", [executable("installed_endpoint"), work / "endpoint"], env=env)
    commands.run("installed-sync-outcome", [executable("installed_sync_outcome")], env=env)
    commands.run("installed-sync-driver", [executable("installed_sync_driver"), work / "sync-driver"], env=env)
    maintenance = work / "maintenance"
    maintenance.mkdir()
    commands.run("installed-maintenance", [executable("installed_maintenance"), maintenance], env=env)
    commands.run("installed-guarded-refs", [executable("installed_guarded_refs"), work / "guarded-refs"], env=env)
    extra = ["--quint-script", args.quint_script] if args.quint_script else []
    commands.run("installed-process-handoff", [sys.executable, "-B", ROOT / "tests/run_provenance_handoff.py",
                 args.quint, executable("provenance_handoff"), executable("handoff_fixture"),
                 ROOT / "spec/handoff_histories.qnt", ROOT / "spec/handoff_rules.qnt", *extra], env=env)
    expected_checks = [
        "configure-core-only", "compile-core-only", "install-core-only",
        "installed-package-version", "installed-package-prefix", "installed-package-flags",
        *([] if os.name == "nt" else ["installed-private-structured-symbols"]),
        "no-system-package-fallback", "configure-external-consumers",
        "missing-installed-header", "missing-installed-library", "compile-external-consumers",
        "installed-header-library-version", "installed-dependencies", "installed-frames", "installed-receipts",
        "installed-history", "installed-merge", "installed-profile", "installed-author", "installed-multiset",
        "installed-builtin", "installed-structured", "installed-operation", "installed-admin", "installed-cas", "installed-pack",
        "installed-calls", "installed-manifest", "installed-endpoint", "installed-sync-outcome", "installed-sync-driver", "installed-maintenance",
        "installed-guarded-refs", "installed-process-handoff",
    ]
    require([row["label"] for row in commands.rows] == expected_checks,
            "installed-C checks differ from the exact manifest")
    report = {"ok": True, "platform": sys.platform, "version": os.fsdecode(version),
              "installed": sorted(installed), "checks": commands.rows}
    (args.log_dir / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print("Installed C-only discovery, dependencies, guarded refs, receipts, history, merge, profile, author, multiset, builtin, structured, operation, administration, CAS, calls, manifest, strict endpoints, shared session outcomes, transport-neutral repository/CAS driver, maintenance and Quint process handoff passed.", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("quint", type=lambda value: Path(value).absolute(),
                        help="Quint executable (or Node with --quint-script)")
    parser.add_argument("--quint-script", type=lambda value: Path(value).absolute())
    parser.add_argument("--log-dir", type=Path, default=ROOT / "build/installed-c-logs")
    parser.add_argument("--work-parent", type=Path, default=os.environ.get("DML_CONSUMER_WORK_PARENT"),
                        help="parent of disposable external workspace (default: system temporary directory)")
    args = parser.parse_args()
    args.log_dir = args.log_dir.absolute()
    with TemporaryDirectory(prefix="dml-installed-c-",
                            dir=args.work_parent or ("/tmp" if os.name != "nt" else None)) as temporary:
        run(args, Path(temporary))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
