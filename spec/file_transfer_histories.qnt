module file_transfer_histories {
  import transfer_histories as h from "./transfer_histories"
  type Request = { op: str, args: List[str] }
  pure def call(op: str, args: List[str]): Request = h::call(op, args)
  pure val files = List(
    call("repo_export_ref_file", List("source", "pinned", "wire", "scratch-a", "selected")),
    call("repo_export_commit_file", List("source", "oldHead", "old-wire", "scratch-b", "old-selected")),
    call("repo_import_file_expected", List("dest", "old-wire", "scratch-c", "incoming", "none", "old-import")),
    call("repo_import_file_expected", List("dest", "wire", "scratch-d", "incoming", "oldHead", "new-import")),
    call("repo_import_file_expected", List("dest", "wire", "scratch-e", "incoming", "oldHead", "stale")),
    call("repo_import_file_expected", List("dest", "wire", "scratch-f", "incoming", "root", "same")),
    call("repo_import_file_expected", List("dest", "old-wire", "scratch-g", "incoming", "root", "rewind")),
    call("repo_import_file_tracking", List("dest", "wire", "scratch-h", "origin", "main", "none", "tracked")),
    call("repo_import_file_tracking", List("dest", "old-wire", "scratch-i", "origin", "main", "root", "tracked-old")),
    call("repo_import_file_tracking", List("dest", "wire", "scratch-j", "origin", "main", "root", "tracked-stale"))
  )
  var histories: List[List[Request]]
  action init = histories' = List(h::seedBoth.concat(files).concat(h::integrity("dest")).concat(h::finish))
  action step = histories' = histories
}
