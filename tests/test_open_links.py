"""Tests for the desktop launcher and Roblox link routing."""
import importlib.machinery
import importlib.util
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
loader = importlib.machinery.SourceFileLoader("pbx_cli_test", str(ROOT / "pbx"))
spec = importlib.util.spec_from_loader(loader.name, loader)
pbx = importlib.util.module_from_spec(spec)
loader.exec_module(pbx)


class OpenLinkTests(unittest.TestCase):
    def test_navigation_not_a_join(self):
        self.assertEqual(pbx.parse_join_url("roblox://navigation/takeover?page=roblox-replay"), {})
        self.assertEqual(pbx.parse_join_url("robloxmobile://navigation/takeover?page=x"), {})

    def test_join_and_legacy(self):
        self.assertEqual(pbx.parse_join_url("roblox://experiences/start?placeId=1818")["PBX_JOIN_PLACE"], "1818")
        self.assertEqual(pbx.parse_join_url("roblox://placeId=1818")["PBX_JOIN_PLACE"], "1818")
        self.assertEqual(pbx.parse_join_url("https://www.roblox.com/games/start?placeId=1818")["PBX_JOIN_PLACE"], "1818")
        self.assertEqual(pbx.parse_join_url("roblox://experiences/start?placeId=1818&launchData=%252F")["PBX_JOIN_LAUNCH_DATA"], "%2F")

    def test_reject_invalid_links(self):
        for url in ("https://notroblox.com/games/start?placeId=1", "file:///etc/passwd",
                    "roblox://", "roblox://navigation/x\nroblox://navigation/y"):
            with self.subTest(url=url), self.assertRaises(SystemExit):
                pbx.parse_join_url(url)

    def test_no_url_opens_client(self):
        with patch.object(pbx, "step_run") as run:
            pbx.step_open([])
            run.assert_called_once_with([], probe=False)

    def test_cold_navigation_preserves_url(self):
        url = "roblox://navigation/takeover?page=roblox-replay"
        with patch.dict(os.environ, {}, clear=True), patch.object(pbx, "running_loader", return_value=False), patch.object(pbx, "step_run") as run:
            pbx.step_open([url])
            self.assertEqual(os.environ["PBX_OPEN_URL"], url)
            run.assert_called_once_with([], probe=False)

    def test_running_navigation_queues_complete_url(self):
        url = "roblox://navigation/takeover?page=roblox-replay"
        with tempfile.TemporaryDirectory() as d, patch.object(pbx, "running_loader", return_value=True), patch.object(pbx, "shot_base", return_value=Path(d) / "frame"):
            pbx.step_open([url])
            self.assertEqual((Path(d) / "frame.join").read_text(), url + "\n")


if __name__ == "__main__":
    unittest.main()
