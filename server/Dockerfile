FROM rust:1.99.0-bookworm@sha256:114c7a4425406451c2866b6aafe69fe29b1b298832db1277d411ac73c82d04d6 AS build
WORKDIR /build
COPY Cargo.toml Cargo.lock ./
COPY src ./src
RUN --mount=type=cache,target=/usr/local/cargo/registry \
    --mount=type=cache,target=/build/target \
    cargo build --locked --release && cp target/release/lotus-server /lotus-server

FROM debian:bookworm-slim@sha256:e67eeead736ff7bbe258ef088bff683635c561b1fcfefad0806c1df4ab49ce0e
ARG LOTUS_REVISION=unknown
LABEL org.opencontainers.image.title="Lotus server" \
      org.opencontainers.image.version="0.1.0" \
      org.opencontainers.image.revision=$LOTUS_REVISION
COPY --from=build /lotus-server /usr/local/bin/lotus-server
RUN mkdir /data && chown 10001:10001 /data && chmod 0700 /data
USER 10001:10001
WORKDIR /data
ENV LOTUS_DATA_DIR=/data LOTUS_BIND_ADDRESS=0.0.0.0:8080
EXPOSE 8080
HEALTHCHECK --interval=5s --timeout=3s --start-period=15s --retries=12 CMD ["lotus-server", "health"]
ENTRYPOINT ["lotus-server"]
