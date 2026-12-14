"""Check search result conversion and saved profiles without network traffic."""
import json
from pathlib import Path
import subprocess
import tempfile
import unittest

QOS = Path(__file__).resolve().with_name("qos")


class PlanTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.work = Path(tmp.name)
        self.search = dict(
            local_host="192.0.2.1", remote_host="192.0.2.2", server_port=5201,
            streams=1, reverse=False, payload_bytes=1200, max_bitrate=8000000,
            max_loss=0.5, selected_target_bits_per_second=6000000,
            selected_median_received_bits_per_second=5990000,
            candidates=[dict(target_bits_per_second=6000000, verdict="PASS")],
        )

    def cli(self, *args, ok=True):
        result = subprocess.run([QOS, *args], cwd=self.work, text=True, capture_output=True)
        self.assertEqual(result.returncode, 0 if ok else 1, result.stderr)
        return result.stdout

    def convert(self, ok=True):
        (self.work / "search.json").write_text(json.dumps({"search": self.search}))
        self.cli("plan", "search.json", "--rtt-p95", "40", "--out", "plan.json", ok=ok)

    def test_profile_compatibility(self):
        self.convert()
        path = self.work / "plan.json"
        plan = json.loads(path.read_text())
        self.assertEqual(plan["schema"], "iperf-qos-plan-v1")
        self.assertEqual(plan["target_bps"], [0, 1500000, 3000000, 4500000, 6000000])
        self.assertEqual(plan["loss_limit_pct"], 0.5)
        self.assertEqual(plan["p95_limit_ms"], 40)
        self.assertEqual(plan["payload_bytes"], 1200)
        self.assertEqual(plan["server_ipv4"], self.search["remote_host"])
        self.assertEqual(plan["client_ipv4"], self.search["local_host"])
        self.search["max_loss"] = 2
        self.convert(ok=False)
        self.assertEqual(json.loads(path.read_text()), plan)
        stages = []
        for rate in plan["target_bps"]:
            trial = dict(sent_bps=rate, received_bps=rate, loss_pct=0, rtt_ms=[10]*40)
            stages.append(dict(target_bps=rate, trials=[trial]*3))
        profile = dict(schema="iperf-qos-profile-v1", plan=plan, stages=stages)
        (self.work / "profile.json").write_text(json.dumps(profile))
        self.assertIn("Comparable loaded stages: 4 of 4",
                      self.cli("compare", "profile.json", "profile.json"))
        self.cli("plot", "profile.json", "profile.json", "--out", "plot.svg")
        self.assertIn("<svg", (self.work / "plot.svg").read_text())

    def test_reject_incompatible_results(self):
        for key, value in [
            ("selected_target_bits_per_second", None),
            ("selected_target_bits_per_second", 3000000),
            ("candidates", [dict(target_bits_per_second=6000000, verdict="HOLD")]),
            ("reverse", True), ("server_port", 5203), ("streams", 2),
            ("payload_bytes", 1400), ("payload_bytes", 1199),
            ("max_loss", 110), ("local_host", "::1"),
        ]:
            with self.subTest(key=key):
                old = self.search[key]
                self.search[key] = value
                self.convert(ok=False)
                self.assertFalse((self.work / "plan.json").exists())
                self.search[key] = old
        del self.search["remote_host"]
        self.convert(ok=False)

    def test_removed_command(self):
        self.assertNotIn("qos scan", self.cli("--help"))
        self.cli("scan", "--help", ok=False)


if __name__ == "__main__":
    unittest.main()
