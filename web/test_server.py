"""End-to-end test: starts web/server.py and calls it over HTTP."""
import http.client
import json
import os
import signal
import subprocess
import sys
import unittest
from pathlib import Path


class ServerTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.proc = subprocess.Popen([sys.executable, str(Path(__file__).with_name("server.py"))],
                                    env={**os.environ, "PORT": "0"}, stdout=subprocess.PIPE,
                                    stderr=subprocess.DEVNULL, text=True)
        cls.port = int(cls.proc.stdout.readline().split()[-1])

    @classmethod
    def tearDownClass(cls):
        cls.proc.send_signal(signal.SIGTERM)
        code = cls.proc.wait(timeout=10)
        cls.proc.stdout.close()
        assert code == 0, f"SIGTERM exit code {code}"

    def call(self, method, path, body=None):
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=10)
        conn.request(method, path, body)
        res = conn.getresponse()
        data = res.read()
        conn.close()
        return res.status, data

    def run_orders(self, text):
        status, data = self.call("POST", "/run", text)
        self.assertEqual(status, 200)
        return json.loads(data)

    def test_pages(self):
        self.assertEqual(self.call("GET", "/health")[0], 200)
        self.assertIn(b"<h1>matchbook", self.call("GET", "/")[1])
        self.assertEqual(self.call("GET", "/../src/main.c")[0], 404)

    def test_matches_and_starts_empty(self):
        orders = "L 1 S 101 5\nL 2 S 100 5\nL 3 B 101 8\nC 1\nP\n"
        for _ in range(2):  # a leftover book would reject DUP_ID
            self.assertEqual(self.run_orders(orders)["output"], ["T 2 3 100 5", "T 1 3 101 3", "BOOK 0 0 0 0"])

    def test_bad_input(self):
        r = self.run_orders("nope\n" * 100 + "C 9\n")
        self.assertEqual(r["output"], ["R 9 UNKNOWN_ID"])
        self.assertEqual(len(r["errors"]), 20)

    def test_body_limit(self):
        self.assertEqual(self.call("POST", "/run", "#" * (256 * 1024))[0], 200)
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=10)
        conn.putrequest("POST", "/run")
        conn.putheader("Content-Length", str(256 * 1024 + 1))
        conn.endheaders()
        self.assertEqual(conn.getresponse().status, 413)
        conn.close()


if __name__ == "__main__":
    unittest.main()
