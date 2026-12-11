// Independent public maintenance contract over a fixed native fixture: an empty
// tree and its rooted commit plus one loose datum. Sync exports two frames and
// one manifest. Receipt pruning does not alter refs or native object retention.
module porcelain_maintenance_workflow_rules {
  type Attempt = { label: str, status: str, typed: bool, frozen: bool,
    nativeSame: bool, rootSame: bool, objects: int, unreachable: int,
    removed: int, count: int, clean: bool }
  type Observation = { attempts: List[Attempt] }
  pure def mapList(xs: List[a], f: a => b): List[b] = xs.foldl(List(), (out, x) => out.append(f(x)))
  pure val labels = List("stats-before", "check-before", "history", "gc", "stats-after",
    "check-after", "compact", "compact-check", "receipts-list", "receipt-inspect",
    "receipt-prune", "receipts-empty", "remote-gc-inspect", "remote-gc", "staging-inspect",
    "staging-not-quiescent", "staging-cleanup", "staging-stale-token", "staging-empty")
  pure val checks = Set("check-before", "check-after", "compact-check", "remote-gc-inspect")
  pure def verdict(a: Attempt): str = {
    if (not(labels.indices().exists(i => labels[i] == a.label))) "unknown_case"
    else if (a.status != (if (a.label == "staging-not-quiescent") "invalid_argument"
      else if (a.label == "staging-stale-token") "invalid_state" else "")) "wrong_status"
    else if (not(a.typed) or not(a.frozen)) "wrong_report_contract"
    else if (not(a.rootSame)) "changed_root"
    else if (a.nativeSame == Set("gc", "receipt-prune").contains(a.label)) "wrong_native_effect"
    else if (a.clean != checks.contains(a.label)) "wrong_integrity_status"
    else if (a.objects != (if (a.label == "stats-before") 3
      else if (Set("stats-after", "check-before", "check-after", "compact-check", "remote-gc-inspect").contains(a.label)) 2 else -1)) "wrong_object_count"
    else if (a.unreachable != (if (a.label == "check-before") 1
      else if (Set("check-after", "compact-check").contains(a.label)) 0 else -1)) "wrong_reachability"
    else if (a.removed != (if (a.label == "gc") 1 else if (a.label == "remote-gc") 0
      else if (a.label == "staging-cleanup") 3 else -1)) "wrong_removal"
    else if (a.count != (if (Set("history", "receipts-list", "receipt-inspect").contains(a.label)) 1
      else if (Set("receipts-empty", "staging-empty").contains(a.label)) 0
      else if (a.label == "staging-inspect") 3 else -1)) "wrong_listing"
    else "ok"
  }
  pure def historyVerdicts(row: Observation): List[str] = row.attempts.mapList(verdict)
  pure def verdictAccepted(value: str): bool = value == "ok"
  pure def coveragePass(rows: List[Observation], results: List[List[str]]): bool = rows.length() == 1 and
    rows[0].attempts.mapList(a => a.label) == labels and results.length() == 1 and
    results[0].length() == labels.length() and results[0].indices().forall(i => verdictAccepted(results[0][i]))
  pure val sample: Attempt = { label: "compact", status: "", typed: true, frozen: true,
    nativeSame: true, rootSame: true, objects: -1, unreachable: -1, removed: -1, count: -1, clean: false }
  pure val controlsPass = and {
    verdict(sample) == "ok",
    verdict({ ...sample, typed: false }) == "wrong_report_contract",
    verdict({ ...sample, frozen: false }) == "wrong_report_contract",
    verdict({ ...sample, rootSame: false }) == "changed_root",
    verdict({ ...sample, nativeSame: false }) == "wrong_native_effect",
    verdict({ ...sample, clean: true }) == "wrong_integrity_status",
    verdict({ ...sample, objects: 5 }) == "wrong_object_count",
    verdict({ ...sample, unreachable: 1 }) == "wrong_reachability",
    verdict({ ...sample, removed: 1 }) == "wrong_removal",
    verdict({ ...sample, count: 1 }) == "wrong_listing",
    verdict({ ...sample, status: "invalid_state" }) == "wrong_status"
  }
}
