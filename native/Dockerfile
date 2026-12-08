FROM debian:bookworm-slim
RUN apt-get update && apt-get install -y --no-install-recommends make gcc-mingw-w64-i686 \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
ENTRYPOINT ["make"]
