// Finite preimplementation design: one tag name (absent/two commit IDs),
// create-only publication and value-based expected deletion in one serialized
// transaction. Include a prior staged-object write to check rollback of all
// writes, not merely the tag row. Covers explicit abort and injected write fault.
// No native codec, crash, concurrent reader, generation/ABA or liveness proof.
module local_tags_design {
  var checked: bool
  var expected: int
  var result: int
  var expectedObjects: bool
  var resultObjects: bool
  action init = all { checked' = false, expected' = 0, result' = 0,
    expectedObjects' = false, resultObjects' = false }
  action scenario(overwrite: bool, guard: bool, rollback: bool): bool = {
    nondet before = Set(0, 1, 2).oneOf()
    nondet target = Set(1, 2).oneOf()
    nondet seen = Set(0, 1, 2).oneOf()
    nondet operation = Set("create", "delete").oneOf()
    nondet fault = Set(false, true).oneOf()
    nondet commit = Set(false, true).oneOf()
    val allowed = if (operation == "create") before == 0 else before != 0 and before == seen
    val performed = if (operation == "create") before == 0 or overwrite
      else before != 0 and (before == seen or guard)
    val changed = if (operation == "create") target else 0
    val publish = performed and commit and (not(fault) or rollback)
    all { not(checked), checked' = true,
      expected' = if (allowed and not(fault) and commit) changed else before,
      result' = if (publish) changed else before,
      expectedObjects' = (allowed and not(fault) and commit),
      resultObjects' = publish }
  }
  action step = scenario(false, false, false)
  action badOverwrite = scenario(true, false, false)
  action badLostGuard = scenario(false, true, false)
  action badPartialPublish = scenario(false, false, true)
  val safety = not(checked) or (result == expected and resultObjects == expectedObjects)
}
