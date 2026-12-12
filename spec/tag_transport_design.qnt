// Finite M3 preimplementation design: one equal-named head/tag pair, absence or
// two commit IDs, one operation ID, push or tracking receive, serialized atomic
// writer, complete valid incoming closure, exact intent match, and one write
// fault. Legacy profile/manifest selects heads ONLY; explicit typed tag profile
// selects tags ONLY. Sole DMLP v1 descriptors bind the explicit ref kind.
// Tag publication requires absence, even same-tip. Only an exact historical
// kind/name/root/digest receipt acknowledges without consulting current refs or
// objects. Tracking receives CAS exactly but may rewind/diverge. Old closure
// validity is abstracted by one precondition bit; only valid receipts are
// enumerated. No schema/layout, ABA, concurrent readers, crashes, resource
// bounds, codec, or liveness proof.
module tag_transport_design {
  var checked: bool
  var actual: List[int]
  var expected: List[int]
  var objects: bool
  var expectedObjects: bool
  var receipt: int
  var expectedReceipt: int
  var ok: bool
  var expectedOk: bool

  action init = all { checked' = false, actual' = List(0, 0), expected' = List(0, 0),
    objects' = false, expectedObjects' = false, receipt' = 0, expectedReceipt' = 0,
    ok' = false, expectedOk' = false }

  action scenario(aliasKinds: bool, loseGuard: bool, partial: bool,
                  aliasReceipts: bool, overwriteTag: bool, downgrade: bool): bool = {
    nondet headTip = Set(0, 1, 2).oneOf()
    nondet tag = Set(0, 1, 2).oneOf()
    nondet kind = Set(0, 1).oneOf()
    nondet seen = Set(0, 1, 2).oneOf()
    nondet target = Set(1, 2).oneOf()
    nondet operation = Set("push", "fetch").oneOf()
    nondet fault = Set(false, true).oneOf()
    nondet valid = Set(false, true).oneOf()
    nondet profile = Set(0, 1, 2).oneOf() // 0 legacy head, 1 typed tag, 2 invalid
    nondet savedKind = Set(0, 1, 4).oneOf() // abstract markers: 0 absent, 1 head, 4 tag; not byte versions
    nondet savedTarget = Set(1, 2).oneOf()
    nondet intentMatches = Set(false, true).oneOf() // saved name/expectation/digest
    val before = List(headTip, tag)
    val version = if (kind == 0) 1 else 4
    val compatible = profile == kind
    val historical = operation == "push" and savedKind != 0
    val exactReceipt = historical and savedKind == version and savedTarget == target and intentMatches
    val guard = if (operation == "push" and kind == 1) before[1] == 0
                else before[kind] == seen
    val publish = compatible and not(historical) and valid and guard and not(fault)
    val selected = if (aliasKinds) 0 else kind
    val actualCompatible = compatible or (downgrade and profile == 0 and kind == 1)
    val actualReceipt = historical and (aliasReceipts or savedKind == version) and savedTarget == target and intentMatches
    val actualGuard = loseGuard or (if (operation == "push" and kind == 1)
      before[selected] == 0 or (overwriteTag and before[selected] == target)
      else before[selected] == seen)
    val actualPublish = actualCompatible and not(historical) and valid and actualGuard and (not(fault) or partial)
    all {
      not(checked), checked' = true,
      expected' = if (publish) before.replaceAt(kind, target) else before,
      actual' = if (actualPublish) before.replaceAt(selected, target) else before,
      expectedObjects' = (publish and before[kind] != target),
      objects' = (actualPublish and before[selected] != target),
      expectedReceipt' = if (publish and operation == "push") version else savedKind,
      receipt' = if (actualPublish and operation == "push") version else savedKind,
      expectedOk' = (compatible and (exactReceipt or publish)),
      ok' = (actualCompatible and (actualReceipt or actualPublish))
    }
  }
  action step = scenario(false, false, false, false, false, false)
  action badKindAlias = scenario(true, false, false, false, false, false)
  action badLostGuard = scenario(false, true, false, false, false, false)
  action badPartialPublish = scenario(false, false, true, false, false, false)
  action badReceiptAlias = scenario(false, false, false, true, false, false)
  action badTagOverwrite = scenario(false, false, false, false, true, false)
  action badLegacyTag = scenario(false, false, false, false, false, true)
  val safety = not(checked) or (actual == expected and objects == expectedObjects and
    receipt == expectedReceipt and ok == expectedOk)
}
