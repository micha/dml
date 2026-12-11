// M1 independently declared CLI merge/pull contract vectors, never captured
// output snapshots. IDs are fixed fixture aliases; merge graph/LCA semantics
// are separately checked by porcelain_merge_design and native merge tests.
module cli_merge_workflow_rules {
  type Attempt = { label: str, code: int, status: str, output: List[str], canonical: bool,
    changed: bool, heads: List[str], tracking: List[str], remotes: List[str], beforeRemotes: List[str] }
  type Observation = { attempts: List[Attempt] }
  pure val mergeLabels = List("merge-noop", "merge-ancestor", "merge-ff", "merge-tag",
    "merge-tracking", "merge-stale", "merge-stale-noop", "merge-default",
    "merge-ff-reject", "merge-strict-unrelated", "merge-strict-clean",
    "merge-strict-conflict", "merge-policy-usage", "delete-tag", "delete-tag-stale",
    "delete-tag-absent-guard", "delete-tag-uppercase")
  pure val pullAliases = Map(
    "filesystem-pull-ff" -> "ff", "filesystem-pull-default-reject" -> "reject",
    "filesystem-pull-merge" -> "merge", "filesystem-pull-strict" -> "reject",
    "filesystem-pull-stale" -> "stale", "filesystem-pull-policy-usage" -> "usage",
    "ssh-pull-ff" -> "ff", "ssh-pull-default-reject" -> "reject",
    "ssh-pull-merge" -> "merge", "ssh-pull-strict" -> "reject",
    "ssh-pull-stale" -> "stale", "ssh-pull-policy-usage" -> "usage",
    "testrepo-pull-ff" -> "ff", "testrepo-pull-default-reject" -> "reject",
    "testrepo-pull-merge" -> "merge", "testrepo-pull-strict" -> "reject",
    "testrepo-pull-stale" -> "stale", "testrepo-pull-policy-usage" -> "usage",
    "testcas-pull-ff" -> "ff", "testcas-pull-default-reject" -> "reject",
    "testcas-pull-merge" -> "merge", "testcas-pull-strict" -> "reject",
    "testcas-pull-stale" -> "stale", "testcas-pull-policy-usage" -> "usage")
  pure val labels = mergeLabels.concat(List(
    "filesystem-pull-ff", "filesystem-pull-default-reject", "filesystem-pull-merge",
    "filesystem-pull-strict", "filesystem-pull-stale", "filesystem-pull-policy-usage",
    "ssh-pull-ff", "ssh-pull-default-reject", "ssh-pull-merge",
    "ssh-pull-strict", "ssh-pull-stale", "ssh-pull-policy-usage",
    "testrepo-pull-ff", "testrepo-pull-default-reject", "testrepo-pull-merge",
    "testrepo-pull-strict", "testrepo-pull-stale", "testrepo-pull-policy-usage",
    "testcas-pull-ff", "testcas-pull-default-reject", "testcas-pull-merge",
    "testcas-pull-strict", "testcas-pull-stale", "testcas-pull-policy-usage"))
    .concat(List("pull-paused", "pull-resume", "pull-paused-retarget", "pull-resume-retargeted"))
  pure val noop = List("head=main", "new=base", "old=base", "outcome=noop", "parents=[]")
  pure val ancestor = List("head=main", "new=next", "old=next", "outcome=noop", "parents[0]=merge")
  pure val fastForward = List("head=main", "new=next", "old=base", "outcome=fast_forward", "parents[0]=merge")
  pure val joined = List("head=main", "new=joined", "old=base", "outcome=merged", "parents[0]=base", "parents[1]=side")
  pure val strictJoined = List("head=main", "new=strict-joined", "old=clean", "outcome=merged", "parents[0]=clean", "parents[1]=right")
  pure val pulled = List("head=main", "new=pulled", "old=joined", "outcome=merged", "parents[0]=joined", "parents[1]=next")
  type Want = { code: int, status: str, output: List[str], changed: bool, main: str, fetched: bool }
  pure def success(output: List[str], main: str, changed: bool): Want =
    { code: 0, status: "", output: output, changed: changed, main: main, fetched: false }
  pure def rejection(main: str): Want = { code: 1, status: "invalid_state", output: List(), changed: false, main: main, fetched: false }
  pure def usage(main: str): Want = { ...rejection(main), code: 2, status: "invalid_argument" }
  pure val mergeExpected = Map(
    "merge-noop" -> success(noop, "base", false),
    "merge-ancestor" -> success(ancestor, "next", false),
    "merge-ff" -> success(fastForward, "next", true),
    "merge-tag" -> success(fastForward, "next", true),
    "merge-tracking" -> success(fastForward, "next", true),
    "merge-stale" -> rejection("base"), "merge-stale-noop" -> rejection("base"),
    "merge-default" -> success(joined, "joined", true),
    "merge-ff-reject" -> rejection("base"), "merge-strict-unrelated" -> rejection("base"),
    "merge-strict-clean" -> success(strictJoined, "strict-joined", true),
    "merge-strict-conflict" -> rejection("left"), "merge-policy-usage" -> usage("base"),
    "delete-tag" -> success(List("id=next", "name=release", "ref_kind=tag"), "base", true),
    "delete-tag-stale" -> rejection("base"), "delete-tag-absent-guard" -> usage("base"),
    "delete-tag-uppercase" -> usage("base"),
    "pull-paused" -> { ...rejection("paused"), status: "paused" },
    "pull-paused-retarget" -> { ...rejection("paused"), status: "paused" },
    "pull-resume" -> { ...success(List("id=next"), "paused", true), fetched: true },
    "pull-resume-retargeted" -> rejection("paused"))
  pure val pullExpected = Map(
    "ff" -> { ...success(fastForward, "next", true), fetched: true },
    "reject" -> { ...rejection("joined"), fetched: true, changed: true },
    "merge" -> { ...success(pulled, "pulled", true), fetched: true },
    "stale" -> { ...rejection("base"), fetched: true, changed: true }, "usage" -> usage("base"))
  pure val headStates = Map(
    "base" -> List("forward=next", "main=base", "source=side"),
    "next" -> List("forward=next", "main=next", "source=side"),
    "joined" -> List("forward=next", "main=joined", "source=side"),
    "left" -> List("forward=next", "main=left", "source=side"),
    "strict-joined" -> List("forward=next", "main=strict-joined", "source=side"),
    "pulled" -> List("forward=next", "main=pulled", "source=side"),
    "paused" -> List("main=base"))
  pure def wanted(label: str): Want = if (mergeExpected.keys().contains(label)) mergeExpected.get(label)
    else pullExpected.get(pullAliases.get(label))
  pure def verdict(a: Attempt): str = if (not(labels.indices().exists(i => labels[i] == a.label))) "unknown-case"
    else {
      val w = wanted(a.label)
      if (not(a.canonical)) "noncanonical-json"
      else if (a.code != w.code or a.status != w.status) "exit-status"
      else if (a.output != w.output) "representation"
      else if (a.changed != w.changed) "transaction-effects"
      else if (a.heads != headStates.get(w.main)) "head-isolation"
      else if (a.tracking != (if (w.main == "paused")
        (if (w.fetched) List("upstream/review=next") else List())
        else if (w.fetched) List("observed/review=next", "upstream/review=next")
        else List("observed/review=next"))) "tracking-state"
      else if (a.remotes != a.beforeRemotes) "definition-mutation" else "pass"
    }
  pure def historyVerdicts(o: Observation): List[str] = o.attempts.foldl(List(), (out, row) => out.append(verdict(row)))
  pure def verdictAccepted(v: str): bool = v == "pass"
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool =
    e.length() == 1 and v.length() == 1 and e[0].attempts.foldl(List(), (out, row) => out.append(row.label)) == labels
  pure val control: Attempt = { label: "merge-noop", code: 0, status: "", output: noop,
    canonical: true, changed: false, heads: headStates.get("base"),
    tracking: List("observed/review=next"), remotes: List(), beforeRemotes: List() }
  pure val controlsPass = all {
    verdict(control) == "pass",
    verdict({ ...control, output: List() }) == "representation",
    verdict({ ...control, changed: true }) == "transaction-effects",
    verdict({ ...control, heads: List() }) == "head-isolation",
    verdict({ ...control, tracking: List() }) == "tracking-state",
    verdict({ ...control, remotes: List("changed") }) == "definition-mutation",
    verdict({ ...control, code: 1 }) == "exit-status",
    verdict({ ...control, canonical: false }) == "noncanonical-json",
    not(coveragePass(List({ attempts: List(control) }), List(List("pass")))),
  }
}
