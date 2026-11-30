"""Host test of mods/wifisync/wifisync_dhcpc.c (built with -DWS_DHCPC_HOST).

A fake DHCP server on 127.0.0.1 answers DISCOVER with OFFER and REQUEST with
ACK (or NAK); the client must print the leased address, mask, router and lease.
"""
import shutil
import socket
import struct
import subprocess
import tempfile
import threading
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "mods/wifisync/wifisync_dhcpc.c"
CC = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")


def opts(pkt):
    out, o = {}, 240
    while o < len(pkt) and pkt[o] != 255:
        if pkt[o] == 0:
            o += 1
            continue
        out[pkt[o]] = pkt[o + 2:o + 2 + pkt[o + 1]]
        o += 2 + pkt[o + 1]
    return out


def reply(req, mtype, yiaddr="172.20.10.5"):
    p = bytearray(300)
    p[0], p[1], p[2] = 2, 1, 6
    p[4:8] = req[4:8]
    p[10] = req[10]
    p[16:20] = socket.inet_aton(yiaddr)
    p[28:34] = req[28:34]
    p[236:240] = struct.pack(">I", 0x63825363)
    o = 240
    for code, val in ((53, bytes([mtype])), (54, socket.inet_aton("172.20.10.1")),
                      (1, socket.inet_aton("255.255.255.240")), (3, socket.inet_aton("172.20.10.1")),
                      (51, struct.pack(">I", 85536))):
        p[o:o + 2 + len(val)] = bytes([code, len(val)]) + val
        o += 2 + len(val)
    p[o] = 255
    return bytes(p)


@unittest.skipUnless(CC, "no C compiler")
class DhcpcTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp()
        cls.bin = Path(cls.tmp) / "dhcpc"
        subprocess.run([CC, "-DWS_DHCPC_HOST", "-Wall", "-Wextra", "-Werror", "-o", str(cls.bin), str(SRC)], check=True)

    def run_with(self, nak=False, silent=False):
        srv = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        srv.bind(("127.0.0.1", 0))
        srv.settimeout(6)
        sport = srv.getsockname()[1]
        cport = sport + 1
        seen = []

        def serve():
            try:
                while True:
                    data, addr = srv.recvfrom(1500)
                    t = opts(data)[53][0]
                    seen.append((t, opts(data)))
                    if silent:
                        continue
                    if t == 1:
                        srv.sendto(reply(data, 2), ("127.0.0.1", cport))
                    elif t == 3:
                        srv.sendto(reply(data, 6 if nak else 5), ("127.0.0.1", cport))
            except (socket.timeout, OSError):
                pass

        th = threading.Thread(target=serve, daemon=True)
        th.start()
        env = {"DHCPC_SERVER_PORT": str(sport), "DHCPC_CLIENT_PORT": str(cport)}
        r = subprocess.run([str(self.bin), "wlan0", "3"], capture_output=True, text=True, env=env, timeout=20)
        srv.close()
        return r, seen

    def test_lease(self):
        r, seen = self.run_with()
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stdout.strip(), "ip=172.20.10.5 mask=255.255.255.240 router=172.20.10.1 lease=85536")
        self.assertEqual([s[0] for s in seen], [1, 3])
        self.assertEqual(seen[1][1][50], socket.inet_aton("172.20.10.5"))
        self.assertEqual(seen[1][1][54], socket.inet_aton("172.20.10.1"))

    def test_nak(self):
        r, _ = self.run_with(nak=True)
        self.assertEqual(r.returncode, 5)
        self.assertEqual(r.stdout, "")

    def test_no_server(self):
        r, seen = self.run_with(silent=True)
        self.assertEqual(r.returncode, 4)
        self.assertGreaterEqual(len(seen), 2)   # DISCOVER retried


if __name__ == "__main__":
    unittest.main()
