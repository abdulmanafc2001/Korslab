package csi

import (
	"context"
	"fmt"

	"github.com/container-storage-interface/spec/lib/go/csi"
	"google.golang.org/grpc/codes"
	"google.golang.org/grpc/status"
)

// DriverName is the CSI driver name registered with Kubernetes.
const DriverName = "csi.korslab.io"

// HostNQNPrefix is the stable prefix of every host NQN. The controller and the node
// plugin both derive the same NQN from the Kubernetes node id.
const HostNQNPrefix = "nqn.2026-12.io.korslab:host-"

// HostNQN returns the deterministic host NQN for a node id.
func HostNQN(nodeID string) string { return HostNQNPrefix + nodeID }

// Identity implements the CSI Identity service for both modes.
type Identity struct {
	csi.UnimplementedIdentityServer
	Version string
	ProbeFn func(context.Context) error
}

func (i *Identity) version() string {
	if i.Version == "" {
		return "dev"
	}
	return i.Version
}

func (i *Identity) GetPluginInfo(ctx context.Context, req *csi.GetPluginInfoRequest) (*csi.GetPluginInfoResponse, error) {
	return &csi.GetPluginInfoResponse{Name: DriverName, VendorVersion: i.version()}, nil
}

func (i *Identity) GetPluginCapabilities(ctx context.Context, req *csi.GetPluginCapabilitiesRequest) (*csi.GetPluginCapabilitiesResponse, error) {
	return &csi.GetPluginCapabilitiesResponse{Capabilities: []*csi.PluginCapability{
		{Type: &csi.PluginCapability_Service_{Service: &csi.PluginCapability_Service{
			Type: csi.PluginCapability_Service_CONTROLLER_SERVICE,
		}}},
	}}, nil
}

func (i *Identity) Probe(ctx context.Context, req *csi.ProbeRequest) (*csi.ProbeResponse, error) {
	if i.ProbeFn != nil {
		if err := i.ProbeFn(ctx); err != nil {
			return nil, status.Errorf(codes.FailedPrecondition, "not ready: %v", err)
		}
	}
	return &csi.ProbeResponse{}, nil
}

// ValidateID accepts a Kubernetes node name usable as an NQN suffix and key element.
func ValidateID(id string) error {
	if id == "" || len(id) > 64 {
		return fmt.Errorf("node id must be 1-64 characters")
	}
	for _, c := range id {
		if !(c >= 'a' && c <= 'z' || c >= 'A' && c <= 'Z' || c >= '0' && c <= '9' || c == '-' || c == '_' || c == '.') {
			return fmt.Errorf("node id %q: only letters, digits, '-', '_' and '.' are allowed", id)
		}
	}
	return nil
}
