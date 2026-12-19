module python_binding_histories {
  import python_binding_fixture.* from "./python_binding_fixture"

  pure val typeError = pythonError("TypeError", "")
  pure val idLength = pythonError("ValueError", "object ID must contain 16 bytes")
  pure val duplicateKey = nativeError("invalid_payload", "record_type=datum;detail=map_keys_not_strictly_sorted")
  pure val low = "00000000000000000000000000000000"
  pure val high = "ffffffffffffffffffffffffffffffff"
  pure val lowBytes = "bytes:00000000000000000000000000000000"
  pure val highBytes = "bytes:ffffffffffffffffffffffffffffffff"
  pure val mutableId = "bytearray:00000000000000000000000000000000"
  pure val longId = "bytes:0000000000000000000000000000000021"
  pure def pair(first: str, second: str): List[str] = List("tuple:2", first, second)
  pure def twoRows(container: str, first: List[str], second: List[str]): List[str] =
    List(container).concat(first).concat(second)
  pure def typedEncode(kind: str, operands: List[str], alias: str, expected: Expected): Check =
    check("datum_encode", List(kind, "py").concat(operands).append(alias), expected)
  pure def mapEncode(operands: List[str], alias: str, expected: Expected): Check = typedEncode("map", operands, alias, expected)
  pure def listEncode(operands: List[str], alias: str, expected: Expected): Check = typedEncode("list", operands, alias, expected)

  pure val repository = List(
    check("repo_open", List("source", "existing"), nativeError("not_found", "repository path does not exist")),
    check("repo_open", List("source", "py:int:1"), pythonError("TypeError", "create must be a bool")),
    check("repo_open", List("source~nul", "create"), pythonError("ValueError", "embedded null byte")),
    check("repo_open", List("source", "create", "-1"), pythonError("OverflowError", "")),
    check("repo_open", List("source", "create", "py:float:1.5"), typeError),
    check("repo_open", List("source", "create", "1024"),
      nativeError("invalid_argument", "repository map size must be at least 1 MiB")),
    check("repo_open", List("source", "create", "1048576"), { ...handle, writes: true, creates: "source" }),
    close("source"))

  pure val workingWriter = writer("source").concat(putDatum("string", List("kept"), "kept")).concat(List(
    check("txn_put_datum", List("txn", "py:mutable_packed:kept", "invalid"), typeError),
    check("txn_ref_create", List("py:repo:source", "main", "kept"), typeError),
    check("txn_ref_create", List("txn", "main", "py:short_id:kept"), idLength),
    commit, begin("source", "read"), readDatum("kept"), decode("read", 6, "6b657074"),
    check("txn_ref_get", List("txn", "main", "unexpected"), nativeError("not_found", "")), abort, close("source")))

  pure val ascending = pair(lowBytes, highBytes)
  pure val descending = pair(highBytes, lowBytes)
  pure val canonicalMap = List(
    mapEncode(List("tuple:0"), "empty", bytesResult), decode("empty", 10, "00000000"),
    { ...mapEncode(twoRows("list:2", descending, ascending), "reverse", bytesResult), save: "reverse" },
    // LE count 2 followed by (low, high) and (high, low).
    decode("reverse", 10, "0200000000000000000000000000000000000000ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff00000000000000000000000000000000"),
    mapEncode(twoRows("tuple:2", ascending, descending), "sorted", { ...bytesResult, value: SavedPacked("reverse") }),
    mapEncode(twoRows("list:2", ascending, pair(lowBytes, lowBytes)), "duplicate", duplicateKey))

  pure val badMapShapes = List(List("iter:0"), List("dict:1", lowBytes, lowBytes),
    List("tuple:1", "list:2", lowBytes, lowBytes), List("tuple:1", "tuple:1", lowBytes),
    List("tuple:1", "tuple:3", lowBytes, lowBytes, lowBytes), List("tuple:1").concat(pair(mutableId, lowBytes)))
    .mapList(operands => mapEncode(operands, "bad", typeError)).concat(List(
    mapEncode(List("tuple:1").concat(pair("bytes:000000000000000000000000000000", lowBytes)), "bad", idLength),
    mapEncode(twoRows("tuple:2", pair(lowBytes, lowBytes), pair(lowBytes, longId)), "bad", idLength)))

  pure val canonicalUri = "dml://source/builtin/map/get/v1"
  pure val canonicalUriBytes = "646d6c3a2f2f736f757263652f6275696c74696e2f6d61702f6765742f7631"
  pure val nullUri = List(
    check("datum_encode", List("null", "none", "null"), bytesResult), decode("null", 1, ""),
    check("datum_encode", List("null", "py:bytes:", "bad"), pythonError("TypeError", "NULL datum value must be None")),
    typedEncode("uri", List("str:646d6c3a2f2f736f757263652f6275696c74696e2f6d61702f6765742f7631"), "bad", typeError),
    check("datum_encode", List("uri", canonicalUri, "uri"), bytesResult), decode("uri", 7, canonicalUriBytes))
    .concat(List("bytes:72656c6174697665", "bytes:646d6c3a00", "bytes:646d6c3a78ff", "bytes:646d6c3a257a7a",
      "bytes:444d4c3a2f2f534f555243452f6275696c74696e2f6d61702f6765742f25373631")
      .mapList(payload => typedEncode("uri", List(payload), "bad", nativeError("invalid_payload", ""))))

  pure val listAndMapMembers = List("list:3", "tuple:3").foldl(List(), (out, container) => out.concat(List(
    listEncode(List(container, highBytes, lowBytes, highBytes), "list", bytesResult),
    members("list", List("tuple:3", "bytes", "bytes", "bytes"), 3, List(Exact(high), Exact(low), Exact(high))))))
    .concat(List(
      listEncode(List("tuple:0"), "emptyList", bytesResult), members("emptyList", List("tuple:0"), 0, List()),
      mapEncode(List("tuple:0"), "emptyMap", bytesResult), members("emptyMap", List("tuple:0"), 0, List()),
      mapEncode(twoRows("tuple:2", descending, ascending), "map", bytesResult),
      members("map", List("tuple:2", "tuple:2", "bytes", "bytes", "tuple:2", "bytes", "bytes"), 2,
        List(Exact(low), Exact(high), Exact(high), Exact(low))),
      check("datum_members", List("py:short_packed:map"), nativeError("invalid_header", "record_type=unknown;detail=total_len")),
      check("datum_members", List("py:mutable_packed:map"), typeError),
      check("datum_encode", List("null", "none", "null"), bytesResult),
      check("datum_members", List("null"), pythonError("ValueError", "datum members require a LIST, SET, MULTISET, MAP or ERROR"))))

  pure val badListShapes = List(List("iter:0"), List("set:1", lowBytes), List(lowBytes), List("tuple:1", mutableId))
    .mapList(operands => listEncode(operands, "bad", typeError)).append(
      listEncode(List("tuple:2", lowBytes, longId), "bad", idLength))

  pure val poisonedMap = writer("source").concat(putDatum("string", List("key"), "key"))
    .concat(putObject("node", List("key"), "node")).concat(List(
      check("datum_encode", List("map", "key", "node", "badmap"), bytesResult),
      check("txn_put_datum", List("txn", "badmap", "unexpected"),
        nativeError("invalid_kind", "record_type=datum;detail=composite_ref_not_datum")),
      check("txn_commit", List("txn"), nativeError("invalid_state", "")), begin("source", "read"),
      check("txn_get_datum", List("txn", "key", "absent-key"), nativeError("not_found", "")),
      check("txn_get_object", List("txn", "node", "node", "absent-node"), nativeError("not_found", "")),
      abort, close("source")))

  // Golden empty-tree/first-commit DMLL, independent of native export/codec.
  pure val simpleStream = "444d4c4c0100000001000000000000000200000000000000d371ef52cac51307726f79c02f367a5605000000180000003d59a6a9e972e506439764c073478164444d4c3101000500180000000000000000000000000000000600000028000000d371ef52cac51307726f79c02f367a56444d4c31010006002800000000000000000000003d59a6a9e972e506439764c07347816400000000"
  pure val futureUri = "dml://source/future/v99"
  pure val futureUriBytes = "646d6c3a2f2f736f757263652f6675747572652f763939"
  pure val nestedTransfer = writer("source").concat(putDatum("string", List("py:bytes:636166c3a9"), "key")).concat(List(
    check("datum_encode", List("string", "py:bytes:63616665cc81", "equivalent"), { ...bytesResult, value: SavedPacked("key") }),
    check("txn_put_datum", List("txn", "equivalent", "equivalent"), { ...bytesResult, value: Saved("key") })))
    .concat(putDatum("i64", List("42"), "value")).concat(List(
      check("datum_encode", List("map", "key", "value", "equivalent", "value", "duplicate"), duplicateKey)))
    .concat(putDatum("uri", List(futureUri), "uri")).concat(putDatum("null", List("none"), "null"))
    .concat(putDatum("list", List("value", "null", "uri"), "listing"))
    .concat(putDatum("map", List("key", "listing"), "inner")).concat(putDatum("map", List("key", "inner"), "outer"))
    .concat(putObject("node", List("literal", "outer"), "literal"))
    .concat(putObject("dag", List("literal", "arguments", "literal"), "dag"))
    .concat(putObject("tree", List("snapshot", "dag"), "tree")).concat(putObject("commit", List("tree"), "root"))
    .concat(List(check("txn_ref_create", List("txn", "main", "root"), ok), commit, begin("source", "read"),
      check("txn_export_record_file", List("txn", "datum", "outer", "outer-frame"), { ...ok, creates: "outer-frame" }),
      check("txn_ref_get", List("txn", "main", "staged"), { ...bytesResult, value: Saved("root") }),
      check("txn_lookup_node", List("txn", "dag", "arguments", "found"), { ...bytesResult, value: Saved("literal") }),
      readDatum("outer"), members("read", List("tuple:1", "tuple:2", "bytes", "bytes"), 1, List(Saved("key"), Saved("inner"))),
      readDatum("inner"), members("read", List("tuple:1", "tuple:2", "bytes", "bytes"), 1, List(Saved("key"), Saved("listing"))),
      readDatum("listing"),
      members("read", List("tuple:3", "bytes", "bytes", "bytes"), 3, List(Saved("value"), Saved("null"), Saved("uri"))),
      readDatum("uri"), decode("read", 7, futureUriBytes), readDatum("null"), decode("read", 1, ""),
      readDatum("key"), decode("read", 6, "636166c3a9"), readDatum("value"), decode("read", 3, "2a00000000000000"),
      abort, close("source")))

  pure val bundleBoundary = writer("source").concat(putObject("tree", List(), "tree"))
    .concat(putObject("commit", List("tree"), "root")).concat(List(commit,
      check("repo_import_file_staged", List("source", "py:bytearray:", "scratch", "incoming", "invalid"), typeError),
      begin("source", "read"),
      check("txn_export_record_file", List("txn", "commit", "py:text_id:root", "invalid"), idLength),
      check("txn_export_record_file", List("txn", "commit", "root", "commit-frame"), { ...ok, creates: "commit-frame" }),
      check("repo_import_file_staged", List("source", simpleStream, "scratch", "incoming", "invalid"),
        nativeError("invalid_state", "transfer requires no active transactions")),
      check("txn_collect_garbage", List("txn"), nativeError("invalid_state", "transaction is not writable")), abort,
      check("repo_import_file_staged", List("source", "file:00", "scratch", "incoming", "invalid"), nativeError("invalid_bounds", "truncated transfer file")),
      check("repo_import_file_staged", List("source", simpleStream, "scratch", "incoming", "imported"),
        { ...bytesResult, value: Saved("root"), writes: true }),
      check("repo_import_file_staged", List("source", simpleStream, "scratch", "incoming", "invalid"), nativeError("invalid_state", "ref already exists")),
      begin("source", "write"), check("txn_ref_delete_expected", List("txn", "incoming", "imported"), ok),
      check("txn_collect_garbage", List("txn"), { ...ok, count: 2, shape: List("int") }), abort,
      begin("source", "read"), check("txn_ref_get", List("txn", "incoming", "restored-ref"),
        { ...bytesResult, value: Saved("root") }), abort, close("source")))

  pure val applyBoundary = writer("source").concat(putObject("tree", List(), "tree"))
    .concat(putObject("commit", List("tree"), "root")).concat(List(commit,
      check("repo_apply_tracking", List("source", "origin", "main", "py:none", "main", "none"), typeError),
      check("repo_apply_tracking", List("source", "origin", "main", "py:short_id:root", "main", "none"), idLength),
      check("repo_apply_tracking", List("source", "origin", "main", "root", "main", "py:text_id:root"), idLength),
      check("repo_import_file_tracking", List("source", simpleStream, "scratch", "origin", "main", "none", "fetched"),
        { ...bytesResult, value: Saved("root"), writes: true }),
      begin("source", "read"),
      check("repo_apply_tracking", List("source", "origin", "main", "root", "main", "none"),
        nativeError("invalid_state", "transfer requires no active transactions")), abort,
      check("repo_apply_tracking", List("source", "origin", "main", "root", "main", "none"), { ...ok, writes: true }),
      check("repo_apply_tracking", List("source", "origin", "main", "root", "main", "root"), ok), close("source")))

  pure def release(kind: str, alias: str): Check = check("release", List(kind, alias), ok)

  pure val consumption = List(
    check("repo_open", List("source", "create"), { ...handle, writes: true, creates: "source" }), begin("source", "read"),
    check("txn_begin", List("source", "write", "second"),
      pythonError("RuntimeError", "end the active transaction before beginning another")),
    check("repo_close", List("source"), nativeError("invalid_state", "repository has active transactions")),
    check("txn_commit", List("py:keep:txn"), nativeError("invalid_state", "transaction cannot be committed")),
    check("txn_commit", List("py:keep:txn"), nativeError("invalid_argument", "transaction is null")),
    check("txn_begin", List("source", "write", "writer"), handle), check("txn_abort", List("writer"), ok),
    check("txn_abort", List("py:keep:txn"), ok), release("txn", "txn"),
    check("repo_close", List("py:keep:source"), ok),
    check("txn_begin", List("source", "read", "txn"), nativeError("invalid_argument", "invalid transaction arguments")),
    check("repo_close", List("py:keep:source"), nativeError("invalid_argument", "repository is null")),
    release("repo", "source"))

  pure val viewDag = "000102030405060708090a0b0c0d0e0f"
  pure val encodeTree = check("object_encode", List("tree", "snapshot", viewDag, "tree"), bytesResult)
  pure def decodeTree(packed: str): Check = check("object_decode", List(packed, "view"),
    { ...ok, shape: List("tuple:3", "PyCapsule", "bytes", "int"), value: Exact(low), count: 1 })
  pure val readTreeEntry = check("object_view_entry", List("view", "0", "entry"),
    { ...ok, shape: List("tuple:2", "bytes", "bytes"), value: Exact(viewDag), items: List(Exact("736e617073686f74")) })
  pure val viewOwnership = List(
    encodeTree, decodeTree("tree"), release("packed", "tree"),
    // A distinct encoding of the same size makes stale freed bytes less likely to pass.
    check("object_encode", List("tree", "not-snap", high, "other"), bytesResult), readTreeEntry,
    check("object_view_entry", List("view", "-1", "entry"), pythonError("ValueError", "tree index must be nonnegative")),
    check("object_view_entry", List("view", "1", "entry"), nativeError("invalid_argument", "invalid tree entry access")),
    check("object_view_parent", List("view", "0", "parent"), nativeError("invalid_argument", "invalid commit parent access")),
    check("object_view_entry", List("py:bytes:6e6f7420612076696577", "0", "entry"),
      pythonError("TypeError", "expected a daggerml.core.object_view handle")),
    release("view", "view"))

  pure val viewSubclass = List(
    encodeTree, check("track_packed", List("tree", "tracked"), ok), release("packed", "tree"),
    decodeTree("tracked"), check("link_view", List("tracked", "view"), ok),
    check("release", List("packed", "tracked"), { ...ok, finalized: List("tracked") }),
    readTreeEntry, release("view", "view"))

  pure val staged35 = putDatum("i64", List("35"), "datum")
  pure val repositoryOwnership = writer("source").append(release("repo", "source"))
    .concat(staged35).concat(List(
      check("txn_commit", List("py:keep:txn"), { ...ok, writes: true }),
      check("repo_open", List("source", "existing"), handle), check("txn_begin", List("source", "read", "reader"), handle),
      check("txn_get_datum", List("reader", "datum", "read"), { ...bytesResult, value: SavedPacked("datum") }),
      decode("read", 3, "2300000000000000"), check("txn_abort", List("reader"), ok), close("source"), release("txn", "txn")))

  pure val afterDrop = List(begin("source", "read"),
    check("txn_get_datum", List("txn", "datum", "absent"), nativeError("not_found", "immutable object was not found")), abort)
  pure val ownerDrop = writer("source").concat(staged35).concat(List(readDatum("datum"), release("txn", "txn")))
    .concat(afterDrop).append(close("source"))

  pure val workerRejected = { ...pythonError("RuntimeError", "DML handle must be used on its creating thread"), onOwner: false }
  pure val workerDrop = writer("source").concat(putObject("tree", List(), "tree"))
    .concat(putObject("commit", List("tree"), "root")).concat(List(commit, begin("source", "write")))
    .concat(staged35).concat(List(
      check("repo_close", List("py:worker:source"), workerRejected),
      check("txn_abort", List("py:worker:txn"), workerRejected),
      check("txn_commit", List("py:worker:txn"), workerRejected),
      readDatum("datum"), check("release", List("txn", "py:worker:txn"), { ...ok, onOwner: false }),
      // Transfer does not reap: the abandoned writer remains live until owner begin.
      check("repo_import_file", List("source", simpleStream, "scratch", "blocked"),
        nativeError("invalid_state", "transfer requires no active transactions"))))
    .concat(afterDrop).concat(List(check("repo_import_file", List("source", simpleStream, "scratch", "restored"), bytesResult), close("source")))

  pure val remainingKinds = List(
    typedEncode("bool", List("bool:false"), "false", bytesResult), decode("false", 2, "00"),
    typedEncode("bool", List("bool:true"), "true", bytesResult), decode("true", 2, "01"),
    typedEncode("bool", List("int:1"), "bad", pythonError("TypeError", "BOOL datum value must be a bool")),
    typedEncode("f64", List("float:1.5"), "float", bytesResult), decode("float", 4, "000000000000f83f"),
    typedEncode("f64", List("float:-0.0"), "zero", bytesResult), decode("zero", 4, "0000000000000000"),
    typedEncode("f64", List("float:nan"), "nan", bytesResult), decode("nan", 4, "000000000000f87f"),
    typedEncode("f64", List("float:inf"), "infinity", bytesResult), decode("infinity", 4, "000000000000f07f"),
    typedEncode("f64", List("int:1"), "bad", pythonError("TypeError", "F64 datum value must be a float")),
    typedEncode("f64", List("bool:true"), "bad", pythonError("TypeError", "F64 datum value must be a float")),
    typedEncode("bytes", List("bytes:00ff80"), "binary", bytesResult), decode("binary", 5, "00ff80"),
    typedEncode("bytes", List("bytes:"), "empty", bytesResult), decode("empty", 5, ""),
    typedEncode("bytes", List("bytearray:00ff"), "bad", typeError),
    typedEncode("bytes", List("str:62696e617279"), "bad", typeError),
    { ...typedEncode("set", List("tuple:2", highBytes, lowBytes), "set", bytesResult), save: "set" },
    members("set", List("tuple:2", "bytes", "bytes"), 2, List(Exact(low), Exact(high))),
    typedEncode("set", List("list:2", lowBytes, highBytes), "set2", { ...bytesResult, value: SavedPacked("set") }),
    typedEncode("set", List("tuple:0"), "emptySet", bytesResult), members("emptySet", List("tuple:0"), 0, List()),
    typedEncode("set", List("tuple:2", lowBytes, lowBytes), "duplicate",
      nativeError("invalid_payload", "record_type=datum;detail=set_not_strictly_sorted")),
    typedEncode("set", List("set:1", lowBytes), "bad", typeError),
    typedEncode("set", List("tuple:1", mutableId), "bad", typeError),
    typedEncode("set", List("tuple:1", longId), "bad", idLength),
    { ...typedEncode("multiset", List("tuple:3", highBytes, lowBytes, lowBytes), "multiset", bytesResult), save: "multiset" },
    decode("multiset", 12, "030000000000000000000000000000000000000000000000000000000000000000000000ffffffffffffffffffffffffffffffff"),
    members("multiset", List("tuple:3", "bytes", "bytes", "bytes"), 3, List(Exact(low), Exact(low), Exact(high))),
    typedEncode("multiset", List("list:3", lowBytes, highBytes, lowBytes), "multiset2", { ...bytesResult, value: SavedPacked("multiset") }),
    typedEncode("multiset", List("tuple:0"), "emptyMultiset", bytesResult),
    members("emptyMultiset", List("tuple:0"), 0, List()),
    typedEncode("multiset", List("set:1", lowBytes), "bad", typeError),
    typedEncode("multiset", List("tuple:1", mutableId), "bad", typeError),
    typedEncode("multiset", List("tuple:1", longId), "bad", idLength))

  pure val uriNormalization = List(
    check("uri_canonicalize", List("DML://SOURCE/a/../b/%7e?q=%41", "canonical"),
      { ...bytesResult, value: Exact("646d6c3a2f2f736f757263652f622f7e3f713d41") }),
    check("uri_canonicalize", List("py:str:646d6c3a78", "bad"), typeError),
    check("uri_canonicalize", List("py:bytearray:646d6c3a78", "bad"), typeError),
    check("uri_canonicalize", List("relative", "bad"), nativeError("invalid_payload", "record_type=datum;detail=uri_not_absolute")),
    check("uri_canonicalize", List("py:bytes:646d6c3a00", "bad"), nativeError("invalid_payload", "record_type=datum;detail=uri_not_ascii")),
    check("uri_canonicalize", List("py:bytes:646d6c3aff", "bad"), nativeError("invalid_payload", "record_type=datum;detail=uri_not_ascii")),
    check("uri_canonicalize", List("dml:%zz", "bad"), nativeError("invalid_payload", "")))

  pure val reportFields = List("refs", "broken_refs", "invalid_entries", "invalid_objects", "reachable_objects",
    "broken_reachable_edges", "broken_unreachable_edges", "intact_unreachable_objects", "broken_unreachable_objects")
  pure val reportShape = reportFields.foldl(List("dict:9"), (out, _) => out.concat(List("str", "int")))
  pure def reportItems(counters: List[str]): List[Value] = range(0, reportFields.length()).foldl(List(), (out, i) =>
    out.concat(List(Exact(reportFields[i]), Exact(counters[i]))))
  pure def headRows(names: List[str]): Expected = { ...ok,
    shape: names.foldl(List("list:2"), (out, _) => out.concat(List("tuple:2", "bytes", "bytes"))), count: 2,
    items: names.foldl(List(), (out, name) => out.concat(List(Exact(name), Saved("root")))) }
  pure val heads = headRows(List("6d61696e", "7a657461"))
  pure val tracking = { ...ok, shape: List("list:3", "tuple:3", "bytes", "bytes", "bytes",
      "tuple:3", "bytes", "bytes", "bytes", "tuple:3", "bytes", "bytes", "bytes"), count: 3,
    items: List(Exact("6f726967696e"), Exact("61"), Saved("root"), Exact("6f726967696e"), Exact("7a"), Saved("root"),
      Exact("6f726967696e32"), Exact("61"), Saved("root")) }
  pure val filtered = { ...ok, shape: List("list:2", "tuple:3", "bytes", "bytes", "bytes",
      "tuple:3", "bytes", "bytes", "bytes"), count: 2,
    items: List(Exact("6f726967696e"), Exact("61"), Saved("root"), Exact("6f726967696e"), Exact("7a"), Saved("root")) }
  pure val emptyRows = { ...ok, shape: List("list:0") }
  pure val cleanCounters = List("5", "0", "0", "0", "2", "0", "0", "1", "0")
  pure val fullReport = { ...ok,
    shape: List("tuple:2").concat(reportShape).concat(List("list:1", "tuple:2", "int", "bytes")),
    items: reportItems(cleanCounters).concat(List(Exact("2"), Saved("orphan"))) }
  pure val inspection = writer("source").concat(List(
    check("repo_schema", List("source"), { ...ok, shape: List("int"), count: 1 }),
    check("txn_ref_list", List("txn"), emptyRows), check("txn_tracking_ref_list", List("txn"), emptyRows),
    check("txn_check_integrity", List("txn"), nativeError("invalid_state", "transaction mode does not permit this repository scan"))))
    .concat(putObject("tree", List(), "tree")).concat(putObject("commit", List("tree"), "root"))
    .concat(putDatum("i64", List("42"), "orphan")).concat(List(
      check("txn_ref_create", List("txn", "zeta", "root"), ok),
      check("txn_ref_create", List("txn", "main", "root"), ok), check("txn_ref_list", List("txn"), heads), commit,
      check("repo_import_file_tracking", List("source", simpleStream, "scratch", "origin2", "a", "none", "fetched"), { ...bytesResult, writes: true }),
      check("repo_import_file_tracking", List("source", simpleStream, "scratch", "origin", "z", "none", "fetched"), { ...bytesResult, writes: true }),
      check("repo_import_file_tracking", List("source", simpleStream, "scratch", "origin", "a", "none", "fetched"), { ...bytesResult, writes: true }),
      begin("source", "write"),
      check("txn_tracking_ref_list", List("txn", "py:bytearray:6f726967696e"), typeError),
      check("txn_tracking_ref_delete_expected", List("txn", "origin", "a", "py:short_id:root"), idLength),
      check("txn_tracking_ref_delete_expected", List("txn", "origin", "a", "py:none"), typeError),
      check("txn_tracking_ref_list", List("txn"), tracking),
      check("txn_tracking_ref_delete_expected", List("txn", "origin", "a", "root"), ok), abort,
      begin("source", "read"), check("txn_ref_list", List("txn"), heads),
      check("retain_result", List("heads"), ok),
      check("txn_tracking_ref_list", List("txn"), tracking), check("txn_tracking_ref_list", List("txn", "none"), tracking),
      check("txn_tracking_ref_list", List("txn", "origin"), filtered),
      check("retain_result", List("tracking"), ok),
      check("txn_tracking_ref_list", List("txn", "absent"), emptyRows),
      check("txn_check_integrity", List("txn"), { ...ok, shape: reportShape, items: reportItems(cleanCounters) }),
      check("txn_check_integrity", List("txn", "false"), { ...ok, shape: reportShape, items: reportItems(cleanCounters) }),
      check("txn_check_integrity", List("txn", "true"), fullReport),
      check("retain_result", List("report"), ok),
      check("txn_check_integrity", List("txn", "py:int:1"), pythonError("TypeError", "include_unreachable must be a bool")),
      check("repo_schema", List("py:worker:source"), workerRejected),
      check("txn_ref_list", List("py:worker:txn"), workerRejected),
      check("txn_tracking_ref_list", List("py:worker:txn"), workerRejected),
      check("txn_tracking_ref_delete_expected", List("py:worker:txn", "origin", "a", "root"), workerRejected),
      check("txn_check_integrity", List("py:worker:txn"), workerRejected), abort,
      check("repo_close", List("py:keep:source"), ok),
      check("repo_schema", List("source"), nativeError("invalid_argument", "invalid schema arguments")), release("repo", "source"),
      check("retained_refs", List("heads"), heads), check("retained_refs", List("tracking"), filtered),
      check("retained_integrity", List("report"), fullReport)))

  pure val bindingViews = List(
    check("object_encode", List("node", "literal", low, "literal"), bytesResult),
    check("object_decode", List("literal", "literalView"),
      { ...ok, shape: List("tuple:3", "PyCapsule", "bytes", "int"), value: Exact(low) }),
    check("object_view_info", List("literalView"), { ...ok, shape: List("tuple:2", "int", "int"), value: Exact("3"), count: 1 }),
    check("object_encode", List("node", "subdag", high, "subdag"), bytesResult),
    check("object_decode", List("subdag", "subdagView"),
      { ...ok, shape: List("tuple:3", "PyCapsule", "bytes", "int"), value: Exact(high) }),
    check("object_view_info", List("subdagView"), { ...ok, shape: List("tuple:2", "int", "int"), value: Exact("3"), count: 2 }),
    check("object_encode", List("dag", low, "z", low, "a", high, "dag"), bytesResult),
    check("object_decode", List("dag", "dagView"),
      { ...ok, shape: List("tuple:3", "PyCapsule", "bytes", "int"), value: Exact(low), count: 2 }),
    release("packed", "dag"),
    check("object_view_info", List("dagView"), { ...ok, shape: List("tuple:2", "int", "int"), value: Exact("4") }),
    check("object_view_binding", List("dagView", "0", "binding"),
      { ...ok, shape: List("tuple:2", "bytes", "bytes"), value: Exact(high), items: List(Exact("61")) }),
    check("object_view_binding", List("dagView", "1", "binding"),
      { ...ok, shape: List("tuple:2", "bytes", "bytes"), value: Exact(low), items: List(Exact("7a")) }),
    check("object_view_binding", List("dagView", "-1", "binding"), pythonError("ValueError", "DAG index must be nonnegative")),
    check("object_view_binding", List("dagView", "2", "binding"), nativeError("invalid_argument", "invalid DAG binding access")),
    check("object_view_binding", List("literalView", "0", "binding"), nativeError("invalid_argument", "invalid DAG binding access")),
    check("object_view_info", List("py:bytes:"), pythonError("TypeError", "expected a daggerml.core.object_view handle")))

  pure val remotePair = { ...ok, shape: List("tuple:2", "bytes", "bytes"), count: 2,
    items: List(Exact("706c7567696e"), Exact("7b7d")) }
  pure val remoteRows = { ...ok, shape: List("list:1", "tuple:3", "bytes", "bytes", "bytes"), count: 1,
    items: List(Exact("6f726967696e"), Exact("706c7567696e"), Exact("7b7d")) }
  pure val remoteWrongHandle = pythonError("TypeError", "expected a daggerml.core.txn handle")
  pure val remoteBoundary = writer("source").concat(List(
    check("txn_remote_create", List("txn", "py:str:6f726967696e", "plugin", "{}"), typeError),
    check("txn_remote_create", List("txn", "origin", "py:bytearray:706c7567696e", "{}"), typeError),
    check("txn_remote_create", List("txn", "origin", "plugin", "py:none"), typeError),
    check("txn_remote_create", List("py:repo:source", "origin", "plugin", "{}"), remoteWrongHandle),
    check("txn_remote_get", List("py:repo:source", "origin"), remoteWrongHandle),
    check("txn_remote_list", List("py:repo:source"), remoteWrongHandle),
    check("txn_remote_delete_expected", List("py:repo:source", "origin", "plugin", "{}"), remoteWrongHandle),
    check("txn_remote_create", List("txn", "origin", "plugin", "{}"), ok),
    check("txn_remote_get", List("txn", "py:bytearray:6f726967696e"), typeError),
    check("txn_remote_delete_expected", List("txn", "origin", "py:str:706c7567696e", "{}"), typeError),
    check("txn_remote_delete_expected", List("txn", "origin", "plugin", "py:bytearray:7b7d"), typeError),
    check("txn_remote_create", List("py:worker:txn", "other", "plugin", "{}"), workerRejected),
    check("txn_remote_get", List("py:worker:txn", "origin"), workerRejected),
    check("txn_remote_list", List("py:worker:txn"), workerRejected),
    check("txn_remote_delete_expected", List("py:worker:txn", "origin", "plugin", "{}"), workerRejected),
    check("txn_remote_get", List("txn", "origin"), remotePair),
    check("retain_result", List("pair"), ok),
    check("txn_remote_list", List("txn"), remoteRows), check("retain_result", List("rows"), ok), commit,
    begin("source", "read"),
    check("txn_remote_create", List("txn", "other", "plugin", "{}"), nativeError("invalid_state", "transaction is not writable")),
    check("txn_remote_delete_expected", List("txn", "origin", "plugin", "{}"), nativeError("invalid_state", "transaction is not writable")),
    check("txn_remote_get", List("txn", "origin"), remotePair),
    check("txn_abort", List("py:keep:txn"), ok),
    check("txn_remote_get", List("txn", "origin"), nativeError("invalid_argument", "")),
    check("txn_remote_list", List("txn"), nativeError("invalid_argument", "")),
    check("txn_remote_create", List("txn", "other", "plugin", "{}"), nativeError("invalid_state", "transaction is not writable")),
    check("txn_remote_delete_expected", List("txn", "origin", "plugin", "{}"), nativeError("invalid_state", "transaction is not writable")),
    release("txn", "txn"), begin("source", "write"),
    check("txn_remote_delete_expected", List("txn", "origin", "plugin", "{}"), ok), commit,
    begin("source", "read"), check("txn_remote_get", List("txn", "origin"), nativeError("not_found", "remote was not found")),
    check("txn_remote_list", List("txn"), emptyRows), abort, close("source"),
    check("retained_remote", List("pair"), remotePair), check("retained_remotes", List("rows"), remoteRows)))

  pure val remotePoison = writer("source").concat(List(
    check("txn_remote_create", List("txn", "origin", "plugin", "{}"), ok),
    check("txn_remote_create", List("txn", "invalid", "plugin", "py:bytes:ff"), nativeError("invalid_utf8", "")),
    check("txn_commit", List("txn"), nativeError("invalid_state", "transaction cannot be committed")),
    begin("source", "write"),
    check("txn_remote_get", List("txn", "missing"), nativeError("not_found", "remote was not found")),
    check("txn_remote_get", List("txn", "bad/name"), nativeError("invalid_argument", "")),
    check("txn_remote_create", List("txn", "survives-reads", "plugin", "{}"), ok), commit,
    begin("source", "read"), check("txn_remote_get", List("txn", "origin"), nativeError("not_found", "remote was not found")),
    check("txn_remote_list", List("txn"), { ...remoteRows,
      items: List(Exact("73757276697665732d7265616473"), Exact("706c7567696e"), Exact("7b7d")) }), abort, close("source")))

  pure val receiptBytes = "444d4c50010101000000000000000000a6ab2c865aaa16b8d45bcef37df5752cb6ffdfcc73454a241266971a216deb48d0fd8683c97af6b4f3ea62b868f1649069184e2a5406c62891d1c787ce3844d3000004006d61696e000000000000000000000000000000000001d371ef52cac51307726f79c02f367a56"
  pure val receiptRows = { ...ok, shape: List("list:1", "tuple:2", "bytes", "bytes"), count: 1,
    items: List(Exact("6f70"), Exact(receiptBytes)) }
  pure val receiptBoundary = writer("source").concat(List(check("txn_commit", List("txn"), ok),
    check("repo_import_incremental_file_expected_receipt", List("source", simpleStream, "scratch", "main", "none", "op", "false", "0", "0", "root"),
      { ...bytesResult, writes: true }), begin("source", "write"),
    check("txn_push_receipt_get", List("py:repo:source", "op", "bad"), remoteWrongHandle),
    check("txn_push_receipt_list", List("py:repo:source"), remoteWrongHandle),
    check("txn_push_receipt_delete_expected", List("py:repo:source", "op", receiptBytes), remoteWrongHandle),
    check("txn_push_receipt_get", List("txn", "py:str:6f70", "bad"), typeError),
    check("txn_push_receipt_get", List("txn", "py:bytearray:6f70", "bad"), typeError),
    check("txn_push_receipt_delete_expected", List("txn", "op", "py:bytearray:00"), typeError),
    check("txn_push_receipt_delete_expected", List("txn", "op", "py:none"), typeError),
    check("txn_push_receipt_get", List("py:worker:txn", "op", "bad"), workerRejected),
    check("txn_push_receipt_list", List("py:worker:txn"), workerRejected),
    check("txn_push_receipt_delete_expected", List("py:worker:txn", "op", receiptBytes), workerRejected),
    check("txn_push_receipt_get", List("txn", "missing", "bad"), nativeError("not_found", "")),
    check("txn_push_receipt_get", List("txn", "bad/name", "bad"), nativeError("invalid_argument", "")),
    check("txn_push_receipt_get", List("txn", "op", "copied-receipt"), { ...bytesResult, value: Exact(receiptBytes) }),
    check("txn_push_receipt_list", List("txn"), receiptRows), check("retain_result", List("receipts"), ok),
    check("txn_push_receipt_delete_expected", List("txn", "op", "copied-receipt"), ok),
    check("txn_push_receipt_get", List("txn", "op", "bad"), nativeError("not_found", "")),
    check("txn_push_receipt_list", List("txn"), emptyRows), commit,
    begin("source", "read"), check("txn_push_receipt_list", List("txn"), emptyRows),
    check("txn_push_receipt_delete_expected", List("txn", "op", "copied-receipt"), nativeError("invalid_state", "")),
    check("txn_abort", List("py:keep:txn"), ok),
    check("txn_push_receipt_get", List("txn", "op", "bad"), nativeError("invalid_argument", "")),
    check("txn_push_receipt_list", List("txn"), nativeError("invalid_argument", "")),
    check("txn_push_receipt_delete_expected", List("txn", "op", "copied-receipt"), nativeError("invalid_state", "")),
    release("txn", "txn"), close("source"),
    check("retained_refs", List("receipts"), receiptRows)))

  pure val tagBoundary = writer("source").concat(putObject("tree", List(), "tree"))
    .concat(putObject("commit", List("tree"), "root")).concat(List(
      check("txn_tag_list", List("txn"), emptyRows),
      check("txn_tag_create", List("py:repo:source", "main", "root"), remoteWrongHandle),
      check("txn_tag_get", List("py:repo:source", "main", "bad"), remoteWrongHandle),
      check("txn_tag_list", List("py:repo:source"), remoteWrongHandle),
      check("txn_tag_delete_expected", List("py:repo:source", "main", "root"), remoteWrongHandle),
      check("txn_tag_create", List("txn", "py:str:6d61696e", "root"), typeError),
      check("txn_tag_create", List("txn", "main", "py:short_id:root"), idLength),
      check("txn_tag_get", List("txn", "py:bytearray:6d61696e", "bad"), typeError),
      check("txn_tag_delete_expected", List("txn", "main", "py:none"), typeError),
      check("txn_tag_delete_expected", List("txn", "main", "py:text_id:root"), idLength),
      check("txn_tag_create", List("py:worker:txn", "main", "root"), workerRejected),
      check("txn_tag_get", List("py:worker:txn", "main", "bad"), workerRejected),
      check("txn_tag_list", List("py:worker:txn"), workerRejected),
      check("txn_tag_delete_expected", List("py:worker:txn", "main", "root"), workerRejected),
      check("txn_tag_get", List("txn", "missing", "bad"), nativeError("not_found", "")),
      check("txn_tag_get", List("txn", "bad/name", "bad"), nativeError("invalid_argument", "")),
      check("txn_tag_create", List("txn", "zeta", "root"), ok),
      check("txn_tag_create", List("txn", "main", "root"), ok),
      check("txn_tag_list", List("txn"), heads),
      check("txn_ref_list", List("txn"), emptyRows), commit,
      begin("source", "read"),
      check("txn_tag_get", List("txn", "main", "selected"), { ...bytesResult, value: Saved("root") }),
      check("txn_tag_list", List("txn"), heads), check("retain_result", List("tags"), ok),
      check("txn_tag_create", List("txn", "other", "root"), nativeError("invalid_state", "")),
      check("txn_tag_delete_expected", List("txn", "main", "root"), nativeError("invalid_state", "")),
      check("txn_abort", List("py:keep:txn"), ok),
      check("txn_tag_get", List("txn", "main", "bad"), nativeError("invalid_argument", "")),
      check("txn_tag_list", List("txn"), nativeError("invalid_argument", "")),
      check("txn_tag_create", List("txn", "other", "root"), nativeError("invalid_state", "")),
      check("txn_tag_delete_expected", List("txn", "main", "root"), nativeError("invalid_state", "")),
      release("txn", "txn"), begin("source", "write"),
      check("txn_tag_delete_expected", List("txn", "main", "root"), ok),
      check("txn_tag_delete_expected", List("txn", "zeta", "root"), ok), commit,
      begin("source", "read"), check("txn_tag_list", List("txn"), emptyRows), abort, close("source"),
      check("retained_refs", List("tags"), heads)))

  pure def trackingBoundary(kind: str): List[Check] = {
    val readOp = if (kind == "tag") "txn_tracking_tag_get" else "txn_tracking_ref_get"
    val advance = if (kind == "tag") "txn_tracking_tag_advance_expected" else "txn_tracking_ref_advance_expected"
    val delete = if (kind == "tag") "txn_tracking_tag_delete_expected" else "txn_tracking_ref_delete_expected"
    val list = if (kind == "tag") "txn_tracking_tag_list" else "txn_tracking_ref_list"
    val rows = { ...ok, shape: List("list:1", "tuple:3", "bytes", "bytes", "bytes"), count: 1,
      items: List(Exact("6f726967696e"), Exact("6d61696e"), Saved("root")) }
    writer("source").concat(putObject("tree", List(), "tree"))
      .concat(putObject("commit", List("tree"), "root")).concat(List(
        check(list, List("txn"), emptyRows),
        check(readOp, List("py:repo:source", "origin", "main", "bad"), remoteWrongHandle),
        check(list, List("py:repo:source"), remoteWrongHandle),
        check(advance, List("py:repo:source", "origin", "main", "root", "none"), remoteWrongHandle),
        check(delete, List("py:repo:source", "origin", "main", "root"), remoteWrongHandle),
        check(readOp, List("txn", "py:str:6f726967696e", "main", "bad"), typeError),
        check(readOp, List("txn", "origin", "py:bytearray:6d61696e", "bad"), typeError),
        check(list, List("txn", "py:bytearray:6f726967696e"), typeError),
        check(advance, List("txn", "origin", "main", "py:none", "none"), typeError),
        check(advance, List("txn", "origin", "main", "py:short_id:root", "none"), idLength),
        check(advance, List("txn", "origin", "main", "root", "py:short_id:root"), idLength),
        check(delete, List("txn", "origin", "main", "py:none"), typeError),
        check(delete, List("txn", "origin", "main", "py:text_id:root"), idLength),
        check(readOp, List("py:worker:txn", "origin", "main", "bad"), workerRejected),
        check(list, List("py:worker:txn"), workerRejected),
        check(advance, List("py:worker:txn", "origin", "main", "root", "none"), workerRejected),
        check(delete, List("py:worker:txn", "origin", "main", "root"), workerRejected),
        check(readOp, List("txn", "origin", "missing", "bad"), nativeError("not_found", "")),
        check(readOp, List("txn", "origin", "bad/name", "bad"), nativeError("invalid_argument", "")),
        check(advance, List("txn", "origin", "main", "root", "none"), ok),
        check(readOp, List("txn", "origin", "main", "selected"), { ...bytesResult, value: Saved("root") }),
        check(advance, List("txn", "origin", "main", "root", "root"), ok),
        check(list, List("txn"), rows), check(list, List("txn", "none"), rows),
        check(list, List("txn", "origin"), rows), check("retain_result", List("tracking-copy"), ok),
        check(list, List("txn", "other"), emptyRows),
        check("txn_ref_list", List("txn"), emptyRows), check("txn_tag_list", List("txn"), emptyRows), commit,
        begin("source", "read"),
        check(readOp, List("txn", "origin", "main", "selected"), { ...bytesResult, value: Saved("root") }),
        check(advance, List("txn", "origin", "main", "root", "root"), nativeError("invalid_state", "")),
        check(delete, List("txn", "origin", "main", "root"), nativeError("invalid_state", "")),
        check("txn_abort", List("py:keep:txn"), ok),
        check(readOp, List("txn", "origin", "main", "bad"), nativeError("invalid_argument", "")),
        check(list, List("txn"), nativeError("invalid_argument", "")),
        check(advance, List("txn", "origin", "main", "root", "root"), nativeError("invalid_state", "")),
        check(delete, List("txn", "origin", "main", "root"), nativeError("invalid_state", "")),
        release("txn", "txn"), begin("source", "write"),
        check(delete, List("txn", "origin", "main", "root"), ok), abort,
        begin("source", "write"), check(list, List("txn"), rows),
        check(delete, List("txn", "origin", "main", "root"), ok), commit,
        begin("source", "read"), check(list, List("txn"), emptyRows), abort, close("source"),
        check("retained_refs", List("tracking-copy"), rows)))
  }
  pure val simpleDigest = "d0fd8683c97af6b4f3ea62b868f1649069184e2a5406c62891d1c787ce3844d3"
  pure val tagTransportBoundary = writer("source").concat(putObject("tree", List(), "tree"))
    .concat(putObject("commit", List("tree"), "root")).concat(List(
      check("repo_import_incremental_file_tag_receipt", List("py:bytes:", simpleStream, "scratch", "main", "op", "0", "0", "bad"), typeError),
      check("repo_import_file_tracking_tag", List("py:bytes:", simpleStream, "scratch", "origin", "main", "none", "bad"), typeError),
      check("repo_lookup_incremental_file_tag_push_receipt", List("py:bytes:", "op", "main", "root", simpleDigest, "bad"), typeError),
      commit,
      check("repo_import_incremental_file_tag_receipt", List("source", simpleStream, "scratch", "py:str:6d61696e", "op", "0", "0", "bad"), typeError),
      check("repo_import_incremental_file_tag_receipt", List("source", simpleStream, "scratch", "main", "py:bytearray:6f70", "0", "0", "bad"), typeError),
      check("repo_import_incremental_file_tag_receipt", List("source", "py:bytearray:", "scratch", "main", "op", "0", "0", "bad"), typeError),
      check("repo_import_file_tracking_tag", List("source", simpleStream, "scratch", "origin", "main", "py:short_id:root", "bad"), idLength),
      check("repo_lookup_incremental_file_tag_push_receipt", List("source", "op", "main", "py:short_id:root", simpleDigest, "bad"), idLength),
      check("repo_lookup_incremental_file_tag_push_receipt", List("source", "op", "main", "root", "py:bytearray:00", "bad"), typeError),
      check("repo_lookup_incremental_file_tag_push_receipt", List("source", "op", "main", "root", "00", "bad"), nativeError("invalid_argument", "")),
      check("repo_import_incremental_file_tag_receipt", List("py:worker:source", simpleStream, "scratch", "main", "op", "0", "0", "bad"), workerRejected),
      check("repo_import_file_tracking_tag", List("py:worker:source", simpleStream, "scratch", "origin", "main", "none", "bad"), workerRejected),
      check("repo_lookup_incremental_file_tag_push_receipt", List("py:worker:source", "op", "main", "root", simpleDigest, "bad"), workerRejected),
      begin("source", "read"),
      check("repo_import_incremental_file_tag_receipt", List("source", simpleStream, "scratch", "main", "op", "0", "0", "bad"), nativeError("invalid_state", "")),
      check("repo_import_file_tracking_tag", List("source", simpleStream, "scratch", "origin", "main", "none", "bad"), nativeError("invalid_state", "")),
      check("repo_lookup_incremental_file_tag_push_receipt", List("source", "op", "main", "root", simpleDigest, "bad"), nativeError("invalid_state", "")), abort,
      check("repo_import_incremental_file_tag_receipt", List("source", simpleStream, "scratch", "bad/name", "op", "0", "0", "bad"), nativeError("invalid_argument", "")),
      check("repo_import_incremental_file_tag_receipt", List("source", simpleStream, "scratch", "main", "op", "0", "0", "accepted"), { ...bytesResult, value: Saved("root"), writes: true }),
      check("repo_import_incremental_file_tag_receipt", List("source", simpleStream, "scratch", "main", "op", "20", "0", "retry"), { ...bytesResult, value: Saved("root") }),
      check("repo_import_incremental_file_tag_receipt", List("source", simpleStream, "scratch", "main", "fresh", "0", "0", "bad"), nativeError("invalid_state", "")),
      check("repo_lookup_incremental_file_tag_push_receipt", List("source", "op", "main", "root", simpleDigest, "looked"), { ...bytesResult, value: Saved("root") }),
      check("repo_import_file_tracking_tag", List("source", simpleStream, "scratch", "origin", "main", "none", "fetched"), { ...bytesResult, value: Saved("root"), writes: true }),
      check("repo_import_file_tracking_tag", List("source", simpleStream, "scratch", "origin", "main", "root", "same"), { ...bytesResult, value: Saved("root") }),
      check("repo_close", List("py:keep:source"), ok),
      check("repo_import_incremental_file_tag_receipt", List("source", simpleStream, "scratch", "main", "op", "0", "0", "bad"), nativeError("invalid_argument", "")),
      check("repo_import_file_tracking_tag", List("source", simpleStream, "scratch", "origin", "main", "none", "bad"), nativeError("invalid_argument", "")),
      check("repo_lookup_incremental_file_tag_push_receipt", List("source", "op", "main", "root", simpleDigest, "bad"), nativeError("invalid_argument", "")), release("repo", "source")))

  pure def namedTrackingBoundary(tag: bool): List[Check] = {
    val op = if (tag) "repo_import_file_tracking_tag_remote_expected" else "repo_import_file_tracking_remote_expected"
    writer("source").concat(putObject("tree", List(), "tree"))
      .concat(putObject("commit", List("tree"), "root")).concat(List(
      check("txn_remote_create", List("txn", "origin", "filesystem", "A"), ok),
      check(op, List("source", simpleStream, "scratch", "origin", "main", "none", "filesystem", "A", "bad"), nativeError("invalid_state", "")), commit,
      check(op, List("py:bytes:", simpleStream, "scratch", "origin", "main", "none", "filesystem", "A", "bad"), typeError),
      check(op, List("source", simpleStream, "scratch", "origin", "main", "none", "py:str:66696c6573797374656d", "A", "bad"), typeError),
      check(op, List("source", simpleStream, "scratch", "origin", "main", "none", "filesystem", "py:bytearray:41", "bad"), typeError),
      check(op, List("source", simpleStream, "scratch", "origin", "main", "py:short_id:root", "filesystem", "A", "bad"), idLength),
      check(op, List("py:worker:source", simpleStream, "scratch", "origin", "main", "none", "filesystem", "A", "bad"), workerRejected),
      check(op, List("source", simpleStream, "scratch", "origin", "main", "none", "filesystem", "B", "bad"), nativeError("invalid_state", "")),
      check(op, List("source", simpleStream, "scratch", "origin", "main", "none", "filesystem", "A", "selected"), { ...bytesResult, value: Saved("root"), writes: true }),
      check(op, List("source", simpleStream, "scratch", "origin", "main", "root", "filesystem", "A", "same"), { ...bytesResult, value: Saved("root") }),
      check(op, List("source", simpleStream, "scratch", "origin", "main", "root", "filesystem", "B", "bad"), nativeError("invalid_state", "")),
      check(op, List("source", simpleStream, "scratch", "origin", "main", "none", "filesystem", "A", "bad"), nativeError("invalid_state", "")),
      check("repo_close", List("py:keep:source"), ok),
      check(op, List("source", simpleStream, "scratch", "origin", "main", "root", "filesystem", "A", "bad"), nativeError("invalid_argument", "")), release("repo", "source")))
  }

  pure val errorBoundary = List(
    typedEncode("error", List(lowBytes), "error", bytesResult), decode("error", 11, low),
    members("error", List("tuple:1", "bytes"), 1, List(Exact(low))),
    typedEncode("error", List(mutableId), "bad", typeError),
    typedEncode("error", List("str:616263"), "bad", typeError),
    typedEncode("error", List("bytes:00"), "bad", idLength),
    typedEncode("error", List(longId), "bad", idLength),
    check("object_encode", List("node", "error", low, "node"), bytesResult),
    check("object_decode", List("node", "view"), { ...handle, shape: List("tuple:3", "PyCapsule", "bytes", "int"), value: Exact(low) }),
    check("object_view_info", List("view"), { ...ok, shape: List("tuple:2", "int", "int"), value: Exact("3"), count: 3 }))
  pure val indexBoundary = writer("source").concat(putObject("tree", List(), "tree"))
    .concat(putObject("commit", List("tree"), "root")).concat(List(
      check("txn_index_create", List("txn", "same", "py:short_id:root"), idLength),
      check("txn_index_create", List("txn", "py:str:73616d65", "root"), typeError),
      check("txn_index_create", List("txn", "same", "root"), ok),
      check("txn_index_update", List("txn", "same", "root"), ok),
      check("txn_index_get", List("txn", "same", "got"), { ...bytesResult, value: Saved("root") }),
      check("txn_index_list", List("txn"), { ...ok, shape: List("list:1", "tuple:2", "bytes", "bytes"), count: 1, items: List(Exact("73616d65"), Saved("root")) }),
      check("retain_result", List("index-list"), ok),
      check("txn_index_delete_expected", List("txn", "same", "root"), ok), commit, close("source"),
      check("retained_refs", List("index-list"), { ...ok, shape: List("list:1", "tuple:2", "bytes", "bytes"), count: 1, items: List(Exact("73616d65"), Saved("root")) })))
  // Each request below is exactly one public C API call through the thin binding.
  pure val forceReceiptBoundary = writer("source").concat(putObject("tree", List(), "tree"))
    .concat(putObject("commit", List("tree"), "root"))
    .concat(putObject("commit", List("tree", "root"), "tip")).concat(List(
      check("txn_ref_create", List("txn", "main", "tip"), ok), commit,
      check("repo_import_incremental_file_expected_receipt", List("source", simpleStream, "scratch", "main", "tip", "force", "py:int:1", "10", "0", "bad"), typeError),
      check("repo_import_incremental_file_expected_receipt", List("source", simpleStream, "scratch", "main", "tip", "force", "true", "py:bool:true", "0", "bad"), typeError),
      check("repo_import_incremental_file_expected_receipt", List("source", simpleStream, "scratch", "main", "tip", "force", "true", "-1", "0", "bad"), pythonError("OverflowError", "")),
      check("repo_import_incremental_file_expected_receipt", List("source", simpleStream, "scratch", "main", "tip", "force", "true", "18446744073709551616", "0", "bad"), pythonError("OverflowError", "")),
      check("repo_import_incremental_file_expected_receipt", List("source", simpleStream, "scratch", "main", "none", "force", "true", "10", "0", "bad"), nativeError("invalid_argument", "")),
      check("repo_import_file_expected_force", List("source", simpleStream, "scratch", "main", "none", "bad"), nativeError("invalid_argument", "")),
      check("repo_import_incremental_file_expected_receipt", List("source", simpleStream, "scratch", "main", "tip", "force", "false", "10", "0", "bad"), nativeError("invalid_state", "")),
      check("repo_import_incremental_file_expected_receipt", List("source", simpleStream, "scratch", "main", "root", "force", "true", "10", "0", "bad"), nativeError("invalid_state", "")),
      check("repo_import_incremental_file_expected_receipt", List("source", simpleStream, "scratch", "main", "tip", "force", "true", "10", "0", "forced"), { ...bytesResult, value: Saved("root"), writes: true }),
      check("repo_lookup_incremental_file_push_receipt", List("source", "force", "main", "tip", "root", simpleDigest, "false", "bad"), nativeError("invalid_state", "")),
      check("repo_lookup_incremental_file_push_receipt", List("source", "force", "main", "tip", "root", simpleDigest, "true", "historical"), { ...bytesResult, value: Saved("root") }),
      begin("source", "read"),
      save("txn_push_receipt_get", List("txn", "force", "original"), bytesResult, "original"), abort,
      check("repo_import_incremental_file_expected_receipt", List("source", simpleStream, "scratch", "main", "tip", "force", "true", "20", "10", "boundary"), { ...bytesResult, value: Saved("root") }),
      begin("source", "read"),
      check("txn_push_receipt_get", List("txn", "force", "unchanged"), { ...bytesResult, value: Saved("original") }),
      check("txn_push_receipt_prune_older_than", List("txn", "20"), nativeError("invalid_state", "")), abort,
      check("repo_import_incremental_file_expected_receipt", List("source", simpleStream, "scratch", "main", "tip", "force", "true", "21", "10", "expired-stale"), nativeError("invalid_state", "")),
      check("repo_lookup_incremental_file_push_receipt", List("source", "force", "main", "tip", "root", simpleDigest, "true", "rollback"), { ...bytesResult, value: Saved("root") }),
      check("repo_import_incremental_file_expected_receipt", List("source", simpleStream, "scratch", "main", "root", "new", "false", "21", "10", "fresh"), { ...bytesResult, value: Saved("root"), writes: true }),
      check("repo_lookup_incremental_file_push_receipt", List("source", "force", "main", "tip", "root", simpleDigest, "true", "forgotten"), nativeError("not_found", "")),
      begin("source", "write"),
      check("txn_push_receipt_prune_older_than", List("txn", "py:bool:false"), typeError),
      check("txn_push_receipt_prune_older_than", List("txn", "-1"), pythonError("OverflowError", "")),
      check("txn_push_receipt_prune_older_than", List("txn", "20"), { ...ok, shape: List("int"), count: 0 }),
      check("txn_push_receipt_prune_older_than", List("txn", "21"), { ...ok, shape: List("int"), count: 1 }), abort,
      check("repo_lookup_incremental_file_push_receipt", List("source", "new", "main", "root", "root", simpleDigest, "false", "aborted"), { ...bytesResult, value: Saved("root") }),
      begin("source", "write"),
      check("txn_push_receipt_prune_older_than", List("txn", "21"), { ...ok, shape: List("int"), count: 1 }), commit,
      check("repo_lookup_incremental_file_push_receipt", List("source", "new", "main", "root", "root", simpleDigest, "false", "forgotten"), nativeError("not_found", "")),
      close("source")))
  pure val cases = List(forceReceiptBoundary, errorBoundary, indexBoundary, repository, workingWriter, canonicalMap, badMapShapes, nullUri,
    listAndMapMembers, badListShapes, poisonedMap, nestedTransfer, bundleBoundary, applyBoundary,
    consumption, viewOwnership, viewSubclass, repositoryOwnership, ownerDrop, workerDrop,
    remainingKinds, uriNormalization, inspection, bindingViews, remoteBoundary, remotePoison, receiptBoundary, tagBoundary,
    trackingBoundary("ref"), trackingBoundary("tag"), tagTransportBoundary,
    namedTrackingBoundary(false), namedTrackingBoundary(true))
  var histories: List[List[Request]]
  action init = histories' = cases.foldl(List(), (out, history) => out.append(history.mapList(checkRow => checkRow.request)))
  action step = histories' = histories
}
