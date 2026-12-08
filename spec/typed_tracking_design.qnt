// Finite preimplementation design. One remote and equal head/tag names, each
// absent or targeting one of two already-local commits. A serialized writer
// atomically compares raw expected IDs, advances/deletes one typed row, and
// commits or rolls back a prior object write. Invalid target, layout and write
// fault reject. Schema-1 open rejects; no migration/old-binary/ABA/crash/liveness
// proof. Three incorrect controls expose kind aliasing, lost CAS, partial commit.
module typed_tracking_design {
  var checked: bool
  var actual: List[int]
  var expected: List[int]
  var objects: bool
  var expectedObjects: bool
  action init = all { checked' = false, actual' = List(0, 0), expected' = List(0, 0),
    objects' = false, expectedObjects' = false }
  action scenario(aliasKinds: bool, loseGuard: bool, partial: bool): bool = {
    nondet headTip = Set(0, 1, 2).oneOf()
    nondet tag = Set(0, 1, 2).oneOf()
    nondet kind = Set(0, 1).oneOf()
    nondet seen = Set(0, 1, 2).oneOf()
    nondet target = Set(0, 1, 2).oneOf()
    nondet op = Set("advance", "delete").oneOf()
    nondet fault = Set(false, true).oneOf()
    nondet commit = Set(false, true).oneOf()
    nondet schema = Set(1, 2).oneOf()
    nondet layout = Set(false, true).oneOf()
    val before = List(headTip, tag)
    val selected = if (aliasKinds) 0 else kind
    val valid = schema == 2 and layout and (op == "delete" or target != 0)
    val guard = if (op == "delete") seen != 0 and before[kind] == seen else before[kind] == seen
    val performed = valid and (if (loseGuard) true else
      if (op == "delete") seen != 0 and before[selected] == seen else before[selected] == seen)
    val after = if (op == "delete") 0 else target
    val publish = performed and commit and (not(fault) or partial)
    all { not(checked), checked' = true,
      expected' = if (valid and guard and commit and not(fault)) before.replaceAt(kind, after) else before,
      actual' = if (publish) before.replaceAt(selected, after) else before,
      expectedObjects' = (valid and guard and commit and not(fault)), objects' = publish }
  }
  action step = scenario(false, false, false)
  action badKindAlias = scenario(true, false, false)
  action badLostGuard = scenario(false, true, false)
  action badPartialPublish = scenario(false, false, true)
  val safety = not(checked) or (actual == expected and objects == expectedObjects)
}
