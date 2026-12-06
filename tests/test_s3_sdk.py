"""Legacy S3 SDK diagnostics without an installed SDK or AWS requests."""

import sys
from types import ModuleType, SimpleNamespace
import unittest
from unittest.mock import patch

from daggerml import s3_transfer


REQUIREMENT = "boto3>=1.35.69,<2"
CAPABILITIES = {"IfMatch", "IfNoneMatch", "ChecksumSHA256"}


def sdk_modules(members):
    events = SimpleNamespace(register_first=lambda *_args: None)
    put = SimpleNamespace(input_shape=SimpleNamespace(members=members))
    model = SimpleNamespace(operation_model=lambda _name: put)
    client = SimpleNamespace(meta=SimpleNamespace(service_model=model, events=events))
    boto3 = ModuleType("boto3")
    boto3.client = lambda *_args, **_kwargs: client
    botocore = ModuleType("botocore")
    config = ModuleType("botocore.config")
    config.Config = lambda **kwargs: kwargs
    return {"boto3": boto3, "botocore": botocore, "botocore.config": config}, client


class LegacyS3SDKTests(unittest.TestCase):
    def assert_diagnostic(self, status):
        with self.assertRaises(s3_transfer.S3Error) as caught:
            s3_transfer._aws_client("us-east-1")
        self.assertEqual(caught.exception.status, status)
        diagnostic = str(caught.exception)
        self.assertEqual(diagnostic, f"S3 SDK (install {REQUIREMENT}): {status}")
        self.assertNotIn("daggerml[s3]", diagnostic)

    def test_missing_sdk_names_explicit_requirement(self):
        for missing in ("boto3", "botocore.config"):
            with self.subTest(missing=missing):
                modules, _ = sdk_modules(CAPABILITIES)
                modules[missing] = None
                with patch.dict(sys.modules, modules):
                    self.assert_diagnostic("sdk_unavailable")

    def test_incompatible_sdk_names_explicit_requirement(self):
        for missing in sorted(CAPABILITIES):
            with self.subTest(missing=missing):
                modules, _ = sdk_modules(CAPABILITIES - {missing})
                with patch.dict(sys.modules, modules):
                    self.assert_diagnostic("sdk_incompatible")

    def test_compatible_sdk_client_is_returned(self):
        modules, client = sdk_modules(CAPABILITIES)
        with patch.dict(sys.modules, modules):
            self.assertIs(s3_transfer._aws_client("us-east-1"), client)


if __name__ == "__main__":
    unittest.main(verbosity=2)
