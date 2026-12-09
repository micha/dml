// Application workflows, not disguised core replay. Complete raw LMDB inventories
// are closed golden sets: no extra/wrong/duplicate row, lost guard, implicit prune,
// changed local/adjacent ref, immutable mutation or persisted runtime secret passes.
module remote_descriptors_workflow_rules {
  type Attempt = { op: str, args: List[str], status: str, beforeRaw: List[List[str]], afterRaw: List[List[str]],
    pinBefore: str, pinAfter: str, current: str, selectors: List[str], surface: List[str],
    options: str, oldOptions: str, markerInRepr: int, damage: List[str], extra: str }
  type Observation = { attempts: List[Attempt] }
  pure val modes = List("lookup", "options", "options_retarget", "retarget", "delete", "retarget_prune", "delete_prune", "omit_head", "omit_tag",
    "stale_head", "stale_tag", "stale_definition_delete", "stale_definition_retarget",
    "stale_definition_with_prunes", "missing_definition", "value_aba", "mapping_pop", "mapping_pop_active", "mapping_del_active",
    "orphan_create", "malformed_width_delete", "malformed_suffix_retarget", "damaged_orphan_create_width",
    "damaged_orphan_create_suffix", "stored_noncanonical", "stored_reserved")
  pure val tracked = Set("retarget_prune", "delete_prune", "omit_head", "omit_tag", "stale_head", "stale_tag", "stale_definition_with_prunes",
    "mapping_pop_active", "mapping_del_active", "malformed_width_delete", "malformed_suffix_retarget",
    "orphan_create", "damaged_orphan_create_width", "damaged_orphan_create_suffix")
  pure val absent = Set("missing_definition", "orphan_create", "damaged_orphan_create_width", "damaged_orphan_create_suffix")
  pure val staleDefinition = Set("stale_definition_delete", "stale_definition_retarget", "stale_definition_with_prunes")
  pure val changed = Set("retarget", "retarget_prune", "options_retarget")
  pure val deleted = Set("delete", "delete_prune", "value_aba", "mapping_pop")
  pure val failed = Set("omit_head", "omit_tag", "stale_head", "stale_tag", "stale_definition_delete", "stale_definition_retarget",
    "stale_definition_with_prunes", "missing_definition", "mapping_pop_active", "mapping_del_active", "orphan_create",
    "malformed_width_delete", "malformed_suffix_retarget", "damaged_orphan_create_width", "damaged_orphan_create_suffix",
    "stored_noncanonical", "stored_reserved")
  pure val a = "d371ef52cac51307726f79c02f367a56"
  pure val b = "964f70d29d2e06523c0fded8f1d94528"
  pure val one = "7b22686f7374223a226f6e65227d"
  pure val two = "7b22686f7374223a2274776f227d"
  pure val noncanonical = "7b22686f7374223a20226f6e65227d"
  pure val reserved = "7b2270696563655f627564676574223a317d"
  pure val remoteKey = "6d6574612f72656d6f7465732f6f726967696e"
  pure val headKey = "726566732f72656d6f7465732f6f726967696e2f68656164732f73616d65"
  pure val tagKey = "726566732f72656d6f7465732f6f726967696e2f746167732f73616d65"
  pure val suffixKey = "726566732f72656d6f7465732f6f726967696e2f746167732f73616d652f6578747261"
  pure def definition(target: str): List[str] = List(remoteKey, if (target == one)
    "444d4c5201030e007373687b22686f7374223a226f6e65227d" else "444d4c5201030e007373687b22686f7374223a2274776f227d")
  pure val stable = List(
    List("6d6574612f736368656d61", "444d4c310100010018000000000000000000000002000000"),
    List("6f626a656374732f74726565732f3364353961366139653937326535303634333937363463303733343738313634", "444d4c310100050018000000000000000000000000000000"),
    List("6f626a656374732f636f6d6d6974732f6433373165663532636163353133303737323666373963303266333637613536", "444d4c31010006002800000000000000000000003d59a6a9e972e506439764c07347816400000000"),
    List("6f626a656374732f636f6d6d6974732f3936346637306432396432653036353233633066646564386631643934353238", "444d4c31010006003800000000000000000000003d59a6a9e972e506439764c07347816401000000d371ef52cac51307726f79c02f367a56"),
    List("726566732f68656164732f6d61696e", a), List("726566732f746167732f6c6f63616c", a),
    List("6d6574612f72656d6f7465732f6f726967696e32", "444d4c5201030e007373687b22686f7374223a2274776f227d"),
    List("726566732f72656d6f7465732f6f726967696e322f68656164732f73616d65", a),
    List("726566732f72656d6f7465732f6f726967696e322f746167732f73616d65", a))
  pure def damage(mode: str): List[str] =
    if (Set("malformed_width_delete", "damaged_orphan_create_width").contains(mode)) List(tagKey, "73686f7274")
    else if (Set("malformed_suffix_retarget", "damaged_orphan_create_suffix").contains(mode)) List(suffixKey, "00000000000000000000000000000000")
    else List()
  pure def currentBefore(mode: str): str = if (absent.contains(mode)) ""
    else if (staleDefinition.contains(mode)) two else if (mode == "stored_noncanonical") noncanonical
    else if (mode == "stored_reserved") reserved else one
  pure def before(mode: str): List[List[str]] = {
    val withDefinition = if (absent.contains(mode)) stable
      else stable.append(if (mode == "stored_noncanonical") List(remoteKey, "444d4c5201030f007373687b22686f7374223a20226f6e65227d")
        else if (mode == "stored_reserved") List(remoteKey, "444d4c5201061200637573746f6d7b2270696563655f627564676574223a317d")
        else definition(currentBefore(mode)))
    val withTracking = if (not(tracked.contains(mode))) withDefinition else withDefinition.concat(List(
      List(headKey, if (mode == "stale_head") b else a),
      if (Set("malformed_width_delete", "damaged_orphan_create_width").contains(mode)) damage(mode)
        else List(tagKey, if (mode == "stale_tag") b else a)))
    if (Set("malformed_suffix_retarget", "damaged_orphan_create_suffix").contains(mode)) withTracking.append(damage(mode))
    else withTracking
  }
  pure def exact(actual: List[List[str]], expected: List[List[str]]): bool =
    actual.length() == expected.length() and
      actual.foldl(Set(), (out, row) => out.union(Set(row))) == expected.foldl(Set(), (out, row) => out.union(Set(row)))
  pure def verdict(row: Attempt): str = {
    val mode = row.op
    val after = if (changed.contains(mode)) stable.append(definition(two))
      else if (deleted.contains(mode)) stable else before(mode)
    val target = if (changed.contains(mode)) two else if (deleted.contains(mode)) "" else currentBefore(mode)
    val expectedStatus = if (Set("malformed_width_delete", "malformed_suffix_retarget", "stored_noncanonical", "stored_reserved").contains(mode))
      "integrity_error" else if (failed.contains(mode)) "invalid_state" else "ok"
    if (not(modes.foldl(false, (seen, candidate) => seen or candidate == mode))) "unknown_mode"
    else if (not(exact(row.beforeRaw, before(mode)))) "initial_inventory"
    else if (row.status != expectedStatus) "guard_status"
    else if (not(exact(row.afterRaw, after)) or row.current != target) "atomic_inventory"
    else if (row.pinBefore != one or row.pinAfter != one) "pin_refreshed"
    else if (row.damage != damage(mode)) "damage_not_exercised"
    else if (mode == "lookup" and (row.selectors != List("head", "same", "origin", "tag", "same", "origin") or
      row.surface != List("push:0", "fetch:1", "pull:0", "prepare:0", "push:1", "fetch:1", "pull:1", "prepare:1",
        "push:0", "fetch:1", "pull:0", "prepare:0", "push:0", "fetch:1", "pull:0", "prepare:0"))) "lazy_identity"
    else if (Set("options", "options_retarget").contains(mode) and (row.markerInRepr != -1 or
      row.oldOptions != "7b2270696563655f627564676574223a302c2272756e74696d655f6f7074696f6e73223a7b2263726564656e7469616c73223a7b22746f6b656e223a5b227365637265742d65787465726e616c2d6f6e6c79225d7d7d2c2274696d656f7574223a337d" or
      row.options != (if (mode == "options_retarget") "7b7d" else
        "7b2270696563655f627564676574223a302c2272756e74696d655f6f7074696f6e73223a7b22776f726b657273223a327d7d"))) "external_options"
    else "pass"
  }
  pure def historyVerdicts(o: Observation): List[str] = o.attempts.foldl(List(), (out, row) => out.append(verdict(row)))
  pure def verdictAccepted(v: str): bool = v == "pass"
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool =
    e.length() == 1 and v.length() == 1 and e[0].attempts.foldl(List(), (out, row) => out.append(row.op)) == modes
  pure val control: Attempt = { op: "retarget_prune", args: List(), status: "ok", beforeRaw: before("retarget_prune"),
    afterRaw: stable.append(definition(two)), pinBefore: one, pinAfter: one, current: two, selectors: List(), surface: List(),
    options: "", oldOptions: "", markerInRepr: -1, damage: List(), extra: "" }
  pure val controlsPass = all {
    verdict(control) == "pass",
    verdict({ ...control, afterRaw: control.afterRaw.append(definition(two)) }) == "atomic_inventory",
    verdict({ ...control, afterRaw: control.afterRaw.append(List(headKey, a)) }) == "atomic_inventory",
    verdict({ ...control, beforeRaw: control.beforeRaw.append(List("00", "00")) }) == "initial_inventory",
    verdict({ ...control, beforeRaw: before("stale_head") }) == "initial_inventory",
    verdict({ ...control, pinAfter: two }) == "pin_refreshed",
    verdict({ ...control, op: "omit_tag", status: "invalid_state", beforeRaw: before("omit_tag"),
      afterRaw: before("omit_tag"), current: one }) == "pass",
    verdict({ ...control, op: "omit_tag", status: "invalid_state", beforeRaw: before("omit_tag"),
      afterRaw: before("omit_tag").select(row => row[0] != headKey), current: one }) == "atomic_inventory",
    verdict({ ...control, op: "malformed_width_delete", status: "integrity_error", beforeRaw: before("malformed_width_delete"),
      afterRaw: before("malformed_width_delete"), current: one, damage: damage("malformed_width_delete") }) == "pass",
    verdict({ ...control, op: "lookup", beforeRaw: before("lookup"), afterRaw: before("lookup"), current: one }) == "lazy_identity",
    verdict({ ...control, op: "options_retarget", beforeRaw: before("options_retarget") }) == "external_options",
  }
}
