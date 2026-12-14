module frames_histories {
  pure def call(op: str, arg: str): {op: str, args: List[str]} = {op: op, args: List(arg)}
  pure def rejected(file: str): List[{op: str, args: List[str]}] = List(
    call("begin", "write"), call("import", file), call("import", "full"), call("commit", "-"),
    call("begin", "read"), call("stats", "-"), call("abort", "-"))
  pure val requests = List(
    call("open", "-"), call("null_import", "null"),
    call("begin", "read"), call("import", "missing"), call("stats", "-"), call("abort", "-"),
    call("begin", "write"), call("import", "empty"), call("stats", "-"), call("commit", "-"))
    .concat(rejected("forward"))
    .concat(List(call("begin", "write"), call("import", "full"), call("define", "-"), call("track", "-"),
      call("import", "trailing"), call("commit", "-"), call("begin", "read"), call("stats", "-"), call("abort", "-"),
      call("begin", "write"), call("import", "full"), call("abort", "-"),
      call("begin", "read"), call("stats", "-"), call("abort", "-")))
    .concat(List(call("begin", "write"), call("import", "tree"), call("commit", "-"),
      call("begin", "write"), call("import", "delta"), call("define", "-"), call("track", "-"),
      call("commit", "-"), call("begin", "read"), call("stats", "-"), call("abort", "-"),
      call("begin", "write"), call("import", "repeat"), call("commit", "-")))
    .concat(rejected("null")).concat(rejected("empty-path")).concat(rejected("missing"))
    .concat(rejected("trailing")).concat(rejected("wrong-id")).concat(rejected("bad-magic"))
    .concat(rejected("bad-version")).concat(rejected("reserved")).concat(rejected("bad-length"))
    .concat(List(call("begin", "write"), call("import", "full"), call("abort", "-"),
      call("begin", "read"), call("stats", "-"), call("abort", "-"), call("close", "-")))
  var histories: List[List[{op: str, args: List[str]}]]
  action init = histories' = List(requests)
  action step = histories' = histories
}
