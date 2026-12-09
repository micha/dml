// M5 finite preimplementation design: one saved remote definition, a pinned
// handle, two endpoint identities, and equal-named typed head/tag tracking rows.
// 0 means absent; tracking 3 is an unprunable malformed namespace row. An adjacent
// remote and local refs are represented by unchanged sentinels. One serialized
// writer compares the pinned definition and ALL explicit tracking expectations,
// prunes and deletes/recreates atomically. A fault after the first prune rolls
// back. Lookup/ref selection/options cloning perform no external IO or refresh.
// Descriptor JSON validation, native bytes/statuses, process/crash/ABA, threads,
// concurrent readers and liveness are outside this bounded ordering model.
module remote_descriptors_design {
  type Repo = { definition: int, head: int, tag: int, adjacent: int, local: int }
  var checked: bool
  var actual: Repo
  var expected: Repo
  var actualSuccess: bool
  var expectedSuccess: bool
  var pin: int
  var expectedPin: int
  var externalIO: bool
  pure val empty: Repo = { definition: 0, head: 0, tag: 0, adjacent: 7, local: 8 }
  action init = all { checked' = false, actual' = empty, expected' = empty,
    actualSuccess' = false, expectedSuccess' = false, pin' = 0,
    expectedPin' = 0, externalIO' = false }
  action scenario(refreshPin: bool, blindPrune: bool, aliasKinds: bool,
                  partial: bool, eagerLookup: bool, reuseOrphan: bool): bool = {
    nondet observed = Set(1, 2).oneOf()
    nondet current = Set(0, 1, 2).oneOf()
    nondet headTip = Set(0, 1, 2, 3).oneOf()
    nondet tag = Set(0, 1, 2, 3).oneOf()
    nondet seenHead = Set(0, 1, 2).oneOf()
    nondet seenTag = Set(0, 1, 2).oneOf()
    nondet target = Set(1, 2).oneOf()
    nondet fault = Set(false, true).oneOf()
    nondet op = Set("create", "delete", "retarget", "lookup", "headHandle", "tagHandle", "options").oneOf()
    val before = { ...empty, definition: current, head: headTip, tag: tag }
    val isRead = Set("lookup", "headHandle", "tagHandle", "options").contains(op)
    val prunable = headTip != 3 and tag != 3
    val exactTips = headTip == seenHead and tag == seenTag and prunable
    val pinned = current == observed
    val createGuard = current == 0 and headTip == 0 and tag == 0
    val allowed = if (isRead) true else if (op == "create") createGuard else pinned and exactTips
    val guard = if (isRead) true else if (op == "create")
      current == 0 and (reuseOrphan or (headTip == 0 and tag == 0))
      else (if (refreshPin) current != 0 else pinned) and
        (if (blindPrune) prunable else if (aliasKinds)
          headTip == seenTag and tag == seenHead and prunable else exactTips)
    val success = allowed and (isRead or not(fault))
    val performed = guard and (isRead or not(fault))
    val nextDefinition = if (op == "delete") 0 else target
    val after = if (op == "create") { ...before, definition: target }
      else { ...before, definition: nextDefinition, head: 0, tag: 0 }
    all { not(checked), checked' = true,
      expected' = if (success and not(isRead)) after else before,
      actual' = if (performed and not(isRead)) after
        else if (partial and fault and guard and not(isRead) and op != "create")
          { ...before, head: 0 } else before,
      expectedSuccess' = success, actualSuccess' = performed,
      expectedPin' = observed, pin' = if (refreshPin and not(isRead)) current else observed,
      externalIO' = (eagerLookup and isRead) }
  }
  action step = scenario(false, false, false, false, false, false)
  action badRefreshPin = scenario(true, false, false, false, false, false)
  action badBlindPrune = scenario(false, true, false, false, false, false)
  action badKindAlias = scenario(false, false, true, false, false, false)
  action badPartialPublish = scenario(false, false, false, true, false, false)
  action badEagerLookup = scenario(false, false, false, false, true, false)
  action badOrphanReuse = scenario(false, false, false, false, false, true)
  val safety = not(checked) or (actual == expected and actualSuccess == expectedSuccess and
    pin == expectedPin and not(externalIO))
}
