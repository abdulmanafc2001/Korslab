package csi

// Phase 3.5: shared (RWX) volumes. A PVC with a multi-node access mode (or the StorageClass
// parameter nfs: "true") becomes a Korslab volume with an NFS share; the agent of its Nexus
// node serves it over NFSv4.1. With Kubernetes (Controller.Kube set) every shared volume
// has a Service without a selector whose EndpointSlice the controller keeps pointed at the
// current gateway, so nodes mount the Service's fixed cluster IP and follow a failover
// without remounting. Without Kubernetes the publish context carries the gateway address.

import (
	"context"
	"errors"
	"fmt"
	"net"
	"strconv"
	"strings"
	"time"

	"github.com/container-storage-interface/spec/lib/go/csi"
	"google.golang.org/grpc/codes"
	"google.golang.org/grpc/status"

	"korslab/controlplane/internal/cluster"
	"korslab/controlplane/internal/kube"
	"korslab/controlplane/internal/schema"
)

// Publish context keys of a shared volume.
const (
	pcNFSServer = "nfs_server"
	pcNFSPort   = "nfs_port"
	pcNFSPath   = "nfs_path"
)

// sharedRequest reports whether CreateVolume asks for a shared volume, and its file
// system, after checking every capability for it.
func sharedRequest(caps []*csi.VolumeCapability, params map[string]string) (bool, string, error) {
	shared := false
	for _, vc := range caps {
		shared = shared || multiNode(vc)
	}
	if v, ok := params["nfs"]; ok && v != "" {
		b, err := strconv.ParseBool(v)
		if err != nil {
			return false, "", status.Errorf(codes.InvalidArgument, "nfs %q must be true or false", v)
		}
		shared = shared || b
	}
	if !shared {
		return false, "", nil
	}
	fs := ""
	for _, vc := range caps {
		if err := validateAccess(vc, true); err != nil {
			return false, "", err
		}
		if t := vc.GetMount().GetFsType(); t != "" {
			if t != schema.FSExt4 && t != schema.FSXFS {
				return false, "", status.Errorf(codes.InvalidArgument, "filesystem %q is not supported (ext4 or xfs)", t)
			}
			fs = t
		}
	}
	return true, fs, nil
}

// ensureService creates the shared volume's Service (Kubernetes only) and points it at the
// gateway as far as it is known; the sync loop keeps it current.
func (c *Controller) ensureService(ctx context.Context, v schema.Volume) (string, error) {
	if c.Kube == nil || v.NFS == nil {
		return "", nil
	}
	ip, err := c.Kube.ApplyService(ctx, v.UUID, v.Name)
	if err != nil {
		return "", status.Errorf(codes.Unavailable, "service for shared volume %s: %v", v.Name, err)
	}
	return ip, nil
}

// nfsPublish is ControllerPublishVolume of a shared volume: nothing is attached, the node
// mounts the Service (Kubernetes) or the gateway address.
func (c *Controller) nfsPublish(ctx context.Context, st cluster.VolumeState, node string) (*csi.ControllerPublishVolumeResponse, error) {
	pc := map[string]string{pcNFSPath: schema.NFSPseudoPath}
	if c.Kube != nil {
		ip, err := c.ensureService(ctx, st.Volume)
		if err != nil {
			return nil, err
		}
		pc[pcNFSServer], pc[pcNFSPort] = ip, strconv.Itoa(kube.NFSPort)
	} else {
		g, ok, err := c.C.GetNFSGateway(ctx, st.UUID)
		if err != nil {
			return nil, mapErr(err, "nfs gateway")
		}
		if !ok || g.State != schema.NFSServing || g.Node != st.NexusNode {
			return nil, status.Errorf(codes.Unavailable, "shared volume %s: gateway not serving yet", st.Name)
		}
		host, port, err := net.SplitHostPort(g.Addr)
		if err != nil {
			return nil, status.Errorf(codes.Internal, "gateway address %q: %v", g.Addr, err)
		}
		pc[pcNFSServer], pc[pcNFSPort] = host, port
	}
	c.log().Info("CSI shared volume published", "volume", st.Name, "volume_id", st.UUID, "node", node,
		"server", pc[pcNFSServer], "port", pc[pcNFSPort])
	return &csi.ControllerPublishVolumeResponse{PublishContext: pc}, nil
}

// RunNFSEndpoints keeps every shared volume's Service and EndpointSlice in step with its
// gateway (Kubernetes only) and removes those of deleted volumes, until ctx ends. An etcd
// change only writes the endpoints that moved; every resync writes and checks everything.
func (c *Controller) RunNFSEndpoints(ctx context.Context, resync time.Duration) error {
	if c.Kube == nil {
		return nil
	}
	if resync <= 0 {
		resync = 30 * time.Second
	}
	kick := make(chan struct{}, 1)
	go func() {
		for ctx.Err() == nil {
			err := c.C.WatchVolumes(ctx, func() {
				select {
				case kick <- struct{}{}:
				default:
				}
			})
			if err != nil && ctx.Err() == nil {
				c.log().Warn("nfs endpoints: etcd watch", "err", err)
				time.Sleep(time.Second)
			}
		}
	}()
	t := time.NewTicker(resync)
	defer t.Stop()
	applied := map[string]kube.Endpoint{}
	full := true
	for {
		if err := c.syncNFSEndpoints(ctx, applied, full); err != nil && ctx.Err() == nil {
			c.log().Warn("nfs endpoints", "err", err)
		}
		select {
		case <-ctx.Done():
			return nil
		case <-kick:
			full = false
		case <-t.C:
			full = true
		}
	}
}

// SyncNFSEndpoints is one full pass of RunNFSEndpoints.
func (c *Controller) SyncNFSEndpoints(ctx context.Context) error {
	return c.syncNFSEndpoints(ctx, map[string]kube.Endpoint{}, true)
}

// syncNFSEndpoints writes the Service and endpoint of every shared volume (full), or only
// the endpoints that differ from applied, which it keeps up to date (the zero Endpoint: no
// gateway). A gateway counts only while it runs on the volume's current Nexus node; its
// endpoint is ready once it serves.
func (c *Controller) syncNFSEndpoints(ctx context.Context, applied map[string]kube.Endpoint, full bool) error {
	if c.Kube == nil {
		return nil
	}
	// Services are listed before the volumes: a volume's record exists before its Service,
	// so a Service seen here without a volume below really is stray. The other way round a
	// volume created in between would lose its Service, and with it its address.
	var services []string
	if full {
		var err error
		if services, err = c.Kube.ManagedVolumes(ctx); err != nil {
			return err
		}
	}
	vols, err := c.C.ListVolumes(ctx)
	if err != nil {
		return err
	}
	gws, err := c.C.ListNFSGateways(ctx)
	if err != nil {
		return err
	}
	live := map[string]bool{}
	var errs []error
	for _, v := range vols {
		if v.NFS == nil || v.State == schema.VolDeleting {
			continue
		}
		live[v.UUID] = true
		var ep *kube.Endpoint
		if g, ok := gws[v.UUID]; ok && g.Node == v.NexusNode && g.Generation == v.Generation &&
			(g.State == schema.NFSServing || g.State == schema.NFSStarting) {
			e, err := gatewayEndpoint(ctx, g)
			if err != nil {
				errs = append(errs, fmt.Errorf("volume %s: %w", v.Name, err))
				continue
			}
			e.Ready = g.State == schema.NFSServing
			ep = &e
		}
		var want kube.Endpoint
		if ep != nil {
			want = *ep
		}
		if have, ok := applied[v.UUID]; ok && have == want && !full {
			continue
		}
		delete(applied, v.UUID)
		if _, err := c.ensureService(ctx, v); err != nil {
			errs = append(errs, err)
			continue
		}
		if err := c.Kube.ApplyEndpoints(ctx, v.UUID, ep); err != nil {
			errs = append(errs, fmt.Errorf("volume %s endpoints: %w", v.Name, err))
			continue
		}
		applied[v.UUID] = want
	}
	for id := range applied {
		if !live[id] {
			delete(applied, id)
		}
	}
	for _, id := range services {
		if !live[id] {
			if err := c.Kube.Delete(ctx, id); err != nil {
				errs = append(errs, err)
			} else {
				c.log().Info("removed the Service of a deleted shared volume", "uuid", id)
			}
		}
	}
	return errors.Join(errs...)
}

// gatewayEndpoint resolves a gateway address to an IP endpoint.
func gatewayEndpoint(ctx context.Context, g schema.NFSGateway) (kube.Endpoint, error) {
	host, ps, err := net.SplitHostPort(g.Addr)
	if err != nil {
		return kube.Endpoint{}, fmt.Errorf("gateway address %q: %w", g.Addr, err)
	}
	port, err := strconv.Atoi(ps)
	if err != nil {
		return kube.Endpoint{}, fmt.Errorf("gateway port %q: %w", ps, err)
	}
	if ip := net.ParseIP(strings.Trim(host, "[]")); ip != nil {
		return kube.Endpoint{IP: ip.String(), Port: port}, nil
	}
	ips, err := net.DefaultResolver.LookupIP(ctx, "ip", host)
	if err != nil || len(ips) == 0 {
		return kube.Endpoint{}, fmt.Errorf("resolve gateway host %q: %v", host, err)
	}
	return kube.Endpoint{IP: ips[0].String(), Port: port}, nil
}
