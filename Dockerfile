FROM alpine:3.25 AS build

WORKDIR /build

RUN \
  apk --no-cache add \
    linux-headers \
    git \
    g++ \
    make \
    perl \
    pkgconf \
    libtool \
    ca-certificates \
    openssl-dev \
    zlib-dev \
    libsecp256k1-dev

COPY . .

RUN git submodule update --init

RUN make setup-golpe

RUN --mount=type=cache,target=/build/.cache \
    make -j4

# Outside connections to a container never come from its own localhost
RUN sed -i 's/^\( *\)bind = .*/\1bind = "0.0.0.0"/' bunker-relay.conf

FROM alpine:3.25

WORKDIR /app

RUN \
  apk --no-cache add \
    libstdc++ \
    libsecp256k1 \
    libssl3 \
    zlib \
  && rm -rf /var/cache/apk/*

RUN adduser -D -h /app -s /bin/sh bunker-relay && \
    chown -R bunker-relay:bunker-relay /app

USER bunker-relay

COPY --from=build --chown=bunker-relay:bunker-relay /build/bunker-relay /app/bunker-relay
COPY --from=build --chown=bunker-relay:bunker-relay /build/bunker-relay.conf /app/bunker-relay.conf

EXPOSE 7777

ENTRYPOINT ["/app/bunker-relay"]
CMD ["relay"]
