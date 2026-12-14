# Контейнерный стенд Stakan

Нужен Docker с Linux-контейнерами. [Dockerfile](../Dockerfile) собирает тестовый образ с компилятором и CTest и отдельный runtime-образ. Сервер работает от UID 10001, читает аккаунты из отдельного монтирования и сохраняет WAL в `/var/lib/stakan`.

## Сборка и проверки

Выполните из корня репозитория:

```bash
set -o pipefail
revision=$(git rev-parse HEAD)
docker build --target build --label "org.opencontainers.image.revision=$revision" --tag stakan-test .
docker build --label "org.opencontainers.image.revision=$revision" --tag stakan-runtime .

bash tests/container_ctest.sh stakan-test evidence/ctest.xml
bash tests/container_ctest.sh stakan-test evidence/tcp-security.xml '^tcp-security$'
docker image inspect stakan-test --format '{{.Id}} {{index .Config.Labels "org.opencontainers.image.revision"}}'
bash tests/container_smoke.sh stakan-runtime stakan-test | tee evidence/runtime-smoke.txt
```

- **CTest.** Первый запуск проверяет весь набор, второй — пять сценариев TCP. JUnit копируется из контейнера в `evidence/`. Ожидается, что все тесты пройдут. [Сценарий CTest](../tests/container_ctest.sh)
- **Runtime.** Сценарий создаёт тестовые аккаунты, проводит сделку, останавливает сервер и поднимает его на том же временном томе. Ожидаются восстановленный стакан и отказ на повторный ID заявки. В отчёте остаются ID образа и SHA коммита. [Сценарий runtime](../tests/container_smoke.sh)

Сервер слушает `127.0.0.1:9000` в сетевом пространстве контейнера. Клиент проверки использует то же пространство, порты на хосте не публикуются. После прогона сценарий удаляет временные контейнеры и тома.

[GitHub Actions](../.github/workflows/ctest.yml) сохраняет файлы как `ek3-evidence-<sha>`. [Проверенный прогон кандидата](https://github.com/DarkRecklessness/Order-matching-engine/actions/runs/49364250791) · [Проверки безопасности и отчёты](EK3-EVIDENCE.md)
