# SPDX-License-Identifier: GPL-2.0-or-later
"""A stand-in for irqbalance's command socket, as slow as the real one.

irqbalance listens with a backlog of 1 and services its socket only
between scans; after a ban list change it spends a whole interval in the
rescan. So a client waits up to an interval for a reply, and a second
client's connect() waits for the backlog. This does the same with a
shorter interval, and records every command it gets.
"""

import os
import socket
import threading
import time


class FakeIrqbalance:
    def __init__(self, interval=4.0):
        self.interval = interval
        self.commands = []
        self.pid = os.getpid()
        os.makedirs("/run/irqbalance", exist_ok=True)
        self.path = f"/run/irqbalance/irqbalance{self.pid}.sock"
        if os.path.exists(self.path):
            os.unlink(self.path)
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.bind(self.path)
        self.sock.listen(1)
        self.stop = False
        self.thread = threading.Thread(target=self._serve, daemon=True)
        self.thread.start()

    def _serve(self):
        while not self.stop:
            time.sleep(self.interval)  # a scan
            self.sock.settimeout(0.05)
            while True:
                try:
                    c, _ = self.sock.accept()
                except (socket.timeout, OSError):
                    break
                with c:
                    c.settimeout(1)
                    try:
                        data = c.recv(4096)
                    except OSError:
                        data = b""
                    if data:
                        self.commands.append(data.decode(errors="replace"))
                        # A ban list change costs irqbalance a rescan.
                        if data.startswith(b"settings cpus"):
                            time.sleep(self.interval)
                        try:
                            c.sendall(b"ok")
                        except OSError:
                            pass

    def close(self):
        self.stop = True
        self.sock.close()
