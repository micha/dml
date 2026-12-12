// Independent DMLL v1 vectors. Each replay step observes one C API operation.
module snapshot_export_rules {
  type Attempt = { label: str, status: str, cause: str, value: List[str],
    output: bool, preserved: bool, scratch: bool }
  type Observation = { attempts: List[Attempt] }
  pure def stream(roots: str, count: str, bytes: str, digest: str, frames: str): List[str] =
    List(roots, count, bytes, digest, digest, "DMLL:1:0:True", frames)
  pure val empty = stream("", "0", "24", "f6863d35ff5e68a9011bfc51b0b577512b0fc9d5e47c1b5a03be60f7ce598eec", "")
  pure val scalar = stream("base", "2", "152", "d0fd8683c97af6b4f3ea62b868f1649069184e2a5406c62891d1c787ce3844d3", "5:tree:0,6:base:0")
  pure val child = stream("child", "3", "232", "b3febef981563464e91b68fc03710af6898668079f3c100d61cf4a08d9b9aa53", "5:tree:0,6:base:0,6:child:0")
  pure val unionStream = stream("child,base", "3", "248", "557251b14f0436fbdec4f8bf06ddb061fa8b331ea49af088053bf8daefd25681", "5:tree:0,6:base:0,6:child:0")
  pure val failures = Set("guard-mismatch", "missing", "wrong-kind", "existing", "unreachable")
  pure val values = Map("empty" -> empty, "scalar" -> scalar, "child" -> child, "union" -> unionStream,
    "head" -> child, "tag" -> scalar, "guard-match" -> child, "live-ancestor" -> scalar, "roundtrip" -> List("base"))
  pure def status(label: str): str =
    if (label == "guard-mismatch") "conflict"
    else if (label == "existing") "resource_error"
    else if (failures.contains(label)) "not_found" else "ok"
  pure def cause(label: str): str =
    if (label == "guard-mismatch") "invalid_state"
    else if (label == "existing") "storage_error"
    else if (failures.contains(label)) "not_found" else ""
  pure def accepted(a: Attempt): bool = a.status == status(a.label) and a.cause == cause(a.label) and
    a.value == (if (values.keys().contains(a.label)) values.get(a.label) else List()) and
    a.output == (not(failures.contains(a.label)) or a.label == "existing") and a.preserved and not(a.scratch)
  pure def historyVerdicts(o: Observation): List[str] = o.attempts.foldl(List(), (out, a) =>
    out.append(if (accepted(a)) "pass" else "snapshot_export_contract"))
  pure def verdictAccepted(v: str): bool = v == "pass"
  pure val labels = List("empty", "scalar", "child", "union", "head", "tag", "guard-match", "guard-mismatch",
    "missing", "wrong-kind", "live-ancestor", "existing", "unreachable", "roundtrip")
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool =
    e.length() == 1 and v.length() == 1 and e[0].attempts.foldl(List(), (out,a) => out.append(a.label)) == labels
  pure val controlsPass = accepted({label:"union", status:"ok", cause:"", value:unionStream, output:true, preserved:true, scratch:false}) and
    not(accepted({label:"union", status:"ok", cause:"", value:child, output:true, preserved:true, scratch:false})) and
    not(accepted({label:"unreachable", status:"ok", cause:"", value:scalar, output:true, preserved:true, scratch:false})) and
    not(accepted({label:"guard-mismatch", status:"not_found", cause:"not_found", value:List(), output:false, preserved:true, scratch:false}))
}
