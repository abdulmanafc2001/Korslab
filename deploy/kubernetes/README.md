# Kubernetes deployment for the Korslab CSI driver (Phase 2 M8)

These manifests install the Korslab CSI controller and node plugin (RWO replicated
volumes over NVMe/TCP) in the `korslab-system` namespace. They assume Kubernetes 1.28+
and the external snapshot CRDs/controller when snapshots are used.

## Build the image

Build and push the CSI image from the repository root:

```sh
docker build -f deploy/kubernetes/Dockerfile -t registry.example/korslab-csi:dev .
docker push registry.example/korslab-csi:dev
```

The image contains `korslab-csi`, `nvme-cli`, `fsfreeze`, `mount`, `ext4` and `xfs`
tools. Replace `korslab/korslab-csi:latest` in `controller.yaml` and `node.yaml` with
your image.

## Configure etcd

Both the controller Deployment and the node DaemonSet talk directly to the Korslab
control-plane etcd. Set `ETCD_ENDPOINTS` in both manifests to a reachable etcd client
URL. The controller uses it for volume, snapshot and attachment records; the node
plugin uses it to watch snapshot requests for application-consistent `fsfreeze` hooks.

If etcd is not reachable from the node plugins, run the node plugin with `--etcd=""` to
disable snapshot hooks; snapshots remain crash-consistent through the Nexus write barrier.

## Install

```sh
kubectl apply -k deploy/kubernetes
```

This creates:

- `CSIDriver csi.korslab.io` with attach, resize and snapshot support.
- `StorageClass korslab-replicated` (`replicas` defaults to 3, expandable, `WaitForFirstConsumer`).
- `VolumeSnapshotClass korslab-csi-snapshots`.
- Controller Deployment with `csi-provisioner`, `csi-attacher`, `csi-resizer` and `csi-snapshotter`.
- Node DaemonSet with the privileged node plugin and `node-driver-registrar`.

The node plugin uses host networking, the host `/var/lib/kubelet` mount with
bidirectional propagation, and host `/dev`, `/sys` and `/run` so `nvme connect`, sysfs
lookup and mounts are visible to the kubelet. It derives the host NQN deterministically
from the Kubernetes node name (`nqn.2026-12.io.korslab:host-<node-name>`).

## Snapshots

Crash-consistent snapshots are the default. For an application-consistent snapshot,
set `fsfreeze: "true"` in the `VolumeSnapshotClass` (or use a second class) and keep
`--etcd` configured on the node plugins. Before the Nexus write barrier starts, the
node plugin on the attached host runs `fsfreeze -f` on the staging mount; after the
shard snapshots complete it runs `fsfreeze -u`. The source volume must be attached and
formatted with a filesystem (raw block volumes return an error when `fsfreeze` is
requested).

The node plugin persists freeze markers under `/var/lib/korslab/csi/freezes` and thaws
them on snapshot failure/deletion or restart, and refuses to publish/unstage a volume
while its filesystem is frozen for a snapshot.

## Example

```yaml
apiVersion: v1
kind: PersistentVolumeClaim
metadata:
  name: data
spec:
  accessModes: [ReadWriteOnce]
  storageClassName: korslab-replicated
  resources:
    requests:
      storage: 10Gi
---
apiVersion: snapshot.storage.k8s.io/v1
kind: VolumeSnapshot
metadata:
  name: data-snap
spec:
  volumeSnapshotClassName: korslab-csi-snapshots
  source:
    persistentVolumeClaimName: data
```
