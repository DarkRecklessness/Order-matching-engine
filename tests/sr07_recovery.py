"""Compare complete live trading frames with an independent replay of the test WAL."""

import contextlib
import hashlib
import os
from pathlib import Path
import random
import select
import socket
import struct
import subprocess
import sys
import tempfile
import time
from collections import defaultdict

from tcp_smoke import Buy, Expect, Frame, Login, QueryBook, ReadExact, Server, accepted, open_type


def ReadFrame(connection):
    header = ReadExact(connection, 4)
    _, kind, size = struct.unpack("!BBH", header)
    return kind, header + ReadExact(connection, size)


def DrainCompleteFrames(connection):
    data = bytearray()
    try:
        while chunk := connection.recv(65536):
            data.extend(chunk)
    except ConnectionResetError:
        pass

    frames = []
    position = 0
    while position + 4 <= len(data):
        _, _, size = struct.unpack_from("!BBH", data, position)
        end = position + 4 + size
        if end > len(data):
            break
        frames.append(bytes(data[position:end]))
        position = end
    return frames


def CaptureCrash(executable, wal, accounts, tokens, delay):
    with Server(executable, wal, accounts, 2) as (process, port), contextlib.ExitStack() as stack:
        admin = Login(stack, port, 1, tokens[0])
        maker = Login(stack, port, 2, tokens[1])
        taker = Login(stack, port, 3, tokens[2])
        observer = Login(stack, port, 4, tokens[3])
        admin.sendall(Frame(open_type))
        _, opened = ReadFrame(admin)
        assert opened[1] == 128 and opened[16] == accepted
        assert QueryBook(observer, 11) == ([], 0)

        maker.sendall(Buy(1))
        _, placed = ReadFrame(maker)
        assert placed[1] == 129
        taker.sendall(Buy(1, quantity=1, side=2, mode=2))
        _, maker_fill = ReadFrame(maker)
        _, taker_fill = ReadFrame(taker)
        assert maker_fill[1] == taker_fill[1] == 130
        updates = [ReadFrame(observer)[1] for _ in range(2)]
        assert all(frame[1] == 136 for frame in updates)

        cancel = Frame(3, struct.pack("!Q", 1))
        maker.sendall(cancel + cancel)
        _, cancelled = ReadFrame(maker)
        _, rejected = ReadFrame(maker)
        assert cancelled[1] == 131 and rejected[1] == 128 and rejected[16] == 11
        updates.append(ReadFrame(observer)[1])
        admin.sendall(Frame(9, struct.pack("!Q", 5)))
        _, killed = ReadFrame(admin)
        assert killed[1] == 128 and killed[16] == accepted

        maker.sendall(b"".join(Buy(i) for i in range(2, 22)))
        taker.sendall(b"".join(Buy(i, quantity=1, side=2, mode=2) for i in range(2, 22)))
        time.sleep(delay)
        process.kill()
        process.wait(timeout=3)
        return {
            ("R", 1): [opened, killed, *DrainCompleteFrames(admin)],
            ("R", 2): [placed, maker_fill, cancelled, rejected, *DrainCompleteFrames(maker)],
            ("R", 3): [taker_fill, *DrainCompleteFrames(taker)],
            ("E", 0): [*updates, *DrainCompleteFrames(observer)],
        }


def Replay(evidence, wal):
    result = subprocess.run([evidence, str(wal)], capture_output=True, text=True, timeout=5)
    assert result.returncode == 0, result.stderr
    frames = defaultdict(list)
    metadata = {}
    last_sequence = 0
    for line in result.stdout.splitlines():
        kind, *fields = line.split()
        if kind == "L":
            last_sequence = int(fields[0])
        elif kind == "A":
            sequence, timestamp, actor, role = map(int, fields)
            assert timestamp > 0
            metadata[sequence] = (actor, role)
        else:
            recipient, encoded = fields
            frames[kind, int(recipient)].append(bytes.fromhex(encoded))
    return last_sequence, frames, metadata


def CheckCrash(executable, evidence, wal, accounts, tokens, delay):
    captured = CaptureCrash(executable, wal, accounts, tokens, delay)
    sequence, replayed, metadata = Replay(evidence, wal)
    for channel, actual in captured.items():
        assert actual == replayed[channel][:len(actual)], (channel, len(actual), delay)

    # Locate both trading commands by their sequence and durable actor/role.
    assert metadata[3] == (2, 1) and metadata[4] == (3, 1)
    assert metadata[1] == metadata[7] == (1, 2)
    accepted_before_crash = any(
        report[1] == 129 and int.from_bytes(report[17:25], "big") == 21
        for report in replayed["R", 2]
    )

    with Server(executable, wal, accounts, 2) as (_, port), contextlib.ExitStack() as stack:
        maker = Login(stack, port, 2, tokens[1])
        maker.sendall(Frame(7))
        snapshot = bytearray()
        while True:
            kind, frame = ReadFrame(maker)
            snapshot.extend(frame)
            if kind == 135:
                break
        assert snapshot == replayed["S", 1][0]

        retry = Buy(21)
        maker.sendall(retry)
        if accepted_before_crash:
            Expect(maker, sequence + 2, 10, 21)
        else:
            Expect(maker, sequence + 2, accepted, 21, 129)
        maker.sendall(retry)
        Expect(maker, sequence + 3, 10, 21)
    return accepted_before_crash


def CheckCorruptStartup(executable, wal, accounts):
    # WAL v2 starts with an eight-byte header and SHA-256 of the rules.
    contents = bytearray(wal.read_bytes())
    contents[40] ^= 1
    damaged = wal.with_suffix(".corrupt")
    damaged.write_bytes(contents)
    damaged.chmod(0o600)
    result = subprocess.run(
        [executable, "0", str(damaged), str(accounts), "2"],
        capture_output=True, text=True, timeout=3,
    )
    assert result.returncode == 1 and not result.stdout
    assert "invalid WAL record at sequence 1" in result.stderr, result.stderr


def CheckBeforeAppend(executable, paused_server, wal, accounts, tokens):
    with Server(paused_server, wal, accounts, 2) as (process, port), contextlib.ExitStack() as stack:
        admin = Login(stack, port, 1, tokens[0])
        maker = Login(stack, port, 2, tokens[1])
        admin.sendall(Frame(open_type))
        maker.sendall(Buy(1))
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            pid, status = os.waitpid(process.pid, os.WNOHANG | os.WUNTRACED)
            if pid:
                assert os.WIFSTOPPED(status), status
                break
            time.sleep(0.005)
        else:
            process.kill()
            raise AssertionError("test server did not stop before its first WAL append")
        try:
            assert not select.select([admin, maker], [], [], 0.02)[0]
        finally:
            process.kill()
            process.wait(timeout=3)

    with Server(executable, wal, accounts, 2) as (_, port), contextlib.ExitStack() as stack:
        admin = Login(stack, port, 1, tokens[0])
        admin.sendall(Frame(open_type))
        Expect(admin, 1, accepted)
        maker = Login(stack, port, 2, tokens[1])
        assert QueryBook(maker) == ([], 0)


def Main(executable, evidence, paused_server, trials):
    with tempfile.TemporaryDirectory() as root:
        work = Path(root)
        accounts = work / "accounts"
        tokens = [os.urandom(32) for _ in range(5)]
        roles = ("admin", "trader", "trader", "observer", "trader")
        accounts.write_text("".join(
            f"{account} {role} {hashlib.sha256(token).hexdigest()}\n"
            for account, (role, token) in enumerate(zip(roles, tokens), 1)
        ))
        CheckBeforeAppend(executable, paused_server, work / "paused.wal", accounts, tokens)
        randomizer = random.Random(7307)
        retained = 0
        for trial in range(trials):
            delay = 0 if trial == 0 else randomizer.uniform(0, 0.007)
            wal = work / f"crash-{trial}.wal"
            retained += CheckCrash(executable, evidence, wal, accounts, tokens, delay)
            if trial == 0:
                CheckCorruptStartup(executable, wal, accounts)
        print(f"Pre-append stop and {trials} crash/replay cycles (seed 7307) passed")
        print(f"Last submitted order retained: {retained}; absent: {trials - retained}")


if __name__ == "__main__":
    Main(*sys.argv[1:4], int(sys.argv[4]))
