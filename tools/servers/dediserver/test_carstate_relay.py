"""The carstate relay on the dedicated server, over a real socket.

  * a peer gets the OWNER's carstate frame as it was sent: the owner's own sim
    frame in the header and only the owner's row. The interpolation timeline and
    MP_HIT.targetFrame are both keyed on that frame, so a server clock in its
    place made every car-to-car contact "stale" on the target (no collisions);
  * the sender does not get its own frame back;
  * a frame with a row naming another player is not relayed (as the game host);
  * an optional wheel_angle tail after the 61-byte rows is kept on the wire
    (slicing it off would leave remote cars with straight front wheels).

The server's serve() runs on one end of a socketpair; no ports, no game.
"""
import os
import struct
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
sys.path.insert(0, os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, HERE)

import mp_test as m             # noqa: E402
from test_round import connect, frames_until, server_for, recv_env  # noqa: E402

fails = 0


def check(name, ok, detail=""):
    global fails
    print("[%s] %s%s" % ("PASS" if ok else "FAIL", name, (" -- " + str(detail)) if detail else ""))
    fails += 0 if ok else 1


def row(pid, x):
    return m.CARSTATE_ENTRY.pack(pid, 1, 0, 9, 0xFF, 0, 0, 0, 4096, x, 0, 1000,
                                 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF, 0, 2, 0, 0)


def next_carstate(sock, limit=40):
    for _ in range(limit):
        f = recv_env(sock)
        if f is None:
            return None
        if f[1] == m.TAG["carstate"]:
            return f[2]
    return None


def main():
    tmp = tempfile.mkdtemp()
    server = server_for(tmp)
    try:
        alice, _ta = connect(server, "Alice")
        frames_until(alice, m.TAG["round"])
        bob, _tb = connect(server, "Bob")
        frames_until(bob, m.TAG["round"])
        frames_until(alice, m.TAG["round"])
        ids = sorted(c["id"] for c in server.clients.values())
        a_id, b_id = ids[0], ids[1]

        # Bob drives: his frame 777 must reach Alice as frame 777, his row only
        frame = m.CARSTATE.pack(777, 1, 0, 0, 0) + row(b_id, 5000)
        m.send_frame(bob, m.TAG["carstate"], frame)
        got = next_carstate(alice)
        check("a peer gets the owner's carstate verbatim (its own frame number)",
              got == frame, None if got is None else m.CARSTATE.unpack_from(got, 0))

        # Alice drives too: Bob gets HER frame only, not a union restamped by the server
        frame_a = m.CARSTATE.pack(31, 1, 0, 0, 0) + row(a_id, 9000)
        m.send_frame(alice, m.TAG["carstate"], frame_a)
        got = next_carstate(bob)
        check("the other way round, too (no server clock, no rows of others)",
              got == frame_a, None if got is None else m.CARSTATE.unpack_from(got, 0))

        # a forged row (Bob naming Alice) is kept from everyone, then a real one passes
        m.send_frame(bob, m.TAG["carstate"], m.CARSTATE.pack(778, 1, 0, 0, 0) + row(a_id, 1))
        real = m.CARSTATE.pack(779, 1, 0, 0, 0) + row(b_id, 5100)
        m.send_frame(bob, m.TAG["carstate"], real)
        got = next_carstate(alice)
        check("a forged row is not relayed; the next real frame is", got == real,
              None if got is None else m.CARSTATE.unpack_from(got, 0))
        check("the server still keeps the latest row for the roster",
              server.cars.get(b_id) == row(b_id, 5100))

        # optional wheel_angle tail must ride through verbatim (not sliced off
        # after the 61-byte rows -- that left remotes with straight wheels)
        wheeled = m.CARSTATE.pack(780, 1, 0, 0, 0) + row(b_id, 5200) + struct.pack("<h", 320)
        m.send_frame(bob, m.TAG["carstate"], wheeled)
        got = next_carstate(alice)
        check("a peer gets the owner's wheel_angle tail verbatim",
              got == wheeled,
              None if got is None else (len(got), m.CARSTATE.unpack_from(got, 0)))
        check("the stored row is still the 61-byte entry, not the tail",
              server.cars.get(b_id) == row(b_id, 5200))
    finally:
        server.stop.set()

    print("\n%d failure(s)" % fails)
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
