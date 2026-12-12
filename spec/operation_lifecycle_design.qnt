// M19 finite lifecycle design. One fixed immutable intent/binding and stable
// filesystem identity are assumed. Actions abstract successful API calls;
// native fault tests separately check every durable multi-file crash prefix.
module operation_lifecycle_design {
  var bound: bool
  var attempted: bool
  var ack: bool
  var complete: bool
  var summary: str
  action init = all {
    bound' = false, attempted' = false, ack' = false,
    complete' = false, summary' = "paused"
  }
  action bind = all { bound' = true, attempted' = attempted,
    ack' = ack, complete' = complete, summary' = summary }
  action attempt = all { not(complete), attempted' = true,
    bound' = bound, ack' = ack, complete' = complete,
    summary' = if (summary == "unknown") "unknown" else "paused" }
  action acknowledge = all { bound, attempted, not(complete), ack' = true,
    bound' = bound, attempted' = attempted, complete' = complete, summary' = "paused" }
  action finish = all { bound, attempted, ack, complete' = true,
    bound' = bound, attempted' = attempted, ack' = ack, summary' = "completed" }
  action classify = {
    nondet classification = Set("paused", "pre_failed", "unknown").oneOf()
    all { not(complete), classification != "pre_failed" or not(ack) and summary != "unknown",
      summary' = if (classification == "paused" and summary == "unknown" and not(ack)) "unknown" else classification,
      bound' = bound, attempted' = attempted,
      ack' = ack, complete' = complete }
  }
  action step = any { bind, attempt, acknowledge, finish, classify }
  val evidence = (not(ack) or bound and attempted)
    and (not(complete) or bound and attempted and ack)
  val summarySound = (summary != "completed" or complete)
    and (not(complete) or summary == "completed")
    and (summary != "pre_failed" or not(ack))
}
