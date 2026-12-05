module named_remotes_histories {
  import ref_histories as h from "./ref_histories"
  type Request = { op: str, args: List[str] }
  pure def create(txn: str, name: str, target: str): Request =
    h::request("txn_remote_create", List(txn, name, "ssh", target))
  pure def readRemote(txn: str, name: str): Request = h::request("txn_remote_get", List(txn, name))
  pure def list(txn: str): Request = h::request("txn_remote_list", List(txn))
  pure def remove(txn: str, name: str, target: str): Request =
    h::request("txn_remote_delete_expected", List(txn, name, "ssh", target))
  pure val one = "one"
  pure val two = "two"
  pure val basic = List(
    h::begin("read", "empty"), list("empty"), readRemote("empty", "origin"),
    create("empty", "origin", one), h::abort("empty"),
    h::begin("write", "write"), create("write", "origin2", two), create("write", "origin", one),
    list("write"), readRemote("write", "origin"), readRemote("write", "origin2"), h::abort("write"),
    h::begin("write", "write"), list("write"), readRemote("write", "bad/name"),
    create("write", "origin2", two), create("write", "origin", one), h::commit("write"),
    h::close, h::open("existing"), h::begin("read", "read"), list("read"), readRemote("read", "origin"), h::abort("read"),
    h::begin("write", "duplicate"), remove("duplicate", "origin2", two), create("duplicate", "origin", one), h::commit("duplicate"),
    h::begin("read", "restored"), list("restored"), h::abort("restored"),
    h::begin("write", "mismatch"), remove("mismatch", "origin", two), h::commit("mismatch"),
    h::begin("write", "missing"), remove("missing", "missing", one), h::commit("missing"),
    h::begin("write", "invalid"), create("invalid", "bad/name", one), h::commit("invalid"),
    h::begin("write", "invalid"), h::request("txn_remote_create", List("invalid", "missing", "bad/backend", one)), h::commit("invalid"),
    h::begin("write", "invalid"), h::request("txn_remote_create", List("invalid", "missing", "ssh", "")), h::commit("invalid"),
    h::begin("write", "replace"), remove("replace", "origin", one), create("replace", "origin", two),
    readRemote("replace", "origin"), list("replace"), h::commit("replace"),
    h::begin("write", "gc"), h::request("txn_collect_garbage", List("gc")), list("gc"), h::commit("gc"),
    h::begin("read", "final"), list("final"), readRemote("final", "origin"), h::abort("final")
  )
  pure val tracking = List(
    // Explicit-label receive remains supported without a definition: create must not adopt it.
    h::receive("origin2", "a"), h::begin("write", "orphan"), create("orphan", "origin2", two), h::commit("orphan"),
    h::begin("write", "write"), create("write", "origin", one), h::commit("write"),
    h::receive("origin", "a"), h::receive("origin", "z"),
    h::begin("write", "active"), remove("active", "origin", one), h::commit("active"),
    h::begin("write", "stale"), h::prune("stale", "origin", "a", "B"), h::prune("stale", "origin", "z", "A"),
    remove("stale", "origin", one), h::commit("stale"),
    h::begin("read", "restored"), list("restored"), h::tracking("restored", "none"), h::abort("restored"),
    // Partial pruning must roll back when the strict namespace guard rejects deletion.
    h::begin("write", "partial"), h::prune("partial", "origin", "a", "B"), remove("partial", "origin", one), h::commit("partial"),
    h::begin("write", "rollback"), h::prune("rollback", "origin", "a", "B"), h::prune("rollback", "origin", "z", "B"),
    remove("rollback", "origin", one), create("rollback", "origin", two), readRemote("rollback", "origin"), h::abort("rollback"),
    h::begin("read", "restored"), readRemote("restored", "origin"), h::tracking("restored", "origin"), h::abort("restored"),
    h::begin("write", "retarget"), h::prune("retarget", "origin", "a", "B"), h::prune("retarget", "origin", "z", "B"),
    remove("retarget", "origin", one), create("retarget", "origin", two), h::commit("retarget"),
    h::begin("read", "check"), list("check"), h::tracking("check", "origin"), h::tracking("check", "origin2"), h::abort("check"),
    h::begin("write", "remove"), remove("remove", "origin", two), h::commit("remove"),
    h::begin("read", "gone"), list("gone"), readRemote("gone", "origin"), h::abort("gone")
  )
  pure def damagedBegin(mode: str, txn: str): Request = h::request("txn_begin", List("remote-damage", mode, txn))
  pure val damaged = List(
    h::request("repo_open", List("remote-damage", "existing")),
    damagedBegin("write", "inspect"), list("inspect"), readRemote("inspect", "corrupt"),
    create("inspect", "origin", one), h::commit("inspect"),
    damagedBegin("write", "corrupt"), create("corrupt", "corrupt", one), h::commit("corrupt"),
    damagedBegin("write", "corrupt"), remove("corrupt", "corrupt", one), h::commit("corrupt"),
    damagedBegin("write", "orphan"), create("orphan", "orphan", one), h::commit("orphan"),
    damagedBegin("read", "damage"), h::request("txn_check_integrity", List("damage")), h::abort("damage"),
    damagedBegin("write", "gc"), h::request("txn_collect_garbage", List("gc")), h::commit("gc"),
    damagedBegin("write", "prune"), h::prune("prune", "orphan", "dangling", h::missingId),
    create("prune", "orphan", one), h::commit("prune"),
    damagedBegin("read", "read"), readRemote("read", "orphan"), list("read"), h::abort("read"),
    h::request("repo_close", List("remote-damage"))
  )
  pure val fullBasic = h::withFixture(basic)
  pure val fullTracking = h::withFixture(tracking)
  var histories: List[List[Request]]
  action init = histories' = List(fullBasic, fullTracking, damaged)
  action step = histories' = histories
}
