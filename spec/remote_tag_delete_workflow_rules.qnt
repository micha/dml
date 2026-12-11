// CLI workflow verdicts derive only from scenario inputs, never observed output.
module remote_tag_delete_workflow_rules {
  type Attempt = { label: str, backend: str, scenario: str, code: int, status: str,
    canonical: bool, output: List[str], localUnchanged: bool, removed: List[str],
    added: List[str], modified: List[str], filesChanged: List[str] }
  type Observation = { attempts: List[Attempt] }
  pure val backends = List("filesystem", "ssh", "testnative", "testcas")
  pure def labels(backend: str): List[str] = List("missing", "mismatch", "unguarded", "absent-guard", "uppercase-guard", "short-guard")
    .concat(if (Set("ssh", "testnative").contains(backend)) List("unsupported") else List())
    .concat(List("delete", "repeat", "tip-absent", "head-preserved", "lookup", "resume-push"))
    .concat(if (backend == "filesystem") List("self") else List())
    .concat(if (backend != "filesystem") List("unknown-before", "still-present", "reject-close", "malformed", "malformed-absent", "success-close", "close-absent", "unknown-after", "unknown-absent") else List())
  pure def usage(label: str): bool = Set("unguarded", "absent-guard", "uppercase-guard", "short-guard").contains(label)
  pure def unknown(label: str): bool = Set("unknown-before", "reject-close", "malformed", "success-close", "unknown-after").contains(label)
  pure def deletion(label: str): bool = Set("delete", "malformed", "success-close", "unknown-after").contains(label)
  pure def status(label: str): str = if (usage(label)) "invalid_argument"
    else if (unknown(label)) "outcome_unknown"
    else if (Set("missing", "repeat", "tip-absent", "malformed-absent", "close-absent", "unknown-absent").contains(label)) "not_found"
    else if (label == "self") "invalid_argument"
    else if (label == "mismatch") "invalid_state"
    else if (label == "unsupported") "unsupported_profile" else ""
  pure def output(label: str): List[str] = if (status(label) != "") List()
    else if (label == "delete") List("id=base", "name=review", "ref_kind=tag", "remote=upstream")
    else List(if (label == "head-preserved") "id=side" else "id=base")
  pure def accepted(a: Attempt): bool = all {
    backends.foldl(false, (found, backend) => found or backend == a.backend),
    labels(a.backend).foldl(false, (found, label) => found or label == a.scenario),
    a.status == (if (a.backend == "testcas" and a.scenario == "reject-close") "transport_error" else status(a.scenario)),
    a.code == (if (usage(a.scenario)) 2 else if (a.status == "") 0 else 1),
    a.output == output(a.scenario), a.canonical, a.localUnchanged,
    a.removed == (if (deletion(a.scenario)) List(if (a.backend == "testcas") "tags/review" else "refs/tags/review") else List()),
    a.added == List(), a.modified == List(), a.filesChanged == List(),
  }
  pure def verdict(a: Attempt): str = if (accepted(a)) "pass" else "remote_tag_delete_contract"
  pure def historyVerdicts(o: Observation): List[str] = o.attempts.foldl(List(), (out, a) => out.append(verdict(a)))
  pure def verdictAccepted(v: str): bool = v == "pass"
  pure val order = backends.foldl(List(), (out, backend) => labels(backend).foldl(out, (rows, label) => rows.append((backend, label))))
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool = e.length() == 1 and v.length() == 1 and
    e[0].attempts.foldl(List(), (out, a) => out.append((a.backend, a.scenario))) == order
  pure val control: Attempt = { label: "control", backend: "filesystem", scenario: "delete", code: 0,
    status: "", canonical: true, output: List("id=base", "name=review", "ref_kind=tag", "remote=upstream"),
    localUnchanged: true, removed: List("refs/tags/review"), added: List(), modified: List(), filesChanged: List() }
  pure val controlsPass = all {
    verdict(control) == "pass",
    verdict({ ...control, localUnchanged: false }) != "pass",
    verdict({ ...control, removed: List("refs/heads/review") }) != "pass",
    verdict({ ...control, removed: List("refs/tags/review", "meta/push-receipts/first") }) != "pass",
    verdict({ ...control, modified: List("refs/tags/other") }) != "pass",
    verdict({ ...control, filesChanged: List("pieces/old") }) != "pass",
    verdict({ ...control, scenario: "unknown-after" }) != "pass",
    verdict({ ...control, scenario: "mismatch", code: 1, status: "invalid_state", output: List() }) != "pass",
  }
}
