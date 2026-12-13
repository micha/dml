// Application-level executable-adapter conformance, not core API replay.
module remote_adapter_histories {
  type Request = { op: str, args: List[str] }
  pure def adapterCase(backend: str, mode: str): Request = { op: "adapter_case", args: List(backend, mode) }
  pure val common = List("workflow", "scalar-only", "badcap", "noise", "oversized", "duplicate", "timeout", "crash-before",
    "crash-before-publish", "crash-after-publish", "bad-publish-reply", "close-noise", "close-nonzero",
    "close-error", "publish-transport-error", "publish-protocol-error", "publish-rejected-close-nonzero", "write-rejected",
    "short-batch", "fetch-lying-get", "fetch-truncate", "batch-order", "batch-bound", "missing-executable", "invalid-backend", "invalid-options", "timer-failure")
  var histories: List[List[Request]]
  action init = histories' = List(
    common.append("list-heads").append("list-heads-large").append("list-heads-invalid-bounds").append("list-heads-over-limit").append("list-heads-unsupported").foldl(List(), (out, mode) => out.append(adapterCase("testrepo", mode))),
    common.append("lying-head").append("cas-conflict").append("conflict-close-nonzero").foldl(List(), (out, mode) => out.append(adapterCase("testcas", mode))))
  action step = histories' = histories
}
