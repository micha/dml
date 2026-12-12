// Independent verdicts for deliberately malformed digest-valid files, opaque
// foreign directories, no-follow path/type boundaries and real open handles.
module staging_boundary_rules {
  type Attempt = { label: str, code: int, status: str, stdoutBytes: int, canonical: bool,
    windows: bool, protectedSame: bool, outsideSame: bool, same: bool,
    issues: List[str], keys: List[str], allowed: bool, nullToken: bool, token: bool,
    profile: bool, path: bool, present: bool, pieces: int, pieceBytes: int,
    manifests: int, manifestBytes: int, removedFiles: int, removedDirectories: int, removedBytes: int }
  type Observation = { attempts: List[Attempt] }
  pure def mapList(xs: List[a], f: a => b): List[b] = xs.foldl(List(), (out, x) => out.append(f(x)))
  pure val cases = List("bad-frame-tag", "bad-frame-reserved", "bad-frame-length", "bad-frame-id", "bad-manifest-header",
    "bad-manifest-row", "bad-manifest-total", "uppercase", "short-name", "digest-directory", "pieces-file",
    "bad-temp-suffix", "opaque-foreign", "pieces-link", "manifests-link", "entry-link", "nested-link", "temporary-file-link")
  pure val cleanups = List("bad-frame-tag-cleanup", "bad-frame-reserved-cleanup", "bad-frame-length-cleanup", "bad-frame-id-cleanup", "bad-manifest-header-cleanup",
    "bad-manifest-row-cleanup", "bad-manifest-total-cleanup", "uppercase-cleanup", "short-name-cleanup", "digest-directory-cleanup", "pieces-file-cleanup",
    "bad-temp-suffix-cleanup", "opaque-foreign-cleanup", "pieces-link-cleanup", "manifests-link-cleanup", "entry-link-cleanup", "nested-link-cleanup", "temporary-file-link-cleanup")
  pure val first = List("valid", "other-path-token", "absent", "absent-cleanup", "empty", "empty-cleanup")
  pure val last = List("ancestor-link", "held-inspect", "held-cleanup", "released-inspect", "released-cleanup")
  pure val labels = first.concat(range(0, cases.length()).foldl(List(), (out, i) => out.concat(List(cases[i], cleanups[i])))).concat(last)
  pure val inspectionKeys = List("cleanup_allowed", "issues", "manifests", "path", "pieces", "present", "profile", "temporary", "token")
  pure val cleanupKeys = List("path", "removed_bytes", "removed_directories", "removed_files")
  pure def caseInspection(a: Attempt): bool = cases.indices().exists(i => a.label == cases[i])
  pure def caseCleanup(a: Attempt): bool = cleanups.indices().exists(i => a.label == cleanups[i])
  pure def expectedIssue(a: Attempt): str = {
    Map("bad-frame-tag" -> "pieces/BAD=malformed",
      "bad-frame-reserved" -> "pieces/BAD=malformed",
      "bad-frame-length" -> "pieces/BAD=malformed",
      "bad-frame-id" -> "pieces/BAD=malformed",
      "bad-manifest-header" -> "manifests/BAD=malformed",
      "bad-manifest-row" -> "manifests/BAD=malformed",
      "bad-manifest-total" -> "manifests/BAD=malformed",
      "uppercase" -> "pieces/UPPERCASE=unexpected",
      "short-name" -> "pieces/abc=unexpected",
      "digest-directory" -> "pieces/PIECE=malformed",
      "pieces-file" -> "pieces=malformed",
      "bad-temp-suffix" -> ".receive-not-dml=unexpected",
      "opaque-foreign" -> "objects=unexpected",
      "pieces-link" -> (if (a.windows) "pieces=reparse" else "pieces=symlink"),
      "manifests-link" -> (if (a.windows) "manifests=reparse" else "manifests=symlink"),
      "entry-link" -> (if (a.windows) "pieces/PIECE=reparse" else "pieces/PIECE=symlink"),
      "nested-link" -> (if (a.windows) ".capture-abcdefgh/.dml-export-Abcd12=reparse" else ".capture-abcdefgh/.dml-export-Abcd12=symlink"),
      "temporary-file-link" -> (if (a.windows) ".receive-abcdefgh/piece=reparse" else ".receive-abcdefgh/piece=symlink")).get(a.label)
  }
  pure def expectedStatus(a: Attempt): str =
    if (caseCleanup(a) or Set("ancestor-link", "other-path-token").contains(a.label)) "invalid_state"
    else if (a.label == "held-cleanup" and a.windows) "storage_error" else ""
  pure def verdict(a: Attempt): str = {
    val status = expectedStatus(a)
    val inspect = caseInspection(a) or Set("valid", "absent", "empty", "held-inspect", "released-inspect").contains(a.label)
    val changed = a.label == "held-cleanup" and not(a.windows) or a.label == "released-cleanup" and a.windows
    if (not(labels.indices().exists(i => a.label == labels[i]))) "unknown_case"
    else if (a.status != status or a.code != (if (status == "") 0 else 1)) "wrong_outcome"
    else if (not(a.canonical)) "noncanonical_json"
    else if (not(a.protectedSame) or not(a.outsideSame)) "escaped_staging"
    else if (a.same == changed) "wrong_filesystem_effect"
    else if (status != "" and a.stdoutBytes != 0) "failure_success_output"
    else if (inspect and (a.keys != inspectionKeys or not(a.profile) or not(a.path))) "wrong_inspect_shape"
    else if (caseInspection(a) and (a.issues != List(expectedIssue(a)) or a.allowed or not(a.nullToken))) "unsafe_not_reported"
    else if (inspect and not(caseInspection(a)) and (a.issues != List() or not(a.allowed) or not(a.token))) "safe_not_reported"
    else if (a.label == "valid" and (a.pieces != 1 or a.pieceBytes != 48 or a.manifests != 1 or a.manifestBytes != 220)) "wrong_valid_counts"
    else if (Set("absent", "empty", "held-inspect", "released-inspect").contains(a.label) and
      (a.pieces != 0 or a.pieceBytes != 0 or a.manifests != 0 or a.manifestBytes != 0)) "wrong_empty_counts"
    else if (a.label == "absent" and a.present or Set("valid", "empty", "held-inspect", "released-inspect").contains(a.label) and not(a.present)) "wrong_presence"
    else if (not(inspect) and status == "" and (a.keys != cleanupKeys or not(a.path) or a.removedDirectories != 0 or
      a.removedFiles != (if (changed) 1 else 0) or a.removedBytes != (if (changed) 4 else 0))) "wrong_cleanup_counts"
    else "ok"
  }
  pure def historyVerdicts(row: Observation): List[str] = row.attempts.mapList(verdict)
  pure def verdictAccepted(v: str): bool = v == "ok"
  pure def coveragePass(rows: List[Observation], results: List[List[str]]): bool = rows.length() == 1 and
    rows[0].attempts.mapList(a => a.label) == labels and results.length() == 1 and results[0].length() == labels.length() and
    results[0].indices().forall(i => verdictAccepted(results[0][i]))
  pure val sample: Attempt = { label: "empty", code: 0, status: "", stdoutBytes: 1, canonical: true,
    windows: false, protectedSame: true, outsideSame: true, same: true, issues: List(), keys: inspectionKeys,
    allowed: true, nullToken: false, token: true, profile: true, path: true, present: true,
    pieces: 0, pieceBytes: 0, manifests: 0, manifestBytes: 0, removedFiles: -1, removedDirectories: -1, removedBytes: -1 }
  pure val controlsPass = and {
    verdict(sample) == "ok",
    verdict({ ...sample, outsideSame: false }) == "escaped_staging",
    verdict({ ...sample, protectedSame: false }) == "escaped_staging",
    verdict({ ...sample, same: false }) == "wrong_filesystem_effect",
    verdict({ ...sample, profile: false }) == "wrong_inspect_shape",
    verdict({ ...sample, label: "bad-frame-tag" }) == "unsafe_not_reported",
    verdict({ ...sample, label: "other-path-token", status: "invalid_state", code: 1 }) == "failure_success_output",
    verdict({ ...sample, label: "empty-cleanup", keys: cleanupKeys, removedDirectories: 0, removedFiles: 1, removedBytes: 4 }) == "wrong_cleanup_counts",
    verdict({ ...sample, label: "held-cleanup", windows: true }) == "wrong_outcome"
  }
}
