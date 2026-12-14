"""Installed packed SDK workflow; no publication planner or legacy CAS bridge."""
import hashlib
import json
from pathlib import Path
import shutil
import struct
import zlib

from daggerml import core, remotes
import sync_smoke_helpers as full
from s3_loopback_support import s3_adapter_environment, s3_server


def encoded(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":")).encode("ascii")


def inventory(data):
    """Independent streaming-chunk decoder of native output (not a planner)."""
    if struct.unpack_from("<4sII", data) != (b"DMLK", 1, 0): raise ValueError("DMLK header")
    index_offset, = struct.unpack_from("<Q", data, len(data)-24)
    offset, rows = 12, []
    while offset < index_offset:
        length, decoded, codec = struct.unpack_from("<III", data, offset); offset += 12
        payload = data[offset:offset+length]; offset += length
        raw = zlib.decompress(payload) if codec == 1 else payload
        if codec not in (0, 1) or len(raw) != decoded: raise ValueError("DMLK chunk")
        cursor = 0
        while cursor < len(raw):
            kind, reserved, size, identity = struct.unpack_from("<HHI16s", raw, cursor)
            end = cursor+24+size
            if reserved or end > len(raw): raise ValueError("DMLK frame")
            rows.append((kind, identity.hex(), hashlib.sha256(raw[cursor:end]).hexdigest(), end-cursor)); cursor = end
    if offset != index_offset: raise ValueError("DMLK index boundary")
    return sorted(rows)


def plan(state): return json.loads((state / "data/plan.json").read_bytes())

def pack_wire(result, method=None):
    return [row for row in result["wire"] if "/packs/" in row["key"] and (method is None or row["method"] == method)]

def metadata_puts(result):
    return [row for row in result["wire"] if row["method"] == "PUT" and row["key"].endswith("/metadata.json")]


def exercise(work, size, adapter, Client, verify):
    work.mkdir(); source, local = work / "source", work / "local"
    selected, commits = full.history(source, size)
    expected = {key: (value, size) for key, value in commits.items()}
    local_head = full.seed(local, "main", 100, 1024)
    with s3_server(work) as server, s3_adapter_environment(work, server, adapter=adapter) as env:
        client = Client(work, env, server=server)
        target = {"bucket": "dml-full-fixture", "prefix": "repository", "region": "us-east-1"}
        for path in (source, local):
            with full.core_repo(path) as handle: remotes.add_remote(handle, b"upstream", b"s3", target)
        state, fetched = work / "push-state", work / "fetch-state"
        prepared = client.prepare("prepare", source, selected.hex(), state, "main", "absent", "initial")
        assert prepared["wire"] == [] and not (work / "pack-cache").exists()
        assert not any(path.is_file() for path in (state / "data").rglob("*"))
        intent = json.loads((state / "intent.json").read_bytes())
        assert intent["local"] is not None and intent["stream_sha256"] is None and intent["manifest_sha256"] is None and intent["pointers"] == []
        metadata = server.objects / "repository/metadata.json"; metadata.parent.mkdir(exist_ok=True)
        metadata.write_bytes(encoded({"profile": "dml-cas-typed-refs-v1", "inventory_scope": "typed-sha256",
                                     "version": 2, "heads": {}, "tags": {}, "receipts": {}}))
        refused = client.run("legacy-layout-refused", "push", "--state", state, ok=False, status="unsupported_profile")
        assert refused["requests"]["PUT"] == 0 and not (work / "pack-cache").exists(); metadata.unlink()
        paused = client.run("push-planned-paused", "--piece-budget", "0", "push", "--state", state, ok=False, status="paused")
        packs = plan(state)["packs"]
        rows = sorted(row for pack in packs for row in inventory((state / "data/packs" / pack["sha256"]).read_bytes()))
        assert len(rows) == 45 and len({(row[0], row[1]) for row in rows}) == 45
        assert sum(row[3] for row in rows) > size*9 and sum(pack["records"] for pack in packs) == 45
        if size*9 > 64 << 20: assert len(packs) >= 2
        assert not metadata.exists() and not pack_wire(paused, "PUT")
        partial = None
        if len(packs) > 1:
            partial = client.run("push-partial", "--piece-budget", "1", "push", "--state", state, ok=False, status="paused")
            assert len(pack_wire(partial, "PUT")) == 1 and not metadata_puts(partial)
        source.rename(work / "retired-source"); source = work / "retired-source"
        if size*9 > 1 << 20:
            unchanged = {path.name: path.read_bytes() for path in (metadata.parent / "packs").glob("*")}
            limited = client.run("source-free-explicit-low-capacity", "resume", state,
                                 map_size=1 << 20, ok=False, status="map_full")
            assert not pack_wire(limited) and not metadata_puts(limited) and not metadata.exists()
            assert {path.name: path.read_bytes() for path in (metadata.parent / "packs").glob("*")} == unchanged
        resumed = client.run("push-resumed-no-source", "resume", state)
        results = [paused, resumed]+([partial] if partial else [])
        assert sum(result["pack_body_sent"] for result in results) == sum(pack["size"] for pack in packs)
        assert sum(result["pack_body_received"] for result in results) == 0
        assert sorted(row["key"].rsplit("/", 1)[-1] for row in pack_wire(resumed, "HEAD")) == sorted(pack["sha256"] for pack in packs)
        assert len(metadata_puts(resumed)) == 1
        for index, row in enumerate(resumed["wire"]):
            if row["method"] == "PUT" and "/packs/" in row["key"]:
                assert not any(later["key"] == row["key"] and later["method"] in ("GET", "HEAD") for later in resumed["wire"][index+1:])
        assert json.loads(metadata.read_bytes())["heads"]["main"] == selected.hex()
        assert {path.name for path in metadata.parent.iterdir()} == {"metadata.json", "packs"}
        store = metadata.parent / "packs"
        budget = "1" if len(packs) > 1 else "0"
        received = client.run("fetch-paused", "--piece-budget", budget, "-R", local, "fetch", "upstream", "main", "--state", fetched,
                              "--source-id", selected.hex(), "--expected", "absent", ok=False, status="paused")
        assert full.head(local) == local_head.hex() and full.head(local, remote="upstream") is None
        saved_metadata = metadata.read_bytes(); moved = json.loads(saved_metadata); moved["heads"].pop("main"); metadata.write_bytes(encoded(moved))
        downloads = fetched / "data/downloads"; downloads.mkdir(exist_ok=True)
        corrupt = next(downloads.iterdir(), None)
        if corrupt is None:
            # Obtain a real native pending descriptor before injecting a
            # damaged declared file; never mistake out-of-plan rejection for
            # saved-payload verification on a singleton budget-zero fetch.
            held = work / "temporarily-held-pack"; missing = store / packs[0]["sha256"]
            missing.rename(held)
            try:
                declared_failure = client.run("fetch-declares-missing-progress", "resume", fetched,
                                              ok=False, status="integrity_error")
                assert not metadata_puts(declared_failure) and not any(downloads.iterdir())
            finally: held.rename(missing)
            declared = {pack["sha256"]: pack for pack in plan(fetched)["packs"]}
            assert packs[0]["sha256"] in declared
            corrupt = downloads / packs[0]["sha256"]; shutil.copyfile(missing, corrupt)
        accepted = json.loads(core.admin_inspect(fetched, core.ADMIN_CALLER_STATE))
        assert len(accepted["entries"]) == 1 and not accepted["entries"][0]["issues"]
        corrupt.write_bytes(corrupt.read_bytes()[:-1]); before = full.identity(local)
        bad = client.run("fetch-corrupt-owned-download", "resume", fetched, ok=False, status="integrity_error")
        assert full.identity(local) == before and not metadata_puts(bad)
        corrupt.unlink(); finished = client.run("fetch-resumed-pinned-selection", "resume", fetched)
        verify(local, selected, expected)
        assert full.head(local) == local_head.hex() and full.head(local, remote="upstream") == selected.hex()
        assert all(row["range"] is None for row in pack_wire(finished, "GET"))
        metadata.write_bytes(saved_metadata)
        # Missing/corrupt remote bodies must fail when records are actually
        # missing locally, without entering the single receiving writer.
        empty = work / "empty-local"; empty_head = full.seed(empty, "main", 101, 1024)
        with full.core_repo(empty) as handle: remotes.add_remote(handle, b"upstream", b"s3", target)
        victim = store / packs[0]["sha256"]; saved_body = victim.read_bytes(); unchanged = full.identity(empty)
        victim.unlink()
        bad = client.fetch("missing-source-body", work / "missing-fetch", selected.hex(), empty, "main", "absent", ok=False, status="integrity_error")
        assert not victim.exists() and full.identity(empty) == unchanged and not metadata_puts(bad)
        victim.write_bytes(saved_body[:-1])
        bad = client.fetch("corrupt-source-body", work / "corrupt-fetch", selected.hex(), empty, "main", "absent", ok=False, status="integrity_error")
        assert victim.read_bytes() == saved_body[:-1] and full.identity(empty) == unchanged and not metadata_puts(bad)
        assert full.head(empty) == empty_head.hex() and full.head(empty, remote="upstream") is None
        for failed in (work / "missing-fetch", work / "corrupt-fetch"):
            report = json.loads(core.admin_inspect(failed, core.ADMIN_CALLER_STATE))
            assert len(report["entries"]) == 1 and not report["entries"][0]["issues"]
            assert report["entries"][0]["classification"] not in ("foreign", "corrupt")
            declared = {pack["sha256"]: pack for pack in plan(failed)["packs"]}
            for path in (failed / "data/downloads").rglob("*"):
                assert path.is_file() and path.name in declared
                payload = path.read_bytes(); descriptor = declared[path.name]
                assert len(payload) == descriptor["size"] and hashlib.sha256(payload).hexdigest() == path.name
                assert len(inventory(payload)) == descriptor["records"]
        prefix = {path.name for path in (work / "corrupt-fetch/data/downloads").rglob("*") if path.is_file()}
        victim.unlink()
        skipped = client.fetch("complete-local-skips-missing-body", work / "complete-fetch", selected.hex(), local, "main", selected.hex())
        assert not pack_wire(skipped) and not victim.exists()
        victim.write_bytes(saved_body)
        retry = client.run("failed-get-explicit-retry", "resume", work / "corrupt-fetch")
        assert not any(row["key"].rsplit("/", 1)[-1] in prefix for row in pack_wire(retry, "GET"))
        verify(empty, selected, expected)
        assert full.head(empty) == empty_head.hex() and full.head(empty, remote="upstream") == selected.hex()
        for ref, expected_tip, operation in (("mirror", "absent", "mirror"), ("main", selected.hex(), "old-same")):
            saved = work / (operation+"-state")
            prepared = client.prepare(operation+"-prepare", source, selected.hex(), saved, ref, expected_tip, operation)
            assert prepared["wire"] == []
            result = client.run(operation+"-push", "push", "--state", saved)
            assert not pack_wire(result) and len(metadata_puts(result)) == 1
        changed = full.seed(source, "changed", 10, 1024, selected); next_root = full.extend_same_tree(source, changed)
        expected_next = {**expected, changed.hex(): (10, 1024), next_root.hex(): (10, 1024)}
        next_state = work / "next-state"
        client.prepare("next-prepare", source, next_root.hex(), next_state, "main", selected.hex(), "next")
        result = client.run("changed-push", "push", "--state", next_state)
        delta = plan(next_state)["packs"]
        added = [row for pack in delta for row in inventory((next_state / "data/packs" / pack["sha256"]).read_bytes())]
        assert len(added) == 6 and sum(row[3] for row in added) == 1452
        assert not ({(row[0], row[1]) for row in rows} & {(row[0], row[1]) for row in added})
        assert len(delta) == 1 and result["pack_body_sent"] == delta[0]["size"] and not pack_wire(result, "GET") and not pack_wire(result, "HEAD")
        shutil.rmtree(fetched / "data")
        changed_fetch = client.fetch("changed-fetch-native-reuse", work / "next-fetch", next_root.hex(), local, "main", selected.hex())
        reads = pack_wire(changed_fetch, "GET")
        assert len(reads) == 2 and all(row["key"].endswith(delta[0]["sha256"]) for row in reads)
        assert [row["range"] for row in reads] == [f"bytes={delta[0]['index_offset']}-{delta[0]['size']-1}", None]
        assert changed_fetch["pack_body_received"] == 2*delta[0]["size"]-delta[0]["index_offset"]
        verify(local, next_root, expected_next)
        # Same-tip cold reads exactly native catalog tails; warm reads none.
        shutil.rmtree(work / "pack-cache")
        for label in ("same-cold", "same-warm"):
            saved = work / label; client.prepare(label+"-prepare", source, next_root.hex(), saved, "main", next_root.hex(), label)
            result = client.run(label, "push", "--state", saved)
            assert not pack_wire(result, "PUT") and not pack_wire(result, "HEAD") and len(metadata_puts(result)) == 1
            catalog = json.loads(metadata.read_bytes())["packs"]; reads = pack_wire(result, "GET")
            assert len(reads) == (len(catalog) if label == "same-cold" else 0)
            assert all(row["range"] is not None and row["status"] == 206 for row in reads)
            if label == "same-cold": assert result["pack_body_received"] == sum(pack["size"]-pack["index_offset"] for pack in catalog.values())
        result = client.fetch("same-fetch-local-skip", work / "same-fetch", next_root.hex(), local, "main", next_root.hex())
        assert not pack_wire(result)
        before_wire = len(server.wire)
        with full.core_repo(local) as handle: core.repo_apply_tracking(handle, b"upstream", b"main", next_root, b"reviewed", None)
        assert len(server.wire) == before_wire and full.head(local, "reviewed") == next_root.hex() and full.head(local) == local_head.hex()
        # A valid unlisted pack appears before a fresh conditional PUT. Exactly
        # one HEAD follows created=false; created=true paths above read back none.
        conditional_root = full.seed(source, "conditional", 13, 1024, next_root)
        probe = work / "conditional-probe"; active = work / "conditional"
        client.prepare("conditional-probe-prepare", source, conditional_root.hex(), probe, "conditional", "absent", "conditional")
        client.run("conditional-probe-pause", "--piece-budget", "0", "push", "--state", probe, ok=False, status="paused")
        descriptor, = plan(probe)["packs"]; existing = store / descriptor["sha256"]
        shutil.copyfile(probe / "data/packs" / descriptor["sha256"], existing); original = existing.read_bytes()
        client.prepare("conditional-prepare", source, conditional_root.hex(), active, "conditional", "absent", "conditional")
        result = client.run("conditional-created-false", "push", "--state", active)
        assert len(pack_wire(result, "PUT")) == len(pack_wire(result, "HEAD")) == 1 and not pack_wire(result, "GET")
        assert existing.read_bytes() == original and len(metadata_puts(result)) == 1
        extra = full.seed(source, "extra", 11, 1024, next_root); lost_pack = work / "lost-pack"
        client.prepare("pack-prepare", source, extra.hex(), lost_pack, "pack-review", "absent", "pack")
        server.fault = "piece_ack"
        result = client.run("pack-ack-lost", "push", "--state", lost_pack, ok=False, status="outcome_unknown")
        assert not metadata_puts(result)
        saved = core.operation_load(lost_pack)
        try: lifecycle = core.operation_inspect(saved)
        finally: core.operation_close(saved)
        assert not lifecycle["acknowledged"] and not lifecycle["completed"]
        existing_keys = {row["key"] for row in pack_wire(result, "PUT")}
        result = client.run("pack-resumed", "resume", lost_pack)
        assert len(pack_wire(result, "HEAD")) == 1 and not [row for row in pack_wire(result) if row["method"] in ("GET", "PUT") and row["key"] in existing_keys]
        lost = work / "lost-final"; client.prepare("lost-prepare", source, next_root.hex(), lost, "lost-review", "absent", "lost")
        server.fault = "lost_ack"; client.run("lost-publication", "push", "--state", lost, ok=False, status="outcome_unknown")
        result = client.run("lost-lookup", "lookup", lost); assert not pack_wire(result)
        stale = work / "stale"; client.prepare("stale-prepare", source, next_root.hex(), stale, "main", selected.hex(), "stale")
        frozen = metadata.read_bytes(); result = client.run("stale-rejected", "push", "--state", stale, ok=False, status="invalid_state")
        assert metadata.read_bytes() == frozen and not pack_wire(result) and not metadata_puts(result)
        racing = work / "racing"; client.prepare("race-prepare", source, next_root.hex(), racing, "raced", "absent", "raced")
        before = json.loads(metadata.read_bytes()); before["heads"]["review"] = before["heads"]["main"]; metadata.write_bytes(encoded(before))
        server.fault = "unrelated"; result = client.run("unrelated-cas", "push", "--state", racing, ok=False, status="conflict")
        after = json.loads(metadata.read_bytes())
        assert after["receipts"] == before["receipts"] and after["heads"]["unrelated"] == before["heads"]["review"] and len(metadata_puts(result)) == 1
        foreign = full.seed(source, "foreign", 12, 1024); cold = work / "divergent"
        client.prepare("divergent-prepare", source, foreign.hex(), cold, "main", next_root.hex(), "foreign")
        result = client.run("divergent-rejected-before-payload", "push", "--state", cold, ok=False, status="invalid_state")
        assert not pack_wire(result) and not metadata_puts(result)
        # Historical lookup authenticates metadata before ANY captured-source
        # access, even when that original path exists but cannot be attached.
        original_source = work / "source"
        def historical(label):
            result = client.run(label, "lookup", state)
            assert result["output"] == selected.hex() and len(result["wire"]) == 1
            assert result["wire"][0]["method"] == "GET" and result["wire"][0]["key"].endswith("/metadata.json")
        full.seed(original_source, "replacement", 88, 1024)
        try: historical("historical-source-replaced")
        finally: shutil.rmtree(original_source)
        original_source.symlink_to(source, target_is_directory=True)
        try: historical("historical-source-symlinked")
        finally: original_source.unlink()
        source.rename(original_source); datafile = original_source / "data.mdb"; mode = datafile.stat().st_mode & 0o7777
        try:
            datafile.chmod(0)
            try:
                with datafile.open("rb"): pass
            except PermissionError: pass
            else: raise AssertionError("source permission fixture did not deny reads")
            historical("historical-source-unreadable")
        finally:
            datafile.chmod(mode); original_source.rename(source)
        shutil.rmtree(store); shutil.rmtree(source); shutil.rmtree(state / "data")
        frozen = metadata.read_bytes()
        for label, command in (("historical-lookup", ("lookup", state)), ("historical-retry", ("push", "--state", state))):
            result = client.run(label, *command)
            assert all(row["method"] == "GET" and row["key"].endswith("/metadata.json") for row in result["wire"])
        assert metadata.read_bytes() == frozen
        (work / "summary.json").write_text(json.dumps({"backend": "s3", "profile": "dml-cas-packed-v1", "first_frames": 45,
            "changed_frames": 51, "new_required_frame_bytes": 1452, "initial_packs": len(packs), "observations": client.results}, indent=2))
