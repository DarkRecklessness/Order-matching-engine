"""Check SR-05 admission, isolation and replay on the real TCP server."""

import contextlib
import hashlib
from itertools import product
import os
import random
import socket
from pathlib import Path
import struct
import sys
import tempfile

from tcp_smoke import (
    Buy, Expect, Frame, Login, QueryBook, QueryOwnOrders, Server,
    accepted, duplicate, new_order_type, open_type,
)


def CheckAdmissionAndReplay(executable, wal, accounts, tokens):
    with Server(executable, wal, accounts, 2) as (process, port), contextlib.ExitStack() as stack:
        admin = Login(stack, port, 1, tokens[0])
        trader = Login(stack, port, 2, tokens[1])
        peer = Login(stack, port, 3, tokens[2])

        admin.sendall(Frame(open_type, struct.pack("!QQ", 1, 110)))
        Expect(admin, 1, accepted)
        admin.sendall(Frame(8, struct.pack("!QQQI", 1, 110, 3, 10)))
        Expect(admin, 2, accepted)

        trader.sendall(Buy(1))
        Expect(trader, 3, accepted, 1, 129)
        peer.sendall(Buy(1, price=1))
        assert Expect(peer, 4, accepted, 1, 129)[3:] == (1, 3, 3)
        peer_orders = QueryOwnOrders(peer, 5)
        book = QueryBook(peer)

        invalid_orders = (
            Buy(2, price=0),
            Buy(2, quantity=0),
            Buy(2, price=(1 << 64) - 1),
            Buy(2, quantity=(1 << 64) - 1),
            Buy(2, instrument=2),
            Buy(2, side=0),
            Buy(2, mode=0),
        )
        for invalid in invalid_orders:
            trader.sendall(invalid)
            Expect(trader, 0, 2)  # InvalidMessage before sequencing

        # Separate accounts avoid depending on when the gateway releases a closed session.
        invalid_frames = (Buy(2)[:-1], Frame(99), Frame(new_order_type))
        for index, frame in enumerate(invalid_frames, start=3):
            sender = Login(stack, port, index + 1, tokens[index])
            sender.sendall(frame)
            if index == 3:
                sender.shutdown(socket.SHUT_WR)
            assert sender.recv(1) == b"", "invalid frame did not close the sender session"

        trader.sendall(Buy(2, price=111))
        Expect(trader, 7, 14, 2)  # PriceOutsideCorridor
        trader.sendall(Buy(2, quantity=4))
        Expect(trader, 8, 15, 2)  # QuantityLimit
        trader.sendall(Buy(1))
        Expect(trader, 9, duplicate, 1)

        assert QueryBook(peer) == book, "rejected requests changed the book"
        assert QueryOwnOrders(peer, 11) == peer_orders, "rejected requests changed peer orders"

        peer.sendall(Buy(2, price=110))
        Expect(peer, 12, accepted, 2, 129)
        final_orders = QueryOwnOrders(peer, 13)
        final_book = QueryBook(peer)
        assert [row[0] for row in final_orders] == [1, 2]
        assert final_book[1] == book[1] + 1
        process.kill()
        process.wait(timeout=3)

    with Server(executable, wal, accounts, 2) as (_, port), contextlib.ExitStack() as stack:
        peer = Login(stack, port, 3, tokens[2])
        assert QueryBook(peer) == final_book, "replay changed the public book"
        assert QueryOwnOrders(peer, 16) == final_orders, "replay changed peer orders or sequence"


def CheckOrderBoundariesAndReplay(executable, wal, accounts, tokens, cases):
    orders = []
    with Server(executable, wal, accounts, 2) as (process, port), contextlib.ExitStack() as stack:
        admin = Login(stack, port, 1, tokens[0])
        trader = Login(stack, port, 2, tokens[1])
        peer = Login(stack, port, 3, tokens[2])
        admin.sendall(Frame(open_type, struct.pack("!QQ", 1, 110)))
        Expect(admin, 1, accepted)
        admin.sendall(Frame(8, struct.pack("!QQQI", 1, 110, 3, 256)))
        Expect(admin, 2, accepted)

        sequence = 2
        for order_id, (price, quantity) in enumerate(cases, start=1):
            trader.sendall(Buy(order_id, price, quantity))
            if not (0 < price < 2**63 and 0 < quantity < 2**63):
                Expect(trader, 0, 2)
            else:
                sequence += 1
                if price > 110:
                    Expect(trader, sequence, 14, order_id)
                elif quantity > 3:
                    Expect(trader, sequence, 15, order_id)
                else:
                    Expect(trader, sequence, accepted, order_id, 129)
                    orders.append((len(orders) + 1, 1, price, quantity))

            expected_book = (sorted(orders, key=lambda row: (-row[2], row[0])), len(orders))
            assert QueryBook(peer) == expected_book, (price, quantity)
            sequence += 1
        sequence += 1
        final_orders = QueryOwnOrders(trader, sequence)
        assert len(final_orders) == len(orders)
        process.kill()
        process.wait(timeout=3)

    with Server(executable, wal, accounts, 2) as (_, port), contextlib.ExitStack() as stack:
        peer = Login(stack, port, 3, tokens[2])
        assert QueryBook(peer) == expected_book, "replay changed the price-time ordering"
        trader = Login(stack, port, 2, tokens[1])
        assert QueryOwnOrders(trader, sequence + 2) == final_orders, "replay changed trader orders"


def Main(executable):
    with tempfile.TemporaryDirectory() as root:
        wal = Path(root) / "commands.wal"
        accounts = Path(root) / "accounts"
        tokens = [os.urandom(32) for _ in range(6)]
        roles = ("admin",) + ("trader",) * 5
        accounts.write_text("".join(
            f"{account} {role} {hashlib.sha256(token).hexdigest()}\n"
            for account, (role, token) in enumerate(zip(roles, tokens), 1)
        ))
        CheckAdmissionAndReplay(executable, wal, accounts, tokens)
        boundary_cases = product((0, 1, 2, 109, 110, 111), (0, 1, 2, 3, 4))
        CheckOrderBoundariesAndReplay(executable, Path(root) / "boundaries.wal", accounts, tokens,
                                      boundary_cases)
        for seed in range(7305, 7309):
            randomizer = random.Random(seed)
            prices = (0, 1, 110, 111, 2**63 - 1, 2**63, 2**64 - 1)
            quantities = (0, 1, 3, 4, 2**63 - 1, 2**63, 2**64 - 1)
            cases = [
                (randomizer.choice((*prices, randomizer.randint(1, 110))),
                 randomizer.choice(quantities))
                for _ in range(192)
            ]
            CheckOrderBoundariesAndReplay(executable, Path(root) / f"orders-{seed}.wal", accounts,
                                          tokens, cases)


if __name__ == "__main__":
    Main(sys.argv[1])
