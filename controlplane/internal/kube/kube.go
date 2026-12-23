// Package kube is the small part of the Kubernetes API the CSI controller needs for shared
// (NFS) volumes (Phase 3.5): one Service without a selector per shared volume, and its
// EndpointSlice pointing at the node that runs the volume's NFS gateway now. Clients mount
// the Service's cluster IP, which never changes; kube-proxy sends new connections to the
// current gateway after a failover.
//
// It speaks plain JSON over HTTPS with the pod's service account (no client-go), and
// writes objects with server-side apply, which creates or updates in one idempotent call.
package kube

import (
	"bytes"
	"context"
	"crypto/tls"
	"crypto/x509"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net"
	"net/http"
	"net/url"
	"os"
	"strings"
	"time"
)

// FieldManager names Korslab's server-side apply field owner.
const FieldManager = "korslab-csi"

// Labels on every object the controller manages.
const (
	LabelManagedBy  = "app.kubernetes.io/managed-by"
	ManagedByValue  = "korslab-csi"
	LabelVolumeUUID = "korslab.io/volume-uuid"
	labelService    = "kubernetes.io/service-name"
	labelSliceOwner = "endpointslice.kubernetes.io/managed-by"
	sliceOwnerValue = "korslab.io/csi"
)

// ErrNotFound is a 404.
var ErrNotFound = errors.New("not found")

// Client talks to one namespace of the API server.
type Client struct {
	Base      string        // https://host:port
	Namespace string        // where Services and EndpointSlices are created
	Token     func() string // bearer token (re-read: projected tokens rotate)
	HTTP      *http.Client
}

const saDir = "/var/run/secrets/kubernetes.io/serviceaccount"

// InCluster builds a Client from the pod's service account. namespace "" means the pod's.
func InCluster(namespace string) (*Client, error) {
	host, port := os.Getenv("KUBERNETES_SERVICE_HOST"), os.Getenv("KUBERNETES_SERVICE_PORT")
	if host == "" || port == "" {
		return nil, errors.New("not running in a Kubernetes pod (KUBERNETES_SERVICE_HOST unset)")
	}
	ca, err := os.ReadFile(saDir + "/ca.crt")
	if err != nil {
		return nil, err
	}
	pool := x509.NewCertPool()
	if !pool.AppendCertsFromPEM(ca) {
		return nil, errors.New("service account ca.crt holds no certificate")
	}
	if namespace == "" {
		b, err := os.ReadFile(saDir + "/namespace")
		if err != nil {
			return nil, err
		}
		namespace = strings.TrimSpace(string(b))
	}
	tok := func() string {
		b, _ := os.ReadFile(saDir + "/token")
		return strings.TrimSpace(string(b))
	}
	if tok() == "" {
		return nil, errors.New("service account token is empty")
	}
	return &Client{
		Base:      "https://" + net.JoinHostPort(host, port),
		Namespace: namespace,
		Token:     tok,
		HTTP: &http.Client{Timeout: 30 * time.Second,
			Transport: &http.Transport{TLSClientConfig: &tls.Config{RootCAs: pool, MinVersion: tls.VersionTLS12}}},
	}, nil
}

func (c *Client) do(ctx context.Context, method, path, ctype string, body any, out any) error {
	var rd io.Reader
	if body != nil {
		b, err := json.Marshal(body)
		if err != nil {
			return err
		}
		rd = bytes.NewReader(b)
	}
	req, err := http.NewRequestWithContext(ctx, method, c.Base+path, rd)
	if err != nil {
		return err
	}
	if ctype != "" {
		req.Header.Set("Content-Type", ctype)
	}
	req.Header.Set("Accept", "application/json")
	if c.Token != nil {
		if t := c.Token(); t != "" {
			req.Header.Set("Authorization", "Bearer "+t)
		}
	}
	hc := c.HTTP
	if hc == nil {
		hc = http.DefaultClient
	}
	resp, err := hc.Do(req)
	if err != nil {
		return err
	}
	defer resp.Body.Close()
	b, _ := io.ReadAll(io.LimitReader(resp.Body, 4<<20))
	if resp.StatusCode == http.StatusNotFound {
		return fmt.Errorf("%s %s: %w", method, path, ErrNotFound)
	}
	if resp.StatusCode/100 != 2 {
		var st struct {
			Message string `json:"message"`
		}
		_ = json.Unmarshal(b, &st)
		if st.Message == "" {
			st.Message = strings.TrimSpace(string(b))
		}
		return fmt.Errorf("%s %s: HTTP %d: %s", method, path, resp.StatusCode, st.Message)
	}
	if out != nil && len(b) > 0 {
		return json.Unmarshal(b, out)
	}
	return nil
}

func (c *Client) apply(ctx context.Context, path string, obj any, out any) error {
	q := url.Values{"fieldManager": {FieldManager}, "force": {"true"}}
	return c.do(ctx, http.MethodPatch, path+"?"+q.Encode(), "application/apply-patch+yaml", obj, out)
}

func (c *Client) servicePath(name string) string {
	return "/api/v1/namespaces/" + url.PathEscape(c.Namespace) + "/services/" + url.PathEscape(name)
}

func (c *Client) slicePath(name string) string {
	return "/apis/discovery.k8s.io/v1/namespaces/" + url.PathEscape(c.Namespace) + "/endpointslices/" + url.PathEscape(name)
}

// ServiceName is the Service (and EndpointSlice) of a shared volume.
func ServiceName(volumeUUID string) string { return "korslab-nfs-" + volumeUUID }

// NFSPort is the port clients mount through the Service.
const NFSPort = 2049

// ApplyService creates or updates a shared volume's Service (port 2049, no selector) and
// returns its cluster IP.
func (c *Client) ApplyService(ctx context.Context, volumeUUID, volumeName string) (string, error) {
	name := ServiceName(volumeUUID)
	obj := map[string]any{
		"apiVersion": "v1", "kind": "Service",
		"metadata": map[string]any{"name": name, "namespace": c.Namespace,
			"labels":      map[string]string{LabelManagedBy: ManagedByValue, LabelVolumeUUID: volumeUUID},
			"annotations": map[string]string{"korslab.io/volume-name": volumeName}},
		"spec": map[string]any{"type": "ClusterIP",
			"ports": []map[string]any{{"name": "nfs", "protocol": "TCP", "port": NFSPort}}},
	}
	var out struct {
		Spec struct {
			ClusterIP string `json:"clusterIP"`
		} `json:"spec"`
	}
	if err := c.apply(ctx, c.servicePath(name), obj, &out); err != nil {
		return "", err
	}
	if out.Spec.ClusterIP == "" || out.Spec.ClusterIP == "None" {
		return "", fmt.Errorf("service %s has no cluster IP", name)
	}
	return out.Spec.ClusterIP, nil
}

// ServiceIP returns a shared volume's Service cluster IP (ErrNotFound when missing).
func (c *Client) ServiceIP(ctx context.Context, volumeUUID string) (string, error) {
	var out struct {
		Spec struct {
			ClusterIP string `json:"clusterIP"`
		} `json:"spec"`
	}
	if err := c.do(ctx, http.MethodGet, c.servicePath(ServiceName(volumeUUID)), "", nil, &out); err != nil {
		return "", err
	}
	return out.Spec.ClusterIP, nil
}

// Endpoint is where a shared volume is served: the gateway node's IP and port; Ready
// false keeps the address but tells kube-proxy not to send traffic yet.
type Endpoint struct {
	IP    string
	Port  int
	Ready bool
}

// ApplyEndpoints points a shared volume's Service at e (nil: no endpoint).
func (c *Client) ApplyEndpoints(ctx context.Context, volumeUUID string, e *Endpoint) error {
	name := ServiceName(volumeUUID)
	family := "IPv4"
	eps := []map[string]any{}
	port := NFSPort
	if e != nil {
		if ip := net.ParseIP(e.IP); ip == nil {
			return fmt.Errorf("endpoint %q is not an IP address", e.IP)
		} else if ip.To4() == nil {
			family = "IPv6"
		}
		eps = append(eps, map[string]any{"addresses": []string{e.IP},
			"conditions": map[string]bool{"ready": e.Ready}})
		port = e.Port
	}
	obj := map[string]any{
		"apiVersion": "discovery.k8s.io/v1", "kind": "EndpointSlice",
		"metadata": map[string]any{"name": name, "namespace": c.Namespace,
			"labels": map[string]string{LabelManagedBy: ManagedByValue, LabelVolumeUUID: volumeUUID,
				labelService: name, labelSliceOwner: sliceOwnerValue}},
		"addressType": family,
		"endpoints":   eps,
		"ports":       []map[string]any{{"name": "nfs", "protocol": "TCP", "port": port}},
	}
	return c.apply(ctx, c.slicePath(name), obj, nil)
}

// Delete removes a shared volume's Service and EndpointSlice (missing ones are fine).
func (c *Client) Delete(ctx context.Context, volumeUUID string) error {
	name := ServiceName(volumeUUID)
	var errs []error
	for _, p := range []string{c.slicePath(name), c.servicePath(name)} {
		if err := c.do(ctx, http.MethodDelete, p, "", nil, nil); err != nil && !errors.Is(err, ErrNotFound) {
			errs = append(errs, err)
		}
	}
	return errors.Join(errs...)
}

// ManagedVolumes lists the volume UUIDs that have a Korslab NFS Service.
func (c *Client) ManagedVolumes(ctx context.Context) ([]string, error) {
	q := url.Values{"labelSelector": {LabelManagedBy + "=" + ManagedByValue}}
	var out struct {
		Items []struct {
			Metadata struct {
				Labels map[string]string `json:"labels"`
			} `json:"metadata"`
		} `json:"items"`
	}
	path := "/api/v1/namespaces/" + url.PathEscape(c.Namespace) + "/services?" + q.Encode()
	if err := c.do(ctx, http.MethodGet, path, "", nil, &out); err != nil {
		return nil, err
	}
	var ids []string
	for _, it := range out.Items {
		if id := it.Metadata.Labels[LabelVolumeUUID]; id != "" {
			ids = append(ids, id)
		}
	}
	return ids, nil
}
