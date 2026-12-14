// Application workflow evidence, separate from one-call native API replay.
// Fixture has three small live packs (one duplicate datum), one receipt-only
// dead pack, two merge parents and a tag. Original physical objects survive.
module packed_repack_workflow_rules {
  type Attempt = { label: str, code: int, status: str, canonical: bool, output: bool,
    resultKeys: List[str], kept: int, replaced: int, new: int, attempted: bool,
    published: bool, unknown: bool, terminal: bool, closed: bool,
    puts: int, cas: int, heads: int, deletes: int, lists: int, operations: List[str],
    originalPacksPreserved: bool, metadataPreserved: bool, metadataChanged: bool,
    localPreserved: bool, catalogCount: int, exactLive: bool, readerStatus: str }
  type Observation = { attempts: List[Attempt] }
  pure val labels = List("coalesce", "noop", "cas-conflict", "close-loss",
    "false-cas-close-loss", "missing-live-pack", "damaged-live-pack", "budget-rejected",
    "quiescence-rejected", "remote-required", "repository-rejected")
  pure val usage = Set("budget-rejected", "quiescence-rejected", "remote-required")
  pure val writes = Set("coalesce", "cas-conflict", "close-loss", "false-cas-close-loss")
  pure val changed = Set("coalesce", "close-loss")
  pure val resultFields = List("attempted", "closed", "kept_packs", "new_packs", "published",
    "replaced_packs", "terminal", "unknown")
  pure def status(label: str): str =
    if (Set("coalesce", "noop").contains(label)) "ok"
    else if (label == "cas-conflict") "conflict"
    else if (Set("close-loss", "false-cas-close-loss").contains(label)) "outcome_unknown"
    else if (Set("missing-live-pack", "damaged-live-pack").contains(label)) "integrity_error"
    else if (usage.contains(label)) "usage" else "unsupported_profile"
  pure def accepted(a: Attempt): bool = all {
    a.status == status(a.label),
    a.code == (if (usage.contains(a.label)) 2 else if (status(a.label) == "ok") 0 else 1),
    a.canonical, a.output == Set("coalesce", "noop").contains(a.label),
    a.originalPacksPreserved, a.metadataPreserved, a.localPreserved,
    a.deletes == 0, a.lists == 0,
    a.metadataChanged == changed.contains(a.label),
    a.catalogCount == (if (Set("coalesce", "noop", "close-loss").contains(a.label)) 1 else 4),
    a.exactLive == Set("coalesce", "noop", "close-loss").contains(a.label),
    a.readerStatus == (if (a.label == "coalesce") "ok" else "not_run"),
    a.puts == (if (writes.contains(a.label)) 1 else 0),
    a.cas == (if (writes.contains(a.label)) 1 else 0),
    a.heads == (if (Set("cas-conflict", "close-loss", "false-cas-close-loss").contains(a.label)) 1 else 0),
    if (Set("coalesce", "noop").contains(a.label)) all {
      a.resultKeys == resultFields, a.kept == (if (a.label == "noop") 1 else 0),
      a.replaced == (if (a.label == "coalesce") 4 else 0),
      a.new == (if (a.label == "coalesce") 1 else 0),
      a.attempted == (a.label == "coalesce"), a.published == (a.label == "coalesce"),
      not(a.unknown), a.terminal, a.closed,
    } else a.resultKeys == List(),
    if (usage.contains(a.label) or a.label == "repository-rejected") a.operations == List() else true,
  }
  pure def historyVerdicts(o: Observation): List[str] =
    o.attempts.foldl(List(), (out, a) => out.append(if (accepted(a)) "pass" else "online-repack-contract"))
  pure def verdictAccepted(v: str): bool = v == "pass"
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool =
    e.length() == 1 and v.length() == 1 and e[0].attempts.foldl(List(), (out, a) => out.append(a.label)) == labels
  pure val control: Attempt = { label: "coalesce", code: 0, status: "ok", canonical: true,
    output: true, resultKeys: resultFields, kept: 0, replaced: 4, new: 1, attempted: true,
    published: true, unknown: false, terminal: true, closed: true, puts: 1, cas: 1,
    heads: 0, deletes: 0, lists: 0, operations: List(), originalPacksPreserved: true,
    metadataPreserved: true, metadataChanged: true, localPreserved: true,
    catalogCount: 1, exactLive: true, readerStatus: "ok" }
  pure val controlsPass = all {
    accepted(control), not(accepted({...control, deletes: 1})),
    not(accepted({...control, cas: 2})), not(accepted({...control, heads: 1})),
    not(accepted({...control, originalPacksPreserved: false})),
    not(accepted({...control, metadataPreserved: false})),
    not(accepted({...control, localPreserved: false})),
    not(accepted({...control, readerStatus: "integrity_error"})),
    not(accepted({...control, closed: false})), not(accepted({...control, exactLive: false})),
  }
}
