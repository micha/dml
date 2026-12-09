"""Installed M4-only executable native/CAS tag smoke, not full Spike 2 acceptance."""
import argparse
from pathlib import Path
from tempfile import TemporaryDirectory

from run_adapter_tags import run


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--testnative-exe", type=Path, required=True)
    parser.add_argument("--testcas-exe", type=Path, required=True)
    args = parser.parse_args()
    count = 0
    with TemporaryDirectory(prefix="dml-m4-smoke-") as temporary:
        for backend, launcher in (("testnative", args.testnative_exe), ("testcas", args.testcas_exe)):
            work = Path(temporary).resolve() / backend
            work.mkdir()
            rows = run(work, backend, launcher.absolute(), smoke=True)["attempts"]
            for row in rows:
                expected = ("paused" if row["label"] in ("tag-paused", "fetch-paused") else
                            "invalid_state" if row["label"] == "same-tip-rejected" else "")
                assert row["status"] == expected and row["code"] == bool(expected), row
            final = rows[-1]
            assert final["label"] == "fetch-resume" and final["local"]["trackingTags"] == ["upstream/release=merge"]
            assert final["local"]["heads"] == ["release=base"] and final["local"]["tags"] == ["release=base"]
            assert final["remote"]["heads"] == ["release=base"] and final["remote"]["tags"] == ["release=merge"]
            assert final["local"]["objects"] == final["local"]["reachable"] == 15
            count += len(rows)
    print(f"M4-only executable native/CAS tag smoke passed ({count} attempts); not full Spike 2 acceptance")


if __name__ == "__main__":
    main()
