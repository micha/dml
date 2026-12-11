// Independent application verdicts, separate from one-C-call core replay.
module force_receipt_expiry_workflow_rules {
  type Attempt = { backend: str, label: str, status: str, code: int, tip: str,
    receipts: List[str], force: bool, timestamps: bool }
  type Observation = { attempts: List[Attempt] }
  pure val backends = List("filesystem", "ssh", "testnative", "testcas")
  pure def labels(backend: str): List[str] = List("initial", "nonff", "stale", "forced", "force-collision", "tag-force", "no-lease")
    .concat(if (backend == "testnative") List("missing-capability") else List())
    .concat(if (backend == "ssh") List("native-ttl-publish") else List())
    .concat(List("age-none", "bad-duration", "age-mixed"))
    .concat(if (backend == "testcas") List("ttl-on", "ttl-publish") else List())
    .concat(List("expired-lookup"))
    .concat(if (backend == "testcas") List("ttl-off") else List())
  pure def status(label: str): str = if (Set("nonff", "stale", "force-collision").contains(label)) "invalid_state"
    else if (Set("tag-force", "no-lease", "bad-duration", "age-mixed").contains(label)) "invalid_argument"
    else if (label == "missing-capability") "unsupported_profile"
    else if (label == "expired-lookup") "not_found" else ""
  pure def accepted(a: Attempt): bool = {
    val early = Set("initial", "nonff", "stale").contains(a.label)
    val expired = Set("ttl-publish", "expired-lookup", "ttl-off").contains(a.label)
    val nativeTTL = a.backend == "ssh" and Set("native-ttl-publish", "age-none", "bad-duration", "age-mixed").contains(a.label)
    all {
      a.status == status(a.label),
      a.code == (if (status(a.label) == "") 0 else if (status(a.label) == "invalid_argument") 2 else 1),
      a.tip == (if (early) "base" else "side"),
      a.receipts == (if (early) List("initial") else if (expired)
        (if (a.backend == "testcas") List("ttl-publish") else List())
        else if (nativeTTL) List("forced", "initial", "native-ttl-publish") else List("forced", "initial")),
      a.force == (not(early) and not(expired)),
      a.timestamps == (a.label != "ttl-on"),
    }
  }
  pure def historyVerdicts(o: Observation): List[str] = o.attempts.foldl(List(), (out, a) => out.append(if (accepted(a)) "pass" else "force_expiry_contract"))
  pure def verdictAccepted(v: str): bool = v == "pass"
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool = e.length() == 1 and v.length() == 1 and
    e[0].attempts.foldl(List(), (out, a) => out.append((a.backend, a.label))) ==
      backends.foldl(List(), (out, b) => labels(b).foldl(out, (rows, l) => rows.append((b, l))))
  pure val control: Attempt = { backend: "filesystem", label: "forced", status: "", code: 0,
    tip: "side", receipts: List("forced", "initial"), force: true, timestamps: true }
  pure val controlsPass = all { accepted(control),
    not(accepted({ ...control, force: false })),
    not(accepted({ ...control, label: "stale" })),
    not(accepted({ ...control, label: "expired-lookup", status: "", code: 0 })),
    not(accepted({ ...control, timestamps: false })),
    not(accepted({ ...control, receipts: List("forced") })),
  }
}
