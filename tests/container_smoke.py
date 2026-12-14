"""Exercise the application image through its container-local TCP listener."""

import contextlib
import hashlib
import os
from pathlib import Path
import socket
import sys
import time

from tcp_smoke import Buy, Expect, Frame, Login, QueryBook, QueryOwnOrders, accepted, open_type


def Prepare(directory):
    tokens = [os.urandom(32) for _ in range(3)]
    directory.joinpath("tokens").write_text("".join(f"{token.hex()}\n" for token in tokens))
    directory.joinpath("tokens").chmod(0o600)
    directory.joinpath("accounts").write_text("".join(
        f"{account} {role} {hashlib.sha256(token).hexdigest()}\n"
        for account, (role, token) in enumerate(zip(("admin", "trader", "trader"), tokens), 1)
    ))
    directory.joinpath("accounts").chmod(0o644)


def WaitForListener(port):
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=1):
                return
        except ConnectionRefusedError:
            time.sleep(0.1)
    raise RuntimeError("runtime image did not open its TCP listener")


def Verify(phase, token_file):
    tokens = [bytes.fromhex(line) for line in token_file.read_text().splitlines()]
    port = 9000
    WaitForListener(port)
    with contextlib.ExitStack() as stack:
        maker = Login(stack, port, 2, tokens[1])
        if phase == "before-crash":
            admin = Login(stack, port, 1, tokens[0])
            taker = Login(stack, port, 3, tokens[2])
            admin.sendall(Frame(open_type))
            Expect(admin, 1, accepted)
            maker.sendall(Buy(1))
            Expect(maker, 2, accepted, 1, 129)
            taker.sendall(Buy(1, quantity=1, side=2, mode=2))
            assert Expect(maker, 3, accepted, 1, 130)[-3:] == (90, 1, 0)
            assert Expect(taker, 3, accepted, 1, 130, 1)[-3:] == (90, 1, 1)
            assert QueryBook(maker) == ([(1, 1, 90, 2)], 2)
            print("Trade and remaining book confirmed in runtime image")
        elif phase == "after-crash":
            assert QueryBook(maker) == ([(1, 1, 90, 2)], 2)
            assert QueryOwnOrders(maker, 6) == [(1, 1, 1, 1, 90, 3, 2)]
            maker.sendall(Buy(1))
            Expect(maker, 7, 10, 1)
            print("WAL fulfilled restart, own order and duplicate checks")
        else:
            raise ValueError(f"unknown smoke phase: {phase}")


if __name__ == "__main__":
    phase, path = sys.argv[1:]
    if phase == "prepare":
        Prepare(Path(path))
    else:
        Verify(phase, Path(path))
