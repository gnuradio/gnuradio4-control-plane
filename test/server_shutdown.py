"""Run the actual server on a disposable loopback port, without external hardware."""

from http.client import HTTPConnection
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import sys
import tempfile
import time
import unittest
import urllib.request


def wait_for(process, predicate, timeout=10):
    until = time.monotonic() + timeout
    while process.poll() is None and time.monotonic() < until:
        try:
            if value := predicate():
                return value
        except OSError:
            pass
        time.sleep(0.01)
    raise AssertionError(f"server did not reach the expected state (exit {process.poll()})")


class Shutdown(unittest.TestCase):
    def setUp(self):
        directory = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.batch = directory / "batch"
        port = directory / "port"
        plugins = [sys.argv[2], os.getenv("GNURADIO4_PLUGIN_DIRECTORIES", "")]
        self.stderr = self.enterContext(tempfile.TemporaryFile())
        self.server = subprocess.Popen(
            [sys.argv[1]], stderr=self.stderr,
            env=dict(os.environ, GR4CP_PORT="0", GR4CP_PORT_FILE=str(port),
                     GNURADIO4_PLUGIN_DIRECTORIES=os.pathsep.join(plugins)),
        )
        self.addCleanup(self.reap)
        self.port = int(wait_for(self.server, lambda: port.read_text().strip(), timeout=30))
        wait_for(self.server, lambda: self.request("/healthz")["ok"], timeout=30)

    def reap(self):
        if self.server.poll() is None:
            self.server.kill()
        self.server.wait()
        self.stderr.seek(0)
        sys.stderr.buffer.write(self.stderr.read())

    def request(self, path, body=None):
        data = None if body is None else json.dumps(body).encode()
        req = urllib.request.Request(f"http://127.0.0.1:{self.port}{path}", data,
                                     {"Content-Type": "application/json"})
        with urllib.request.urlopen(req, timeout=3) as response:
            return json.load(response)

    def test_idle(self):
        self.server.terminate()
        self.assertEqual(self.server.wait(timeout=5), 0)

    def start_run(self):
        graph = f'''blocks:
  - id: "test::ShutdownSource"
    parameters:
      name: "source"
  - id: "test::ShutdownSink"
    parameters:
      name: "sink"
      path: "{self.batch}"
connections:
  - ["source", 0, "sink", 0]
'''
        session = self.request("/sessions", {"name": "shutdown", "grc": graph})
        self.session_path = f"/sessions/{session['id']}"
        self.request(self.session_path + "/start", {})
        count = wait_for(self.server, lambda: self.batch.with_suffix(".started").read_text())
        self.assertGreater(int(count), 0)
        return count

    def fail_run(self):
        self.start_run()
        self.batch.with_suffix(".fail").touch()
        wait_for(self.server, self.batch.with_suffix(".joined").exists)

    def test_failed_run(self):
        self.fail_run()
        self.server.terminate()
        self.assertEqual(self.server.wait(timeout=5), 1)

    def test_failed_run_after_list(self):
        self.fail_run()
        wait_for(self.server, lambda: self.request("/sessions")[0]["state"] == "error")
        self.server.terminate()
        self.assertEqual(self.server.wait(timeout=5), 1)

    def test_stop_in_progress(self):
        count = self.start_run()
        client = HTTPConnection("127.0.0.1", self.port, timeout=5)
        self.addCleanup(client.close)
        client.request("POST", self.session_path + "/stop", "{}", {"Content-Type": "application/json"})
        wait_for(self.server, self.batch.with_suffix(".stopping").exists)
        self.server.terminate()
        with client.getresponse() as response:
            self.assertEqual(response.status, 200)
            self.assertEqual(json.load(response)["state"], "stopped")
        self.assertEqual(self.server.wait(timeout=5), 0)
        self.assertEqual(self.batch.read_text(), count)

    def test_stalled_worker(self):
        self.batch.with_suffix(".stall").touch()
        self.start_run()
        started = time.monotonic()
        self.server.terminate()
        wait_for(self.server, self.batch.with_suffix(".stopping").exists)
        self.assertEqual(self.server.wait(timeout=20), 124)
        self.assertGreaterEqual(time.monotonic() - started, 14)
        self.stderr.seek(0)
        self.assertIn(b"shutdown timed out after 15 seconds", self.stderr.read())
        self.assertFalse(self.batch.exists())

    def test_active(self):
        # Make the response larger than a typical TCP send buffer even with a tiny block catalog.
        for _ in range(8):
            self.request("/sessions", {"name": "x" * (768 * 1024), "grc": "idle"})
        count = self.start_run()
        with socket.create_connection(("127.0.0.1", self.port), timeout=3) as slow:
            slow.sendall(b"GET /sessions HTTP/1.1\r\n")
            # Leave a subscriber stalled on a large response as well as an incomplete request.
            subscriber = self.enterContext(socket.socket())
            subscriber.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024)
            subscriber.settimeout(5)
            subscriber.connect(("127.0.0.1", self.port))
            subscriber.sendall(b"GET /sessions HTTP/1.1\r\nHost: localhost\r\n\r\n")
            self.assertEqual(subscriber.recv(1), b"H")
            self.server.send_signal(signal.SIGINT)
            wait_for(self.server, self.batch.with_suffix(".stopping").exists)
            self.assertEqual(slow.recv(1), b"")
            with self.assertRaises(OSError):
                socket.create_connection(("127.0.0.1", self.port), timeout=1).close()
            self.server.terminate()
            self.assertEqual(self.server.wait(timeout=5), 0)
        self.assertEqual(self.batch.read_text(), count)
        self.assertEqual(self.batch.with_suffix(".joined").read_text(), "stopped")


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]])
