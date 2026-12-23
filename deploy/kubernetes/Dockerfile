# Build the korslab-csi image from the repository root:
#   docker build -f deploy/kubernetes/Dockerfile -t registry.example/korslab-csi:dev .
FROM golang:1.26 AS build
WORKDIR /src
COPY controlplane/go.mod controlplane/go.sum ./
RUN go mod download
COPY controlplane/ ./
RUN CGO_ENABLED=0 go build -trimpath -ldflags="-s -w" -o /out/korslab-csi ./cmd/korslab-csi

# trixie: the nvme-cli of bookworm has no --tls
FROM debian:trixie-slim
RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        ca-certificates e2fsprogs nfs-common nvme-cli util-linux xfsprogs \
    && rm -rf /var/lib/apt/lists/*
COPY --from=build /out/korslab-csi /usr/local/bin/korslab-csi
ENTRYPOINT ["/usr/local/bin/korslab-csi"]
