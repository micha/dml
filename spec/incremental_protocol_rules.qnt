module incremental_protocol_rules {
  type Attempt = { mode: str, status: str, published: bool, unchanged: bool, batch: List[bool], heads: List[str] }
  type FrameAttempt = { mode: str, status: str, fixtureBytes: int, replyBytes: int, headCount: int,
    headsExact: bool, headsSorted: bool, batchCount: int, batchAllAbsent: bool,
    clean: bool, reaped: bool, unchanged: bool }
  type Observation = { attempts: List[Attempt], frames: List[FrameAttempt] }
  pure val modes = List("lying-inventory", "missing-after-probe", "corrupt-after-probe", "typed-row", "thin-native",
    "second-parent", "divergent", "cache-filesystem-fetch", "m1-capability", "m1-manifest", "inventory-ack", "inventory-bad-ack", "inventory-truncated", "inventory-nonzero", "ssh-features", "ssh-scalar-only")
  pure val frameModes = List("ssh-list-heads-large", "ssh-list-heads-server-overlimit", "ssh-list-heads-wire-overlimit", "scalar-reply-overlimit",
    "batch-reply-overlimit", "scalar-request-overlimit", "batch-request-overlimit", "heads-request-overlimit")
  pure def frameVerdict(a: FrameAttempt): str = {
    val expected = if (a.mode == "ssh-list-heads-large") "ok"
      else if (a.mode == "ssh-list-heads-server-overlimit") "invalid_bounds"
      else if (Set("scalar-request-overlimit", "batch-request-overlimit", "heads-request-overlimit").contains(a.mode)) "protocol_error"
      else "transport_error"
    if (a.status != expected) "frame-status"
    else if (not(a.reaped)) "frame-process-not-reaped"
    else if (not(a.unchanged)) "frame-native-mutation"
    else if (a.mode == "ssh-list-heads-large" and
      (a.fixtureBytes <= 1048576 or a.fixtureBytes > 10485760 or a.replyBytes != a.fixtureBytes
        or a.headCount != 8000 or not(a.headsExact) or not(a.headsSorted))) "large-heads"
    else if (a.mode == "ssh-list-heads-large" and (a.batchCount != 256 or not(a.batchAllAbsent))) "large-batch"
    else if (a.mode == "ssh-list-heads-server-overlimit" and a.fixtureBytes <= 10485760) "overflow-not-exercised"
    else if (a.mode != "ssh-list-heads-large" and (a.replyBytes != 0 or a.headCount != 0)) "partial-heads"
    else if (Set("ssh-list-heads-large", "ssh-list-heads-server-overlimit", "scalar-request-overlimit", "batch-request-overlimit", "heads-request-overlimit").contains(a.mode)
      and not(a.clean)) "frame-unclean-exit"
    else "pass"
  }
  pure def verdict(a: Attempt): str = {
    val expected = if (Set("inventory-ack", "second-parent", "ssh-features").contains(a.mode)) "ok"
      else if (a.mode == "divergent") "invalid_state"
      else if (a.mode == "cache-filesystem-fetch") "invalid_argument"
      else if (Set("m1-capability", "ssh-scalar-only").contains(a.mode)) "unsupported_profile"
      else if (Set("inventory-bad-ack", "inventory-truncated", "inventory-nonzero").contains(a.mode)) "transport_error"
      else if (a.mode == "thin-native") "invalid_payload" else "integrity_error"
    if (a.status != expected) "status"
    else if (a.batch != (if (a.mode == "ssh-features") List(true, false) else List())) "batch-order"
    else if (a.heads != (if (a.mode == "ssh-features") List("review:33333333333333333333333333333333") else List())) "heads"
    else if (a.published != (a.mode == "second-parent")) "inventory-authorized-publication"
    else if (a.unchanged != (a.mode != "second-parent")) "native-mutation-on-rejection"
    else "pass"
  }
  pure def historyVerdicts(o: Observation): List[str] =
    if (o.attempts.length() != modes.length() or o.frames.length() != frameModes.length()) List("missing-history")
    else range(0, modes.length()).foldl(List(), (out, i) =>
      out.append(if (o.attempts[i].mode != modes[i]) "wrong-request" else verdict(o.attempts[i])))
      .concat(range(0, frameModes.length()).foldl(List(), (out, i) =>
        out.append(if (o.frames[i].mode != frameModes[i]) "wrong-frame-request" else frameVerdict(o.frames[i]))))
  pure def verdictAccepted(v: str): bool = v == "pass"
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool =
    e.length() == 1 and v.length() == 1 and e[0].attempts.length() == modes.length()
      and e[0].frames.length() == frameModes.length()
  pure val largeControl: FrameAttempt = { mode: "ssh-list-heads-large", status: "ok", fixtureBytes: 1328008,
    replyBytes: 1328008, headCount: 8000, headsExact: true, headsSorted: true, batchCount: 256,
    batchAllAbsent: true, clean: true, reaped: true, unchanged: true }
  pure val rejectedControl: FrameAttempt = { ...largeControl, mode: "ssh-list-heads-wire-overlimit", status: "transport_error",
    fixtureBytes: 0, replyBytes: 0, headCount: 0, headsExact: false, headsSorted: false,
    batchCount: 0, batchAllAbsent: false, clean: false }
  pure val controlsPass = frameVerdict(largeControl) == "pass"
    and frameVerdict({ ...largeControl, headsExact: false }) != "pass"
    and frameVerdict({ ...largeControl, headsSorted: false }) != "pass"
    and frameVerdict({ ...largeControl, headCount: 7999 }) != "pass"
    and frameVerdict({ ...largeControl, fixtureBytes: 1048576, replyBytes: 1048576 }) != "pass"
    and frameVerdict({ ...largeControl, fixtureBytes: 10485761, replyBytes: 10485761 }) != "pass"
    and frameVerdict({ ...largeControl, clean: false }) != "pass"
    and frameVerdict(rejectedControl) == "pass"
    and frameVerdict({ ...rejectedControl, reaped: false }) != "pass"
    and frameVerdict({ ...rejectedControl, mode: "heads-request-overlimit", status: "protocol_error", clean: true }) == "pass"
    and frameVerdict({ ...rejectedControl, mode: "heads-request-overlimit", status: "ok", clean: true }) != "pass"
    and frameVerdict({ ...rejectedControl, headCount: 1 }) != "pass"
    and frameVerdict({ ...rejectedControl, mode: "ssh-list-heads-server-overlimit", status: "invalid_bounds", fixtureBytes: 10624008, clean: true }) == "pass"
    and frameVerdict({ ...rejectedControl, mode: "ssh-list-heads-server-overlimit", status: "invalid_bounds", fixtureBytes: 10485760, clean: true }) != "pass"
    and verdict({ mode: "inventory-bad-ack", status: "transport_error", published: false, unchanged: true, batch: List(), heads: List() }) == "pass"
    and verdict({ mode: "inventory-bad-ack", status: "protocol_error", published: false, unchanged: true, batch: List(), heads: List() }) != "pass"
    and verdict({ mode: "lying-inventory", status: "ok", published: true, unchanged: true, batch: List(), heads: List() }) != "pass"
    and verdict({ mode: "corrupt-after-probe", status: "integrity_error", published: false, unchanged: false, batch: List(), heads: List() }) != "pass"
}
