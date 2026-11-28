# bros35-server in a container (server/cloud/DEPLOY.md): built from this repository's source, run as its own user
# with the players' recorded runs in /data. Build context: the repository's root (server/ and runtime/net/nexwire.*).
FROM debian:12-slim AS build
RUN apt-get update && apt-get install -y --no-install-recommends gcc libc6-dev && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY server/ server/
COPY runtime/net/nexwire.c runtime/net/nexwire.h runtime/net/
RUN gcc -O2 -std=gnu11 -Wall -Wextra -DNEXWIRE_CODEC_ONLY server/*.c runtime/net/nexwire.c -o /bros35-server \
        -lpthread -lm \
    && /bros35-server --selftest

FROM debian:12-slim
RUN useradd --system --uid 10035 --home-dir /data --shell /usr/sbin/nologin bros35 \
    && install -d -o bros35 -g bros35 /data /data/ghosts
COPY --from=build /bros35-server /usr/local/bin/bros35-server
USER bros35
VOLUME /data
# (the log goes to Docker's: docker logs bros35)
ENTRYPOINT ["/usr/local/bin/bros35-server", "--no-log-files", "--ghosts", "/data/ghosts"]
# a lobby's wait for players whose game doesn't send its own (Settings > Gameplay > Online > Wait for players)
CMD ["--lobby-wait", "60"]
