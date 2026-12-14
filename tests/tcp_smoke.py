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
login_failed, accepted, duplicate, order_not_found = 7, 13, 10, 11


def Frame(kind, payload=b""):
    return struct.pack("!BBH", 1, kind, len(payload)) + payload


def Buy(order_id, price=90, quantity=3, instrument=1, side=1, mode=1):
    body = struct.pack("!QIBBQQ", order_id, instrument, side, mode, price, quantity)
    return Frame(new_order_type, body)


def ReadExact(connection, size):
    data = bytearray()
    while len(data) < size:
        part = connection.recv(size - len(data))
        if not part:
            raise AssertionError("connection closed before a complete reply")
        data.extend(part)
    return data


def ReadReport(connection, kind):
    formats = {128: "", 129: "QIBQQQ", 130: "QIBQQQQQB", 131: "QIBQQQQB"}
    layout = "!QIBQ" + formats[kind]
    size = struct.calcsize(layout)
    assert struct.unpack("!BBH", ReadExact(connection, 4)) == (1, kind, size)
    return struct.unpack(layout, ReadExact(connection, size))


def Expect(connection, sequence, status, order_id=0, kind=128, index=0):
    report = ReadReport(connection, kind)
    assert report[:4] == (sequence, index, status, order_id), report
    return report[4:]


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
        sequence, index, status, returned_id = ReadReport(connection, 129)[:4]
        assert (index, status, returned_id) == (0, accepted, order_id)
        sequences.append(sequence)
    assert sequences == sorted(sequences)
    return sequences


def QueryOwnOrders(connection, sequence):
    connection.sendall(Frame(6))
    rows = []
    while True:
        version, kind, size = struct.unpack("!BBH", ReadExact(connection, 4))
        assert version == 1 and (kind, size) in {(132, 58), (133, 21)}
        body = ReadExact(connection, size)
        seq, index, status, client_id = struct.unpack_from("!QIBQ", body)
        assert (seq, index, status) == (sequence, len(rows), accepted)
        if kind == 133:
            assert client_id == 0
            return rows
        rows.append((client_id, *struct.unpack_from("!QIBQQQ", body, 21)))


def QueryBook(connection, request=7):
    connection.sendall(Frame(request))
    rows = []
    while True:
        version, kind, size = struct.unpack("!BBH", ReadExact(connection, 4))
        assert version == 1 and (kind, size) in {(134, 25), (135, 8)}
        body = ReadExact(connection, size)
        if kind == 135:
            return rows, struct.unpack("!Q", body)[0]
        rows.append(struct.unpack("!QBQQ", body))


def CheckRuleChanges(executable, wal, accounts, tokens):
    limits = Frame(8, struct.pack("!QQQI", 100, 105, 3, 1))
    with Server(executable, wal, accounts, 2) as (process, port), contextlib.ExitStack() as stack:
        admin = Login(stack, port, 1, tokens[0])
        trader = Login(stack, port, 2, tokens[1])
        observer = Login(stack, port, 4, tokens[3])
        for client in (trader, observer):
            client.sendall(limits)
            Expect(client, 0, forbidden)
        admin.sendall(Frame(open_type, struct.pack("!QQ", 90, 110)))
        Expect(admin, 1, accepted)
        trader.sendall(Buy(1, 89, 8) + Buy(1, 90, 8))
        Expect(trader, 2, 14, 1)
        Expect(trader, 3, accepted, 1, 129)
        admin.sendall(Frame(8, struct.pack("!QQQI", 110, 90, 3, 1)) + limits)
        Expect(admin, 0, 2)  # InvalidMessage before sequencing
        Expect(admin, 4, accepted)
        trader.sendall(Buy(2, 90, 1) + Buy(2, 100, 4) + Buy(2, 100, 3))
        Expect(trader, 5, 14, 2)
        Expect(trader, 6, 15, 2)
        Expect(trader, 7, 12, 2)
        process.kill()
        process.wait(timeout=3)

    with Server(executable, wal, accounts, 1) as (_, port), contextlib.ExitStack() as stack:
        trader = Login(stack, port, 2, tokens[1])
        trader.sendall(Buy(2, 90, 1) + Buy(2, 100, 4) + Buy(2, 100, 3))
        Expect(trader, 8, 14, 2)
        Expect(trader, 9, 15, 2)
        Expect(trader, 10, 12, 2)
        trader.sendall(Frame(cancel_type, struct.pack("!Q", 1)) + Buy(2, 105, 3))
        assert Expect(trader, 11, accepted, 1, 131)[-2:] == (8, 0)
        Expect(trader, 12, accepted, 2, 129)


def CheckKillSwitch(executable, wal, accounts, tokens):
    kill = Frame(9, struct.pack("!Q", 2))
    unblock = Frame(10, struct.pack("!Q", 2))
    order = Frame(new_order_type, struct.pack("!QIBBQQ", 100, 1, 1, 1, 100, 8))
    with Server(executable, wal, accounts, 2) as (process, port), contextlib.ExitStack() as stack:
        admin = Login(stack, port, 1, tokens[0])
        alice = Login(stack, port, 2, tokens[1])
        bob = Login(stack, port, 3, tokens[2])
        observer = Login(stack, port, 4, tokens[3])
        for client in (alice, observer):
            client.sendall(kill + unblock)
            Expect(client, 0, forbidden)
            Expect(client, 0, forbidden)
        for invalid_target in (0, 1, 4, 99):
            admin.sendall(Frame(9, struct.pack("!Q", invalid_target)))
            Expect(admin, 0, 2)
        admin.sendall(Frame(open_type))
        Expect(admin, 1, accepted)
        for first in (1, 25, 49):
            SubmitBatch(alice, range(first, first + 24))
        SubmitBatch(bob, [1])
        admin.sendall(kill)
        Expect(admin, 75, accepted)
        for index in range(1, 73):
            assert Expect(alice, 75, accepted, index, 131, index)[-2:] == (8, 3)
        admin.sendall(kill)
        Expect(admin, 76, accepted)
        assert QueryOwnOrders(alice, 77) == []
        assert QueryBook(observer) == ([(73, 1, 100, 8)], 145)
        assert not select.select([bob], [], [], 0.05)[0]
        process.kill()
        process.wait(timeout=3)

    with Server(executable, wal, accounts, 1) as (_, port), contextlib.ExitStack() as stack:
        admin = Login(stack, port, 1, tokens[0])
        alice = Login(stack, port, 2, tokens[1])
        alice.sendall(order)
        Expect(alice, 79, 16, 100)
        admin.sendall(unblock + unblock)
        Expect(admin, 80, accepted)
        Expect(admin, 81, accepted)

    with Server(executable, wal, accounts, 1) as (_, port), contextlib.ExitStack() as stack:
        alice = Login(stack, port, 2, tokens[1])
        alice.sendall(order)
        Expect(alice, 82, accepted, 100, 129)


def CheckSubscription(executable, wal, accounts, tokens, workers):
    def Order(connection, order_id, side, quantity, mode=1):
        connection.sendall(Frame(new_order_type, struct.pack("!QIBBQQ", order_id, 1, side, mode, 100, quantity)))

    def Update(connection, expected):
        assert struct.unpack("!BBH", ReadExact(connection, 4)) == (1, 136, 42)
        actual = struct.unpack("!QBQBQQQ", ReadExact(connection, 42))
        assert actual == expected, (actual, expected)

    with Server(executable, wal, accounts, workers) as (process, port), contextlib.ExitStack() as stack:
        admin = Login(stack, port, 1, tokens[0])
        alice = Login(stack, port, 2, tokens[1])
        bob = Login(stack, port, 3, tokens[2])
        observer = Login(stack, port, 4, tokens[3])
        admin.sendall(Frame(11) + Frame(12))
        Expect(admin, 0, forbidden)
        Expect(admin, 0, forbidden)
        admin.sendall(Frame(open_type))
        assert ReadReport(admin, 128)[2] == accepted
        Order(alice, 1, 1, 8)
        ReadReport(alice, 129)
        assert QueryBook(observer, 11) == ([(1, 1, 100, 8)], 1)
        # A trader may subscribe too; private reports precede its public updates.
        assert QueryBook(bob, 11) == ([(1, 1, 100, 8)], 1)
        Order(bob, 1, 2, 3, 2)
        ReadReport(alice, 130)
        ReadReport(bob, 130)
        for client in (observer, bob):
            Update(client, (2, 2, 1, 1, 100, 5, 3))
        # Refresh subscription gives an atomic snapshot, without duplicate events.
        assert QueryBook(observer, 11) == ([(1, 1, 100, 5)], 2)
        alice.sendall(Frame(cancel_type, struct.pack("!Q", 1)))
        ReadReport(alice, 131)
        for client in (observer, bob):
            Update(client, (3, 3, 1, 1, 100, 0, 0))
        assert QueryBook(alice) == ([], 3)
        bob.sendall(Frame(12))
        assert ReadReport(bob, 128)[2] == accepted
        # Add, partial IOC with remainder, and empty IOC.
        Order(alice, 2, 1, 4)
        ReadReport(alice, 129)
        Update(observer, (4, 1, 3, 1, 100, 4, 0))
        Order(bob, 2, 2, 6, 2)
        ReadReport(alice, 130)
        ReadReport(bob, 130)
        ReadReport(bob, 131)
        Update(observer, (5, 2, 3, 1, 100, 0, 4))
        Order(bob, 3, 2, 1, 2)
        ReadReport(bob, 131)
        # Rejection and unmatched IOC do not consume public event numbers.
        alice.sendall(Frame(cancel_type, struct.pack("!Q", 99)))
        assert ReadReport(alice, 128)[2] == order_not_found
        Order(alice, 3, 1, 2)
        ReadReport(alice, 129)
        Update(observer, (6, 1, 6, 1, 100, 2, 0))
        admin.sendall(Frame(9, struct.pack("!Q", 2)))
        ReadReport(admin, 128)
        ReadReport(alice, 131)
        Update(observer, (7, 3, 6, 1, 100, 0, 0))
        Order(bob, 4, 1, 1)
        ReadReport(bob, 129)
        Update(observer, (8, 1, 7, 1, 100, 1, 0))
        admin.sendall(Frame(close_type))
        ReadReport(admin, 128)
        ReadReport(bob, 131)
        Update(observer, (9, 3, 7, 1, 100, 0, 0))
        assert not select.select([observer, alice, bob], [], [], 0.05)[0]
        process.kill()
        process.wait(timeout=3)
    with Server(executable, wal, accounts, workers) as (_, port), contextlib.ExitStack() as stack:
        admin = Login(stack, port, 1, tokens[0])
        bob = Login(stack, port, 3, tokens[2])
        observer = Login(stack, port, 4, tokens[3])
        admin.sendall(Frame(open_type))
        ReadReport(admin, 128)
        Order(bob, 5, 1, 2)
        ReadReport(bob, 129)
        assert not select.select([observer], [], [], 0.05)[0], "subscription survived restart"
        assert QueryBook(observer, 11) == ([(8, 1, 100, 2)], 10)
        # Subscribe/unsubscribe/subscribe in one TCP write preserves cutover order.
        observer.sendall(Frame(12) + Frame(11))
        ReadReport(observer, 128)
        assert struct.unpack("!BBH", ReadExact(observer, 4)) == (1, 134, 25)
        assert struct.unpack("!QBQQ", ReadExact(observer, 25)) == (8, 1, 100, 2)
        assert struct.unpack("!BBH", ReadExact(observer, 4)) == (1, 135, 8)
        assert struct.unpack("!Q", ReadExact(observer, 8)) == (10,)
        bob.sendall(Frame(cancel_type, struct.pack("!Q", 5)))
        ReadReport(bob, 131)
        Update(observer, (11, 3, 8, 1, 100, 0, 0))
        observer.shutdown(socket.SHUT_RDWR)
        observer.close()
        for _ in range(100):
            candidate = socket.create_connection(("127.0.0.1", port), timeout=2)
            candidate.sendall(Frame(login_type, struct.pack("!Q", 4) + tokens[3]))
            if ReadReport(candidate, 128)[2] == logged_in:
                observer = stack.enter_context(candidate)
                break
            candidate.close()
        else:
            raise AssertionError("old subscriber session was not released")
        Order(bob, 6, 1, 3)
        ReadReport(bob, 129)
        assert not select.select([observer], [], [], 0.05)[0], "subscription transferred to new socket"
        assert QueryBook(observer, 11) == ([(9, 1, 100, 3)], 12)


def CheckReportBursts(executable, wal, accounts, tokens):
    with Server(executable, wal, accounts, 1) as (_, port), contextlib.ExitStack() as stack:
        admin = Login(stack, port, 1, tokens[0])
        alice = Login(stack, port, 2, tokens[1])
        bob = Login(stack, port, 3, tokens[2])
        admin.sendall(Frame(open_type))
        Expect(admin, 1, accepted)
        for start, end in ((1, 25), (25, 49), (49, 66)):
            SubmitBatch(alice, range(start, end))
        bob.sendall(Frame(new_order_type, struct.pack("!QIBBQQ", 1, 1, 2, 2, 100, 65 * 8)))
        for index in range(65):
            Expect(alice, 67, accepted, index + 1, 130, 2 * index)
            Expect(bob, 67, accepted, 1, 130, 2 * index + 1)
        # Alternate owners in price-time order, defeating adjacent-only batching.
        for order_id in range(66, 131):
            SubmitBatch(alice, [order_id])
            SubmitBatch(bob, [order_id])
        admin.sendall(Frame(close_type))
        Expect(admin, 198, accepted)
        for index in range(65):
            Expect(alice, 198, accepted, index + 66, 131, 2 * index + 1)
            Expect(bob, 198, accepted, index + 66, 131, 2 * index + 2)
        assert QueryOwnOrders(alice, 199) == []
        assert QueryOwnOrders(bob, 200) == []
        observer = Login(stack, port, 4, tokens[3])
        assert QueryBook(observer, 11) == ([], 390)
        admin.sendall(Frame(open_type))
        ReadReport(admin, 128)
        for order_id in range(131, 196):
            SubmitBatch(alice, [order_id])
            assert struct.unpack("!BBH", ReadExact(observer, 4)) == (1, 136, 42)
            event = struct.unpack("!QBQBQQQ", ReadExact(observer, 42))
            assert event[0:2] == (order_id + 260, 1)
        bob.sendall(Frame(new_order_type, struct.pack("!QIBBQQ", 196, 1, 2, 2, 100, 65 * 8)))
        for index in range(65):
            ReadReport(alice, 130)
            ReadReport(bob, 130)
            assert struct.unpack("!BBH", ReadExact(observer, 4)) == (1, 136, 42)
            event = struct.unpack("!QBQBQQQ", ReadExact(observer, 42))
            assert event[0:2] == (456 + index, 2)
        assert QueryBook(observer) == ([], 520)


def CheckAdminAdmission(executable, wal, accounts):
    token = os.urandom(32)
    digest = hashlib.sha256(token).hexdigest()
    accounts.write_text("".join(
        f"{account} {role} {digest}\n"
        for account, role in enumerate(["admin", "admin"] + ["trader", "observer"] * 33, 1)
    ))
    with Server(executable, wal, accounts, 2) as (_, port), contextlib.ExitStack() as stack:
        ordinary = [Login(stack, port, account, token) for account in range(3, 67)]

        def TryLogin(account, credential=token):
            connection = socket.create_connection(("127.0.0.1", port), timeout=2)
            connection.sendall(Frame(login_type, struct.pack("!Q", account) + credential))
            return connection, ReadReport(connection, 128)[2]

        for account, credential in ((67, token), (68, token), (1, bytes(32))):
            connection, status = TryLogin(account, credential)
            with connection:
                assert status == login_failed

        admin = Login(stack, port, 1, token)
        Login(stack, port, 2, token)
        connection, status = TryLogin(1)
        with connection:
            assert status == login_failed
        admin.sendall(Frame(open_type))
        Expect(admin, 1, accepted)
        SubmitBatch(ordinary[0], [1])

        # An admin departure does not create a slot for a trader or observer.
        admin.close()
        connection, status = TryLogin(67)
        with connection:
            assert status == login_failed
        ordinary[-1].close()
        for _ in range(100):
            connection, status = TryLogin(67)
            if status == logged_in:
                stack.enter_context(connection)
                break
            connection.close()
        else:
            raise AssertionError("ordinary session slot was not released")
        connection, status = TryLogin(68)
        with connection:
            assert status == login_failed


def Main(executable):
    with tempfile.TemporaryDirectory() as root:
        wal, accounts = Path(root) / "commands.wal", Path(root) / "accounts"
        tokens = [os.urandom(32) for _ in range(4)]
        roles = ["admin", "trader", "trader", "observer"]
        accounts.write_text("".join(
            f"{account} {role} {hashlib.sha256(token).hexdigest()}\n"
            for account, (role, token) in enumerate(zip(roles, tokens), 1)
        ))
        order = Frame(new_order_type, struct.pack("!QIBBQQ", 42, 1, 1, 1, 100, 8))
        ioc = Frame(new_order_type, struct.pack("!QIBBQQ", 43, 1, 2, 2, 99, 3))
        cancel = Frame(cancel_type, struct.pack("!Q", 42))

        with Server(executable, wal, accounts, 2) as (process, port), contextlib.ExitStack() as stack:
            bad = stack.enter_context(socket.create_connection(("127.0.0.1", port), timeout=2))
            bad.sendall(Frame(11) + Frame(12))
            Expect(bad, 0, not_auth)
            Expect(bad, 0, not_auth)
            bad.sendall(Frame(7))
            Expect(bad, 0, not_auth)
            bad.sendall(Frame(6))
            Expect(bad, 0, not_auth)
            bad.sendall(order)
            Expect(bad, 0, not_auth)
            bad.sendall(Frame(login_type, struct.pack("!Q", 1) + bytes(32)))
            Expect(bad, 0, login_failed)
            assert bad.recv(1) == b""

            admin = Login(stack, port, 1, tokens[0])
            alice = Login(stack, port, 2, tokens[1])
            bob = Login(stack, port, 3, tokens[2])
            admin.sendall(Frame(6))
            Expect(admin, 0, forbidden)
            alice.sendall(Frame(open_type))
            Expect(alice, 0, forbidden)
            admin.sendall(order + cancel)
            Expect(admin, 0, forbidden, 42)
            Expect(admin, 0, forbidden, 42)
            admin.sendall(Frame(open_type))
            Expect(admin, 1, accepted)
            alice.sendall(Frame(close_type))
            Expect(alice, 0, forbidden)

            # One request split across writes.
            alice.sendall(order[:2])
            alice.sendall(order[2:])
            Expect(alice, 2, accepted, 42, 129)
            bob.sendall(ioc)
            assert Expect(alice, 3, accepted, 42, 130) == (1, 1, 1, 100, 8, 5, 100, 3, 0)
            assert Expect(bob, 3, accepted, 43, 130, 1) == (2, 1, 2, 99, 3, 0, 100, 3, 1)
            bob.sendall(cancel)
            Expect(bob, 4, order_not_found, 42)
            bob_order = Frame(new_order_type, struct.pack("!QIBBQQ", 44, 1, 1, 1, 100, 8))
            bob.sendall(bob_order)
            Expect(bob, 5, accepted, 44, 129)
            assert not select.select([alice, admin], [], [], 0.05)[0], "report leaked to another session"

            order_ids = range(100, 124)
            with ThreadPoolExecutor(max_workers=2) as clients:
                alice_batch = clients.submit(SubmitBatch, alice, order_ids)
                bob_batch = clients.submit(SubmitBatch, bob, order_ids)
                sequences = alice_batch.result() + bob_batch.result()
            last_sequence = 5 + len(order_ids) * 2
            assert sorted(sequences) == list(range(6, last_sequence + 1))

            # A complete response must fit even when there are more rows than the
            # 64 independently queued writes allowed for a slow client.
            for start in (124, 148):
                SubmitBatch(alice, range(start, start + 24))
                last_sequence += 24
            alice_rows = QueryOwnOrders(alice, last_sequence + 1)
            bob_rows = QueryOwnOrders(bob, last_sequence + 2)
            last_sequence += 2
            assert alice_rows[0] == (42, 1, 1, 1, 100, 8, 5)
            assert [row[0] for row in alice_rows[1:]] == list(range(100, 172))
            assert [row[0] for row in bob_rows] == [44, *order_ids]
            assert not ({row[1] for row in alice_rows} & {row[1] for row in bob_rows})

            observer = Login(stack, port, 4, tokens[3])
            observer.sendall(order + Frame(6))
            Expect(observer, 0, forbidden, 42)
            Expect(observer, 0, forbidden)
            book = QueryBook(observer)
            rows, event = book
            # All resting orders here are buys at 100; FIFO equals exchange ID order.
            expected = sorted((ex, side, price, remaining) for _, ex, _, side, price, _, remaining
                              in alice_rows + bob_rows)
            assert rows == expected and event == len(rows) + 1  # one partial execution
            assert QueryBook(alice) == book
            last_sequence += 2
            process.kill()
            process.wait(timeout=3)

        with Server(executable, wal, accounts, 1) as (_, port), contextlib.ExitStack() as stack:
            admin = Login(stack, port, 1, tokens[0])
            alice = Login(stack, port, 2, tokens[1])
            bob = Login(stack, port, 3, tokens[2])
            assert QueryBook(alice) == book
            last_sequence += 1
            assert QueryOwnOrders(alice, last_sequence + 1) == alice_rows
            last_sequence += 1
            alice.sendall(order)
            Expect(alice, last_sequence + 1, duplicate, 42)
            alice.sendall(cancel)
            assert Expect(alice, last_sequence + 2, accepted, 42, 131)[-2:] == (5, 0)
            bob.sendall(Frame(cancel_type, struct.pack("!Q", 44)))
            Expect(bob, last_sequence + 3, accepted, 44, 131)
            admin.sendall(Frame(close_type))
            Expect(admin, last_sequence + 4, accepted)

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
            assert QueryOwnOrders(alice, last_sequence + 5) == []
            admin.sendall(Frame(open_type))
            Expect(admin, last_sequence + 6, accepted)
            assert QueryBook(alice) == ([], event + len(rows))

        CheckKillSwitch(executable, Path(root) / "kill.wal", accounts, tokens)
        CheckRuleChanges(executable, Path(root) / "limits.wal", accounts, tokens)
        CheckReportBursts(executable, Path(root) / "bursts.wal", accounts, tokens)
        for workers in (1, 2, 4):
            CheckSubscription(executable, Path(root) / f"subscription-{workers}.wal", accounts, tokens, workers)
        CheckAdminAdmission(executable, Path(root) / "admission.wal", Path(root) / "admission-accounts")


if __name__ == "__main__":
    Main(sys.argv[1])
