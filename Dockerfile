FROM ubuntu:24.04@sha256:168a88cc61bdd95c8f871e3903d4e0a525e340c2b28a70dadd6d1503ecc7c391 AS base
RUN apt-get update \
    && apt-get upgrade -y --no-install-recommends \
    && rm -rf /var/lib/apt/lists/*

FROM base AS build
RUN apt-get update \
    && apt-get install -y --no-install-recommends ca-certificates cmake g++ git libssl-dev ninja-build python3 \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY CMakeLists.txt .
COPY include ./include
COPY src ./src
COPY tests ./tests
RUN cmake -S . -B /build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBUILD_TESTING=ON \
    && cmake --build /build --parallel 2

FROM base AS runtime
RUN apt-get update \
    && apt-get install -y --no-install-recommends libssl3t64 libstdc++6 \
    && rm -rf /var/lib/apt/lists/* \
    && install -d -o 10001 -g 10001 -m 0750 /var/lib/stakan \
    && install -d -m 0755 /run/stakan
COPY --from=build /build/ome_server /usr/local/bin/ome_server
WORKDIR /var/lib/stakan
USER 10001:10001
ENTRYPOINT ["/usr/local/bin/ome_server"]
CMD ["9000", "/var/lib/stakan/commands.wal", "/run/stakan/accounts", "2"]
