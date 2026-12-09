"""Exact-inventory audit controls, independent of hosted runner timing."""
from copy import deepcopy
import unittest

from check_ci_inventory import partition, verify_results, verify_shards


class InventoryTests(unittest.TestCase):
    def test_complete_disjoint_partition_including_future_tests(self):
        for count in range(1, 17):
            inventory = [f"dml:test-{index}" for index in range(19)]
            slices = partition(inventory, count)
            flattened = [name for group in slices for name in group]
            self.assertCountEqual(flattened, inventory)
            self.assertEqual(len(set(flattened)), len(inventory))
            for selected in slices:
                verify_results(selected, [{"name": name, "result": "OK"} for name in reversed(selected)])

    def test_hosted_shard_union_requires_both_verified_matching_inventories(self):
        inventory = ["a", "b", "c"]
        slices = partition(inventory, 2)
        reports = [{"inventory": inventory, "partitions": slices, "slice": f"{number + 1}/2",
                    "verified": True, "expected": selected,
                    "results": [{"name": name, "result": "OK"} for name in selected]}
                   for number, selected in enumerate(slices)]
        self.assertEqual(verify_shards(reports), 3)
        bad = [[], reports[:1], reports * 2, [reports[0], reports[0]]]
        for key, value in (("verified", False), ("inventory", ["a", "b"]),
                           ("expected", ["a", "c"]), ("results", []), ("partitions", [["a"], ["b"]]),
                           ("results", [{"name": "b", "result": "SKIP"}])):
            changed = deepcopy(reports)
            changed[1][key] = value
            bad.append(changed)
        for changed in bad:
            with self.assertRaises(AssertionError):
                verify_shards(changed)

    def test_empty_duplicate_and_invalid_slice_reject(self):
        for inventory, count in (([], 1), (["x", "x"], 1), (["x"], 2), (["x"], 0), (["x"] * 17, 17)):
            with self.assertRaises(AssertionError):
                partition(inventory, count)

    def test_missing_extra_duplicate_failed_skipped_and_empty_logs_reject(self):
        for rows in ([], [{"name": "a", "result": "OK"}],
                     [{"name": "a", "result": "OK"}] * 2,
                     [{"name": "a", "result": "OK"}, {"name": "extra", "result": "OK"}],
                     [{"name": "a", "result": "OK"}, {"name": "b", "result": "FAIL"}],
                     [{"name": "a", "result": "OK"}, {"name": "b", "result": "SKIP"}]):
            with self.assertRaises(AssertionError):
                verify_results(["a", "b"], rows)


if __name__ == "__main__":
    unittest.main()
