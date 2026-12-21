# SegVault in un container (Docker, Podman, Kubernetes): solo il server, i dati in /data.
#   docker build -t segvault .
#   docker run -d -p 3306:3306 -p 8484:8484 -v segvault:/data -e SEGVAULT_ROOT_PASSWORD=... segvault
# Il secret anche da file (Docker / Kubernetes secrets): SEGVAULT_ROOT_PASSWORD_FILE, SEGVAULT_TOKEN_FILE
FROM debian:trixie-slim AS build
RUN apt-get update && apt-get install -y --no-install-recommends gcc libc6-dev make && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY . .
RUN make -j"$(nproc)" server && strip segvault-server

FROM debian:trixie-slim
# libssl: HTTPS (--tls-*), caricata solo se serve; curl no: le probe le fa chi orchestra (HEALTHCHECK sotto con bash)
RUN apt-get update && apt-get install -y --no-install-recommends libssl3t64 ca-certificates && rm -rf /var/lib/apt/lists/* \
 && useradd --system --uid 10001 --home-dir /data --no-create-home segvault && mkdir /data && chown segvault /data
COPY --from=build /src/segvault-server /usr/local/bin/segvault-server
USER 10001
VOLUME /data
EXPOSE 3306 8484
# SIGTERM (docker stop, kubectl delete) chiude le connessioni e scrive il checkpoint
STOPSIGNAL SIGTERM
HEALTHCHECK --interval=10s --timeout=3s --start-period=10s \
  CMD bash -c 'exec 3<>/dev/tcp/127.0.0.1/8484 && printf "GET /api/v1/readyz HTTP/1.0\r\n\r\n" >&3 && head -c 12 <&3 | grep -q " 200"'
ENTRYPOINT ["segvault-server", "-b", "0.0.0.0", "--mysql-port", "3306"]
CMD ["/data"]
