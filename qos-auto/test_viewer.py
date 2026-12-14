"""Exercise the terminal viewer with recorded and synthetic events, offline."""
import json
from pathlib import Path
import subprocess
import tempfile
import unittest

HERE = Path(__file__).resolve().parent


class ViewerTest(unittest.TestCase):
    def snapshot(self, events, success=True):
        with tempfile.TemporaryDirectory() as work:
            log = Path(work) / "events.jsonl"
            log.write_text("".join(json.dumps(e) + "\n" for e in events))
            run = subprocess.run([HERE / "qos-term", "--snapshot", log],
                                 capture_output=True, text=True, timeout=5)
            self.assertEqual(run.returncode, 0 if success else 1, run.stderr)
            return run.stdout

    def test_recorded_session(self):
        log = HERE.parent / "verified" / "terminal.jsonl"
        run = subprocess.run([HERE / "qos-term", "--replay", log], check=True,
                             text=True, capture_output=True, timeout=5)
        self.assertIn("DONE", run.stdout)
        self.assertIn("Selected 2 Mbps", run.stdout)
        self.assertEqual(run.stdout.count("P/P"), 5)

    def test_comparison_limits(self):
        rates = [0, 1000000, 2000000, 3000000, 4000000]
        plan = dict(target_bps=rates, loss_limit_pct=1, p95_limit_ms=40)
        events = []
        for after in [False, True]:
            events.append(dict(type="profile", data=plan))
            for stage, rate in enumerate(rates):
                for attempt in range(3):
                    # 114 replies are enough. 113 are not.
                    missing = 6 + int(after) if stage == 1 and not attempt else 0
                    # Both send rates are within 5%, but they differ by 8%.
                    sent = rate * (1.04 if after else 0.96) if stage == 2 else rate
                    trial = dict(sent_bps=sent, received_bps=rate, loss_pct=0,
                                 rtt_ms=[None]*missing + [10+int(after)]*(40-missing))
                    events.append(dict(type="trial", stage=stage, data=trial))
        events.append(dict(type="done"))
        output = self.snapshot(events)
        self.assertIn("P/?", output)
        self.assertNotIn("nan", output.lower())
        rows = [line.split() for line in output.splitlines() if "%" in line]
        self.assertEqual(next(r for r in rows if r[0] == "50%")[4], "--")
        self.assertEqual(next(r for r in rows if r[0] == "75%")[4], "1.0000")

    def test_error_event(self):
        self.assertIn("ERROR", self.snapshot([dict(type="error")], success=False))


if __name__ == "__main__":
    unittest.main()
