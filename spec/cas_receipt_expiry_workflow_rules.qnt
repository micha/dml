module cas_receipt_expiry_workflow_rules {
  type Attempt = { label: str, status: str, receipts: List[str], stamps: List[int],
    sameMetadata: bool, sameObjects: bool, heads: List[str], cas: int, removed: int }
  type Observation = { attempts: List[Attempt] }
  pure val labels = List("default-off", "boundary", "expired-publish", "failed-guard", "failed-cas", "retry-stamp",
    "cached-force-collision", "cached-retry-stamp", "cached-expiry-crossing", "cached-sametip-crossing", "cached-damaged-published", "explicit-inclusive", "gc-expired", "gc-live-head", "gc-conflict")
  pure def accepted(a: Attempt): bool = {
    val writes = Set("default-off", "boundary", "expired-publish").contains(a.label)
    val gc = Set("gc-expired", "gc-live-head").contains(a.label)
    val explicit = a.label == "explicit-inclusive"
    val damaged = a.label == "cached-damaged-published"
    // Exact historical identity precedes TTL/source/payload. Crossing a clock
    // boundary never silently republishes that operation or refreshes its stamp.
    val status = if (Set("failed-guard", "cached-force-collision").contains(a.label)) "invalid_state"
      else if (Set("failed-cas", "gc-conflict").contains(a.label)) "conflict" else "ok"
    all {
      a.status == status,
      a.receipts == (if (gc) List() else if (damaged) List("first", "neighbor", "other")
        else if (explicit) List("neighbor")
        else if (a.label == "expired-publish") List("neighbor", "new")
        else if (writes) List("first", "neighbor", "new") else List("first", "neighbor")),
      a.stamps == (if (gc) List() else if (damaged) List(10, 15, 15)
        else if (explicit) List(15)
        else if (a.label == "expired-publish") List(15, 21)
        else if (writes) List(10, 15, if (a.label == "boundary") 20 else 21) else List(10, 15)),
      a.sameMetadata == not(writes or gc or explicit),
      // The complete catalog remains live after receipt TTL/prune/ref deletion.
      a.sameObjects,
      a.heads == (if (Set("gc-expired", "gc-conflict").contains(a.label)) List()
        else if (damaged) List("other", "review") else List("review")),
      a.cas == (if (writes or gc or explicit or Set("failed-cas", "gc-conflict").contains(a.label)) 1 else 0),
      a.removed == (if (explicit) 1 else if (gc) 0 else -1),
    }
  }
  pure def historyVerdicts(o: Observation): List[str] = o.attempts.foldl(List(), (out, a) =>
    out.append(if (accepted(a)) "pass" else "cas_expiry_contract"))
  pure def verdictAccepted(v: str): bool = v == "pass"
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool = e.length() == 1 and v.length() == 1 and
    e[0].attempts.foldl(List(), (out, a) => out.append(a.label)) == labels
  pure val control: Attempt = { label: "cached-retry-stamp", status: "ok", receipts: List("first", "neighbor"),
    stamps: List(10, 15), sameMetadata: true, sameObjects: true, heads: List("review"), cas: 0, removed: -1 }
  pure val controlsPass = all { accepted(control),
    not(accepted({ ...control, stamps: List(10, 30) })),
    not(accepted({ ...control, label: "cached-force-collision" })),
    not(accepted({ ...control, sameMetadata: false })),
    not(accepted({ ...control, sameObjects: false })),
    accepted({ ...control, label: "cached-expiry-crossing" }),
    accepted({ ...control, label: "cached-sametip-crossing" }),
    not(accepted({ ...control, label: "cached-sametip-crossing", stamps: List(10, 31) })),
    accepted({ ...control, label: "cached-damaged-published", receipts: List("first", "neighbor", "other"),
      stamps: List(10, 15, 15), heads: List("other", "review") }),
  }
}
