import contextlib
from concurrent.futures import ThreadPoolExecutor
import hashlib
import os
from pathlib import Path
import select
import socket
import struct
import subprocess
import sys
import tempfile


login_type, new_order_type, cancel_type, open_type, close_type = range(1, 6)
logged_in, not_auth, forbidden = 1, 3, 4
login_failed, mock_accepted, duplicate, order_not_found = 7, 8, 10, 11


def Frame(kind, payload=b""):
    return struct.pack("!BBH", 1, kind, len(payload)) + payload


def ReadExact(connection, size):
    data = bytearray()
    while len(data) < size:
        part = connection.recv(size - len(data))
        if not part:
            raise AssertionError("connection closed before a complete reply")
        data.extend(part)
    return data


def ReadReply(connection):
    assert struct.unpack("!BBH", ReadExact(connection, 4)) == (1, 128, 21)
    return struct.unpack("!QIBQ", ReadExact(connection, 21))


def Expect(connection, sequence, status, order_id=0):
    reply = ReadReply(connection)
    assert reply == (sequence, 0, status, order_id), reply


@contextlib.contextmanager
def Server(executable, wal, accounts, workers):
    with subprocess.Popen(
        [executable, "0", str(wal), str(accounts), str(workers)],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    ) as process:
        try:
            ready, _, _ = select.select([process.stdout], [], [], 5)
            assert ready, "server did not start"
            line = process.stdout.readline()
            assert "listening on 127.0.0.1:" in line, (line, process.poll())
            yield process, int(line.rsplit(":", 1)[1])
        finally:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
                    raise
            assert process.returncode in (0, -9), process.stderr.read()


def Login(stack, port, account, token):
    connection = stack.enter_context(socket.create_connection(("127.0.0.1", port), timeout=2))
    connection.sendall(Frame(login_type, struct.pack("!Q", account) + token))
    Expect(connection, 0, logged_in)
    return connection


def SubmitBatch(connection, order_ids):
    connection.sendall(b"".join(
        Frame(new_order_type, struct.pack("!QIBBQQ", order_id, 1, 1, 1, 100, 8))
        for order_id in order_ids
    ))
    sequences = []
    for order_id in order_ids:
        sequence, index, status, returned_id = ReadReply(connection)
        assert (index, status, returned_id) == (0, mock_accepted, order_id)
        sequences.append(sequence)
    assert sequences == sorted(sequences)
    return sequences


def Main(executable):
    with tempfile.TemporaryDirectory() as root:
        wal, accounts = Path(root) / "commands.wal", Path(root) / "accounts"
        tokens = [os.urandom(32) for _ in range(3)]
        roles = ["admin", "trader", "trader"]
        accounts.write_text("".join(
            f"{account} {role} {hashlib.sha256(token).hexdigest()}\n"
            for account, (role, token) in enumerate(zip(roles, tokens), 1)
        ))
        order = Frame(new_order_type, struct.pack("!QIBBQQ", 42, 1, 1, 1, 100, 8))
        ioc = Frame(new_order_type, struct.pack("!QIBBQQ", 43, 1, 2, 2, 100, 8))
        cancel = Frame(cancel_type, struct.pack("!Q", 42))

        with Server(executable, wal, accounts, 2) as (process, port), contextlib.ExitStack() as stack:
            bad = stack.enter_context(socket.create_connection(("127.0.0.1", port), timeout=2))
            bad.sendall(order)
            Expect(bad, 0, not_auth)
            bad.sendall(Frame(login_type, struct.pack("!Q", 1) + bytes(32)))
            Expect(bad, 0, login_failed)
            assert bad.recv(1) == b""

            admin = Login(stack, port, 1, tokens[0])
            alice = Login(stack, port, 2, tokens[1])
            bob = Login(stack, port, 3, tokens[2])
            alice.sendall(Frame(open_type))
            Expect(alice, 0, forbidden)
            admin.sendall(order + cancel)
            Expect(admin, 0, forbidden, 42)
            Expect(admin, 0, forbidden, 42)
            admin.sendall(Frame(open_type))
            Expect(admin, 1, mock_accepted)
            alice.sendall(Frame(close_type))
            Expect(alice, 0, forbidden)

            # One request split across writes, followed immediately by another request.
            alice.sendall(order[:2])
            alice.sendall(order[2:] + ioc)
            Expect(alice, 2, mock_accepted, 42)
            Expect(alice, 3, mock_accepted, 43)
            bob.sendall(cancel)
            Expect(bob, 4, order_not_found, 42)
            bob.sendall(order)
            Expect(bob, 5, mock_accepted, 42)
            assert not select.select([alice, admin], [], [], 0.05)[0], "report leaked to another session"

            order_ids = range(100, 124)
            with ThreadPoolExecutor(max_workers=2) as clients:
                alice_batch = clients.submit(SubmitBatch, alice, order_ids)
                bob_batch = clients.submit(SubmitBatch, bob, order_ids)
                sequences = alice_batch.result() + bob_batch.result()
            last_sequence = 5 + len(order_ids) * 2
            assert sorted(sequences) == list(range(6, last_sequence + 1))

            process.kill()
            process.wait(timeout=3)

        with Server(executable, wal, accounts, 1) as (_, port), contextlib.ExitStack() as stack:
            admin = Login(stack, port, 1, tokens[0])
            alice = Login(stack, port, 2, tokens[1])
            bob = Login(stack, port, 3, tokens[2])
            alice.sendall(order)
            Expect(alice, last_sequence + 1, duplicate, 42)
            alice.sendall(cancel)
            Expect(alice, last_sequence + 2, mock_accepted, 42)
            bob.sendall(cancel)
            Expect(bob, last_sequence + 3, mock_accepted, 42)
            admin.sendall(Frame(close_type))
            Expect(admin, last_sequence + 4, mock_accepted)

        with Server(executable, wal, accounts, 2) as (process, port), contextlib.ExitStack() as stack:
            for _ in range(16):
                pending = stack.enter_context(socket.create_connection(("127.0.0.1", port), timeout=2))
                pending.sendall(order)
                Expect(pending, 0, not_auth)

            alice = Login(stack, port, 2, tokens[1])
            alice.sendall(Frame(open_type))
            Expect(alice, 0, forbidden)
            ready, _, _ = select.select([process.stderr], [], [], 2)
            assert ready, "security log did not record the rejected command"
            assert "participant=2 role=trader command=4 reason=forbidden" in process.stderr.readline()

            admin = Login(stack, port, 1, tokens[0])
            admin.sendall(Frame(open_type))
            Expect(admin, last_sequence + 5, mock_accepted)


if __name__ == "__main__":
    Main(sys.argv[1])
