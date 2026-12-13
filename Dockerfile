FROM alpine:3.18.3 AS build

ENV TZ=Europe/London

WORKDIR /build

RUN \
  apk --no-cache add \
    linux-headers \
    git \
    g++ \
    make \
    perl \
    pkgconfig \
    libtool \
    ca-certificates \
    libressl-dev \
    zlib-dev \
    libsecp256k1-dev

COPY . .

RUN git submodule update --init

RUN make setup-golpe

RUN --mount=type=cache,target=/build/.cache \
    make -j4

FROM alpine:3.18.3

WORKDIR /app

RUN \
  apk --no-cache add \
    libstdc++ \
    libsecp256k1 \
    libressl \
    zlib \
  && rm -rf /var/cache/apk/*

# Create a non-root user for security
RUN adduser -D -h /app -s /bin/sh bunker-relay && \
    chown -R bunker-relay:bunker-relay /app

# Switch to the unprivileged user
USER bunker-relay

COPY --from=build --chown=bunker-relay:bunker-relay /build/bunker-relay /app/bunker-relay
COPY --from=build --chown=bunker-relay:bunker-relay /build/bunker-relay.conf /app/bunker-relay.conf

EXPOSE 7777

ENTRYPOINT ["/app/bunker-relay"]
CMD ["relay"]
