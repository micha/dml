// Finite M09 design: one captured base, two node identities, one binding,
// two incremental appends, serialized caller writer. Booleans abstract exact
// stored guard shape and dependency validity. Faults cover dependency/WIP/index
// writes and caller commit. No codecs, unbounded resources, M10 or ABA proof.
module author_append_design {
  type State = { phase: int, base: int, head: int, index: int, expected: int,
    shape: bool, valid: bool, fault: int, poison: bool, count: int,
    pins: Set[int], binding: int, pendingPins: Set[int], pendingBinding: int,
    pendingIndex: int, parent: int, outcome: str }
  var s: State
  action init = {
    nondet shape = Set(false, true).oneOf()
    nondet valid = Set(false, true).oneOf()
    nondet fault = Set(0, 1, 2, 3, 4).oneOf()
    s' = { phase: 0, base: 1, head: 1, index: 1, expected: 1,
      shape: shape, valid: valid, fault: fault, poison: false, count: 0,
      pins: Set(), binding: 0, pendingPins: Set(), pendingBinding: 0,
      pendingIndex: 1, parent: 1, outcome: "pending" }
  }
  action reject(code: str): bool = s' = { ...s, phase: 8, poison: true, outcome: code }
  action step = any {
    all { s.phase == 0, any {
      s' = { ...s, phase: 1 },
      s' = { ...s, phase: 1, head: 2 },
      s' = { ...s, phase: 1, index: 3, pendingIndex: 3 }
    } },
    all { s.phase == 1, if (not(s.shape)) reject("integrity")
      else if (s.head != s.base or s.index != s.expected) reject("conflict")
      else if (not(s.valid)) reject("invalid")
      else s' = { ...s, phase: 2 } },
    all { s.phase == 2, if (s.fault == 1) reject("write") else
      s' = { ...s, phase: 3, pendingPins: s.pins.union(Set(s.count + 1)),
        pendingBinding: s.count + 1 } },
    all { s.phase == 3, if (s.fault == 2) reject("write") else
      s' = { ...s, phase: 4, parent: s.base } },
    all { s.phase == 4, if (s.fault == 3) reject("write") else
      s' = { ...s, phase: 5, pendingIndex: s.expected + 1 } },
    all { s.phase == 5, if (s.fault == 4) reject("commit") else
      s' = { ...s, phase: 6, count: s.count + 1, pins: s.pendingPins,
        binding: s.pendingBinding, index: s.pendingIndex,
        expected: s.pendingIndex, outcome: "ok" } },
    all { s.phase == 6, if (s.count < 2) s' = { ...s, phase: 0 } else s' = s },
    all { s.phase == 8, s' = { ...s, phase: 9, pendingPins: s.pins,
      pendingBinding: s.binding, pendingIndex: s.index } },
    all { s.phase == 9, s' = s }
  }
  val capturedParent = s.parent == 1 and s.base == 1
  val fullRetention = s.pins == 1.to(s.count)
  val overwrittenRetained = s.count == 2 implies (s.binding == 2 and s.pins.contains(1))
  val noImplicitCommit = (s.phase >= 2 and s.phase <= 5) implies s.index == s.expected
  val rollback = s.phase == 9 implies (s.poison and s.pendingPins == s.pins and
    s.pendingBinding == s.binding and s.pendingIndex == s.index)
  val rejectedNoAdoption = s.outcome == "conflict" implies s.expected == s.count + 1
  val safety = capturedParent and fullRetention and overwrittenRetained and
    noImplicitCommit and rollback and rejectedNoAdoption
}
