FROM debian:trixie-slim AS build
RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential ca-certificates \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /build
ADD --checksum=sha256:aaf127c04cb31c406e5b04a63f1ae89369fccde6d8fa7cdda1ed4f32dfc5de63 https://raw.githubusercontent.com/nlohmann/json/v3.12.0/single_include/nlohmann/json.hpp /usr/local/include/nlohmann/json.hpp
COPY Makefile ./
COPY src/ src/
RUN make nemesis

FROM debian:trixie-slim AS runtime
RUN apt-get update && apt-get install -y --no-install-recommends \
    libstdc++6 libgcc-s1 ca-certificates wget \
    python3 python3-aiohttp \
    && rm -rf /var/lib/apt/lists/* \
    && groupadd --system nemesis \
    && useradd --system --gid nemesis --home-dir /app --no-create-home nemesis
WORKDIR /app
COPY --from=build /build/nemesis ./
COPY dashboard/ dashboard/
COPY conf/nemesis.json conf/
COPY LB.conf ./
USER nemesis
ENV NEMESIS_DASHBOARD_HOST=0.0.0.0
RUN ./nemesis --check-config conf/nemesis.json
ENTRYPOINT ["/app/nemesis"]
