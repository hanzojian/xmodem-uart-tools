"""Run with python -m unittest discover -s cpp/tests -p test_wifi_sta_ap_stress.py."""

from collections import deque
from contextlib import redirect_stdout
import io
from pathlib import Path
import runpy
import sys
from types import SimpleNamespace
import unittest
from unittest.mock import patch


script = runpy.run_path(str(Path(__file__).resolve().parents[1] / "examples" / "wifi_sta_ap_stress.py"))
main = script["main"]
settings = main.__globals__

STA = b'AT+QSTAAPINFO="test-router","sta-test-secret"\r\n'
AP = b'AT+QSOFTAP="test-ap","ap-test-secret"\r\n'
STA_STOP = b"AT+QSTASTOP\r\n"
AP_STOP = b"AT+QSOFTAPSTOP\r\n"
OK = b"OK\r\n"
GOT_IP = b'+QSTASTAT: "GOT_IP"\r\n'
DISCONNECTED = b'+QSTASTAT: "WLAN_DISCONNECTED"\r\n'
AP_UP = b'+QAPSTAT: "AP_UP"\r\n'
AP_DOWN = b'+QAPSTAT: "AP_DOWN"\r\n'


class FakeSerial:
    def __init__(self, steps, stale=b""):
        self.steps = deque(steps)
        self.pending = deque([stale] if stale else [])
        self.closed = False
        self.writes = []

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.closed = True

    @property
    def in_waiting(self):
        if self.pending and isinstance(self.pending[0], bytes):
            return len(self.pending[0])
        return 0

    def reset_input_buffer(self):
        self.pending.clear()

    def write(self, payload):
        self.writes.append(payload)
        if not self.steps:
            raise AssertionError("unexpected extra command")
        expected, chunks = self.steps.popleft()
        if payload != expected:
            raise AssertionError("unexpected command order or payload")
        self.pending.extend(chunks)
        return len(payload)

    def read(self, count):
        if not self.pending:
            return b""
        chunk = self.pending.popleft()
        if isinstance(chunk, BaseException):
            raise chunk
        if len(chunk) > count:
            self.pending.appendleft(chunk[count:])
        return chunk[:count]


class WifiStaApStressTest(unittest.TestCase):
    def run_main(self, steps, *, loops=1, stale=b"", overrides=None):
        port = FakeSerial(steps, stale)
        serial = SimpleNamespace(Serial=lambda *_args, **_kwargs: port)
        config = dict(STA_SSID="test-router", STA_PASSWORD="sta-test-secret",
                      AP_SSID="test-ap", AP_PASSWORD="ap-test-secret", LOOPS=loops,
                      BETWEEN_CYCLES_SECONDS=0, STA_CONNECT_TIMEOUT=0.01)
        config.update(overrides or {})
        output = io.StringIO()
        with patch.dict(settings, config), patch.dict(sys.modules, serial=serial), redirect_stdout(output):
            result = main()
        self.assertFalse(port.steps, "not all scripted commands were sent")
        self.assertNotIn("sta-test-secret", output.getvalue())
        self.assertNotIn("ap-test-secret", output.getvalue())
        return result, output.getvalue(), port

    def test_two_cycles_with_reordered_and_fragmented_lines(self):
        cycle = [
            (STA, [STA, b"O", b"K\r", b"\n+QSTASTAT:\"GOT_", b'IP"\r\n']),
            (STA_STOP, [DISCONNECTED + OK]),
            (AP, [AP, AP_UP, OK]),
            (STA, [GOT_IP, OK]),
            (STA_STOP, [OK, DISCONNECTED]),
            (AP_STOP, [AP_DOWN + OK]),
        ]
        result, output, port = self.run_main(cycle * 2, loops=2)
        self.assertEqual(result, 0)
        self.assertIn("PASS: 2/2 cycles completed", output)
        self.assertTrue(port.closed)

    def test_missing_ack_ignores_stale_and_partial_ok(self):
        steps = [(STA, [GOT_IP, b"NOT OK\r\n", b"OK"]),
                 (STA_STOP, [OK]), (AP_STOP, [OK])]
        result, output, port = self.run_main(steps, stale=OK)
        self.assertEqual(result, 1)
        self.assertIn("waiting for OK", output)
        self.assertTrue(port.closed)

    def test_missing_got_ip_reports_urc(self):
        steps = [(STA, [OK, b'+QSTASTAT: "WLAN_CONNECTED"\r\n']),
                 (STA_STOP, [OK]), (AP_STOP, [OK])]
        result, output, _ = self.run_main(steps)
        self.assertEqual(result, 1)
        self.assertIn('waiting for +QSTASTAT: "GOT_IP"', output)

    def test_error_fails_fast_and_cleanup_attempts_both_stops(self):
        steps = [(STA, [STA, b"+CME ERROR: sta-test-secret\r\n"]),
                 (STA_STOP, [b"ERROR\r\n"]), (AP_STOP, [OK])]
        result, output, port = self.run_main(steps, loops=2)
        self.assertEqual(result, 1)
        self.assertIn("Cycle 1/2: Connect STA: firmware returned an AT error", output)
        self.assertIn("Cleanup warning: cleanup STA stop", output)
        self.assertTrue(port.closed)

    def test_ap_down_during_reconnect_fails_regression(self):
        steps = [(STA, [GOT_IP + OK]), (STA_STOP, [DISCONNECTED + OK]),
                 (AP, [AP_UP + OK]), (STA, [GOT_IP + OK + AP_DOWN]),
                 (STA_STOP, [OK]), (AP_STOP, [OK])]
        result, output, _ = self.run_main(steps)
        self.assertEqual(result, 1)
        self.assertIn('Reconnect STA with SoftAP on: unexpected +QAPSTAT: "AP_DOWN"', output)

    def test_interrupt_stops_both_and_closes_port(self):
        steps = [(STA, [KeyboardInterrupt()]), (STA_STOP, [OK]), (AP_STOP, [OK])]
        result, output, port = self.run_main(steps)
        self.assertEqual(result, 130)
        self.assertIn("Interrupted", output)
        self.assertTrue(port.closed)

    def test_serial_error_does_not_log_transport_details(self):
        steps = [(STA, [OSError("sta-test-secret")]), (STA_STOP, [OK]), (AP_STOP, [OK])]
        result, output, port = self.run_main(steps)
        self.assertEqual(result, 1)
        self.assertIn("serial I/O failed", output)
        self.assertTrue(port.closed)

    def test_placeholder_settings_do_not_open_port(self):
        result, output, port = self.run_main([], overrides={"STA_SSID": "YOUR_STA_SSID"})
        self.assertEqual(result, 1)
        self.assertIn("Edit STA_SSID", output)
        self.assertFalse(port.closed)


if __name__ == "__main__":
    unittest.main()
