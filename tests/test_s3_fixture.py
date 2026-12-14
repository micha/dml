"""Portable focused checks for the SDK-shaped, test-only S3 store."""
from hashlib import sha256
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest

from s3_fixture import BUCKET, METADATA, PREFIX, ServiceError, Store


class FlatStore(Store):
    def path(self, key):
        # Exercise overridden disk naming, as IncrementalStore does, rather
        # than letting fixture list/delete assume a physical S3 directory tree.
        return self.directory / sha256(key.encode("utf-8")).hexdigest()


class StoreTests(unittest.TestCase):
    def test_bounded_listing_includes_metadata_foreign_and_only_selected_prefix(self):
        with TemporaryDirectory() as temporary:
            store = FlatStore(Path(temporary) / "objects")
            for index in range(130):
                store.replace(PREFIX + "/pieces/" + f"{index:064x}", b"x")
            store.replace(METADATA, b"{}")
            foreign = PREFIX + "/pieces%2Fforeign"
            store.replace(foreign, b"foreign")
            store.replace(PREFIX + "-neighbor/keep", b"neighbor")
            first = store.list_objects_v2(Bucket=BUCKET, Prefix=PREFIX + "/", MaxKeys=128)
            self.assertEqual(first["KeyCount"], 128)
            self.assertTrue(first["IsTruncated"])
            second = store.list_objects_v2(Bucket=BUCKET, Prefix=PREFIX + "/", MaxKeys=128,
                                           ContinuationToken=first["NextContinuationToken"])
            self.assertEqual(second["KeyCount"], 4)
            self.assertFalse(second["IsTruncated"])
            self.assertNotIn("NextContinuationToken", second)
            rows = first["Contents"] + second["Contents"]
            self.assertEqual([row["Key"] for row in rows], sorted(row["Key"] for row in rows))
            self.assertIn({"Key": METADATA, "Size": 2}, rows)
            self.assertIn({"Key": foreign, "Size": 7}, rows)
            self.assertNotIn(PREFIX + "-neighbor/keep", [row["Key"] for row in rows])
            before = list(store.requests)
            for changes in ({"Bucket": "other-bucket"}, {"Prefix": PREFIX}, {"MaxKeys": 129},
                            {"MaxKeys": True}, {"ContinuationToken": "../escape"}):
                with self.assertRaises(ValueError):
                    store.list_objects_v2(**{"Bucket": BUCKET, "Prefix": PREFIX + "/", "MaxKeys": 128, **changes})
            self.assertEqual(store.requests, before)
            store.list_fault = "denied"
            with self.assertRaises(ServiceError) as error:
                store.list_objects_v2(Bucket=BUCKET, Prefix=PREFIX + "/", MaxKeys=1)
            self.assertEqual(error.exception.response["ResponseMetadata"]["HTTPStatusCode"], 403)

    def test_single_delete_refuses_metadata_foreign_and_preserves_denied_or_unknown_outcomes(self):
        with TemporaryDirectory() as temporary:
            store = FlatStore(Path(temporary) / "objects")
            key = PREFIX + "/packs/" + "a" * 64
            store.replace(key, b"orphan")
            store.replace(METADATA, b"{}")
            before = list(store.requests)
            for invalid in (METADATA, PREFIX + "/foreign", PREFIX + "/packs/" + "A" * 64,
                            PREFIX + "-neighbor/packs/" + "a" * 64,
                            PREFIX+"/pieces/"+"a"*64, PREFIX+"/manifests/"+"a"*64):
                with self.assertRaises(ValueError):
                    store.delete_object(Bucket=BUCKET, Key=invalid)
            self.assertEqual(store.requests, before)
            store.delete_fault = "denied"
            with self.assertRaises(ServiceError):
                store.delete_object(Bucket=BUCKET, Key=key)
            self.assertEqual(store.path(key).read_bytes(), b"orphan")
            store.delete_fault = "lost_ack"
            with self.assertRaises(ConnectionResetError):
                store.delete_object(Bucket=BUCKET, Key=key)
            self.assertFalse(store.path(key).exists())
            store.delete_fault = None
            self.assertEqual(store.delete_object(Bucket=BUCKET, Key=key)["ResponseMetadata"]["HTTPStatusCode"], 204)
            self.assertEqual(store.path(METADATA).read_bytes(), b"{}")
            self.assertEqual(store.requests, ["delete"] * 3)

    def test_explicit_inclusive_range_has_exact_206_extent(self):
        with TemporaryDirectory() as temporary:
            store = FlatStore(Path(temporary) / "objects")
            key = PREFIX+"/packs/"+"a"*64
            store.replace(key, b"abcdef")
            result = store.get_object(Bucket=BUCKET, Key=key, Range="bytes=1-3")
            self.assertEqual(result["Body"].read(), b"bcd")
            self.assertEqual(result["ContentLength"], 3)
            self.assertEqual(result["ContentRange"], "bytes 1-3/6")
            self.assertEqual(result["ResponseMetadata"]["HTTPStatusCode"], 206)
            with self.assertRaises(ServiceError):
                store.get_object(Bucket=BUCKET, Key=key, Range="bytes=0-6")
            with self.assertRaises(ValueError):
                store.get_object(Bucket=BUCKET, Key=key, Range="bytes=1-")

    def test_routine_metadata_read_does_not_list_or_delete(self):
        with TemporaryDirectory() as temporary:
            store = Store(Path(temporary) / "objects")
            store.replace(METADATA, b"{}")
            store.list_fault = store.delete_fault = "denied"
            result = store.get_object(Bucket=BUCKET, Key=METADATA)
            self.assertEqual(result["Body"].read(), b"{}")
            self.assertEqual(store.requests, ["meta_get"])


if __name__ == "__main__":
    unittest.main()
