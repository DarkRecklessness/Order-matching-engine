"""Narrate and verify the trading, authorization and recovery demo on loopback."""

import contextlib
import hashlib
import os
from pathlib import Path
import struct
import sys
import tempfile

from tcp_smoke import (
    Buy, Expect, Frame, Login, QueryBook, QueryOwnOrders, ReadExact, Server,
    accepted, cancel_type, open_type, order_not_found,
)


def Say(actor, message):
    print(f"[{actor}] {message}", flush=True)


def BookUpdate(observer):
    assert struct.unpack("!BBH", ReadExact(observer, 4)) == (1, 136, 42)
    return struct.unpack("!QBQBQQQ", ReadExact(observer, 42))


def Demo(executable):
    with tempfile.TemporaryDirectory() as work:
        accounts = Path(work) / "accounts"
        wal = Path(work) / "commands.wal"
        people = (("Админ", "admin"), ("Алиса", "trader"),
                  ("Борис", "trader"), ("Наблюдатель", "observer"))
        tokens = [os.urandom(32) for _ in people]
        accounts.write_text("".join(
            f"{account} {role} {hashlib.sha256(token).hexdigest()}\n"
            for account, ((_, role), token) in enumerate(zip(people, tokens), 1)
        ))

        with Server(executable, wal, accounts, 2) as (process, port), contextlib.ExitStack() as stack:
            Say("Сервер", f"ome_server слушает 127.0.0.1:{port}; WAL временный")
            clients = []
            for account, ((name, role), token) in enumerate(zip(people, tokens), 1):
                clients.append(Login(stack, port, account, token))
                Say(name, f"LOGIN → LoggedIn ({role})")
            admin, alice, boris, observer = clients

            admin.sendall(Frame(open_type))
            Expect(admin, 1, accepted)
            Say("Админ", "OPEN_TRADING → Accepted, sequence=1")

            rows, event = QueryBook(observer, 11)
            assert (rows, event) == ([], 0)
            Say("Наблюдатель", f"SUBSCRIBE_BOOK → пустой стакан, last_event={event}")

            alice.sendall(Buy(42, price=100, quantity=8, side=2))
            resting = Expect(alice, 3, accepted, 42, 129)
            assert resting == (1, 1, 2, 100, 8, 8)
            Say("Алиса", f"LIMIT SELL 8 @ 100 → ORDER_ACCEPTED, биржевой ID={resting[0]}")
            add = BookUpdate(observer)
            assert add == (1, 1, 1, 2, 100, 8, 0)
            Say("Наблюдатель", f"ADD #{add[2]}: продажа {add[5]} @ {add[4]}, событие {add[0]}")

            Say("Борис", "Отправляет IOC BUY 3 @ 101")
            boris.sendall(Buy(1, price=101, quantity=3, mode=2))
            maker = Expect(alice, 4, accepted, 42, 130)
            taker = Expect(boris, 4, accepted, 1, 130, 1)
            assert maker == (1, 1, 2, 100, 8, 5, 100, 3, 0)
            assert taker == (2, 1, 1, 101, 3, 0, 100, 3, 1)
            Say("Алиса", f"Приватный ORDER_EXECUTION: maker, исполнено {maker[7]} @ {maker[6]}, остаток {maker[5]}")
            Say("Борис", f"Приватный ORDER_EXECUTION: taker, исполнено {taker[7]} @ {taker[6]}, остаток {taker[5]}")
            execution = BookUpdate(observer)
            assert execution == (2, 2, 1, 2, 100, 5, 3)
            Say("Наблюдатель", f"EXECUTE #{execution[2]}: остаток {execution[5]}, событие {execution[0]}; ID владельца нет")

            for client_id, label, sequence in ((42, "чужой ID", 5), (99, "несуществующий ID", 6)):
                boris.sendall(Frame(cancel_type, struct.pack("!Q", client_id)))
                Expect(boris, sequence, order_not_found, client_id)
                Say("Борис", f"CANCEL {client_id} ({label}) → OrderNotFound")

            process.kill()
            assert process.wait(timeout=3) == -9
            Say("Сервер", "Процесс аварийно остановлен; запускаем новый с тем же WAL")

        with Server(executable, wal, accounts, 2) as (_, port), contextlib.ExitStack() as stack:
            observer = Login(stack, port, 4, tokens[3])
            rows, event = QueryBook(observer, 11)
            assert (rows, event) == ([(1, 2, 100, 5)], 2)
            Say("Наблюдатель", f"Новая подписка → продажа #{rows[0][0]}, остаток {rows[0][3]} @ {rows[0][2]}, last_event={event}")
            alice = Login(stack, port, 2, tokens[1])
            own = QueryOwnOrders(alice, 8)
            assert own == [(42, 1, 1, 2, 100, 8, 5)]
            Say("Алиса", f"LIST_OWN_ORDERS → своя заявка {own[0][0]}, остаток {own[0][-1]}")
    Say("Итог", "Сделка по пассивной цене, приватные отчёты, обезличенный стакан, отказ чужой отмены и replay: OK")


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit(f"Usage: {sys.argv[0]} <path-to-ome_server>")
    Demo(sys.argv[1])
