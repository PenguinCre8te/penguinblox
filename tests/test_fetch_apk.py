"""Manual APK selection must not silently keep a stale cache."""
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import fetch_apk


class FetchTests(unittest.TestCase):
    def test_newest_local_file_beats_cached_and_old_abi_file(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            old = root / "com.roblox.client_arm64-v8a.apk"
            new = root / "com.roblox.client.samsunggalaxy.apkm"
            old.write_bytes(b"old")
            new.write_bytes(b"new")
            os.utime(old, (1, 1))
            os.utime(new, (2, 2))
            with patch.dict(os.environ, {}, clear=True), patch.object(fetch_apk, "REPO_ROOT", root), \
                 patch.object(fetch_apk.cache, "get_latest", return_value={"sha256": "old"}), \
                 patch.object(fetch_apk.cache, "record_apk", return_value={"path": str(new)}) as record:
                self.assertEqual(fetch_apk.fetch({"runtime": {"abis": ["arm64-v8a"]}}), new)
                self.assertEqual(record.call_args.args[0], new)

    def test_missing_file_instructs_manual_download(self):
        with tempfile.TemporaryDirectory() as directory, patch.dict(os.environ, {}, clear=True), \
             patch.object(fetch_apk, "REPO_ROOT", Path(directory)), \
             patch.object(fetch_apk.cache, "get_latest", return_value=None):
            with self.assertRaisesRegex(SystemExit, "download.*manually"):
                fetch_apk.fetch({"runtime": {"abis": ["arm64-v8a"]}})


if __name__ == "__main__":
    unittest.main()
