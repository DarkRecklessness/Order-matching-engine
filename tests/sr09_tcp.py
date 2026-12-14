"""Check login deadlines and subscriber isolation on the local TCP server."""

import contextlib
import hashlib
import os
from pathlib import Path
import select
import socket
import struct
import sys
import tempfile
import time

from tcp_smoke import (
    Buy, Expect, Frame, Login, QueryBook, ReadExact, ReadReport, Server,
    accepted, cancel_type, logged_in, login_failed, login_type, open_type,
)


def CheckLoginDeadline(executable, wal, accounts, tokens):
    with Server(executable, wal, accounts, 2) as (_, port), contextlib.ExitStack() as stack:
        started = time.monotonic()
        pending = [
            stack.enter_context(socket.create_connection(("127.0.0.1", port), timeout=2))
            for _ in range(4)
        ]
        trader = Login(stack, port, 2, tokens[1])
        assert QueryBook(trader) == ([], 0)
        assert not select.select(pending, [], [], 0)[0], "login deadline expired before peer login"

        deadline = started + 8
        for connection in pending:
            connection.settimeout(max(0.01, deadline - time.monotonic()))
            assert connection.recv(1) == b"", "idle connection was not closed"
        assert time.monotonic() - started >= 4.5, "idle connections closed before the login deadline"
        assert QueryBook(trader) == ([], 0), "idle connections interrupted the admitted trader"


def CheckRateLimit(executable, wal, accounts, tokens):
    with Server(executable, wal, accounts, 2) as (_, port), contextlib.ExitStack() as stack:
        admin = Login(stack, port, 1, tokens[0])
        peer = Login(stack, port, 3, tokens[2])
        admin.sendall(Frame(open_type))
        Expect(admin, 1, accepted)
        maker = Login(stack, port, 4, tokens[3])
        maker.sendall(Buy(1, side=2))
        Expect(maker, 2, accepted, 1, 129)
        sender = Login(stack, port, 2, tokens[1])

        # Fill one window with ordinary read-only requests. Read each batch before
        # sending the next to stay below the per-session output queue limit.
        own_orders = Frame(6)
        for start in range(3, 1026, 32):
            stop = min(start + 32, 1026)
            sender.sendall(own_orders * (stop - start))
            for sequence in range(start, stop):
                assert struct.unpack("!BBH", ReadExact(sender, 4)) == (1, 133, 21)
                body = struct.unpack("!QIBQ", ReadExact(sender, 21))
                assert body == (sequence, 0, accepted, 0)

        sender.sendall(Buy(1))
        Expect(sender, 0, 6, 1)  # RateLimited before sequencing
        peer.sendall(Buy(1))
        maker_fill = Expect(maker, 1026, accepted, 1, 130)
        peer_fill = Expect(peer, 1026, accepted, 1, 130, 1)
        assert maker_fill[-3:] == (90, 3, 0)
        assert peer_fill[-3:] == (90, 3, 1)

        for _ in range(3):
            sender.sendall(Buy(1))
            Expect(sender, 0, 6, 1)
        sender.sendall(Buy(1))
        assert sender.recv(1) == b"", "sender remained connected beyond its limit"
        assert QueryBook(peer) == ([], 2)


def CheckSlowSubscriber(executable, wal, accounts, tokens):
    with Server(executable, wal, accounts, 2) as (process, port), contextlib.ExitStack() as stack:
        admin = Login(stack, port, 1, tokens[0])
        trader = Login(stack, port, 2, tokens[1])
        healthy = Login(stack, port, 3, tokens[2])
        slow = Login(stack, port, 4, tokens[3])
        slow.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)

        admin.sendall(Frame(open_type))
        Expect(admin, 1, accepted)
        for order_id in range(1, 257):
            trader.sendall(Buy(order_id))
            Expect(trader, 2 * order_id, accepted, order_id, 129)
            slow.sendall(Buy(order_id))
            Expect(slow, 2 * order_id + 1, accepted, order_id, 129)
        initial = QueryBook(healthy, 11)
        assert QueryBook(slow, 11) == initial

        def CheckUpdate(expected_number):
            assert struct.unpack("!BBH", ReadExact(healthy, 4)) == (1, 136, 42)
            assert struct.unpack_from("!Q", ReadExact(healthy, 42)) == (expected_number,)

        def ReplaceOrder(order_id, event_number):
            trader.sendall(Frame(cancel_type, struct.pack("!Q", order_id - 256)))
            assert ReadReport(trader, 131)[1:4] == (0, accepted, order_id - 256)
            CheckUpdate(event_number)
            trader.sendall(Buy(order_id))
            assert ReadReport(trader, 129)[1:4] == (0, accepted, order_id)
            CheckUpdate(event_number + 1)

        event_number = initial[1] + 1
        # The slow trader remains subscribed and stops consuming replies to own-order queries.
        for order_id in range(257, 281):
            try:
                slow.sendall(Frame(6) * 32)
            except (BrokenPipeError, ConnectionResetError):
                pass
            ReplaceOrder(order_id, event_number)
            event_number += 2
            if select.select([process.stderr], [], [], 0.02)[0]:
                line = process.stderr.readline()
                assert "participant=4 role=trader reason=slow_client" in line, line
                break
        else:
            raise AssertionError("slow subscriber did not reach the output queue limit")

        # Reclaiming the same account confirms the server released the old socket.
        deadline = time.monotonic() + 2
        while time.monotonic() < deadline:
            with socket.create_connection(("127.0.0.1", port), timeout=2) as replacement:
                replacement.sendall(Frame(login_type, struct.pack("!Q", 4) + tokens[3]))
                status = ReadReport(replacement, 128)[2]
                if status == logged_in:
                    break
                assert status == login_failed
                time.sleep(0.01)
        else:
            raise AssertionError("slow subscriber session was not released")
        ReplaceOrder(order_id + 1, event_number)


def Main(executable, scenario):
    with tempfile.TemporaryDirectory() as root:
        wal = Path(root) / "commands.wal"
        accounts = Path(root) / "accounts"
        tokens = [os.urandom(32) for _ in range(4)]
        roles = ("admin", "trader", "observer", "observer")
        if scenario == "slow-subscriber":
            roles = ("admin", "trader", "observer", "trader")
        if scenario == "rate-limit":
            roles = ("admin", "trader", "trader", "trader")
        accounts.write_text("".join(
            f"{account} {role} {hashlib.sha256(token).hexdigest()}\n"
            for account, (role, token) in enumerate(zip(roles, tokens), 1)
        ))
        {
            "login-deadline": CheckLoginDeadline,
            "rate-limit": CheckRateLimit,
            "slow-subscriber": CheckSlowSubscriber,
        }[scenario](
            executable, wal, accounts, tokens,
        )


if __name__ == "__main__":
    Main(sys.argv[1], sys.argv[2])
