// korslab-csi is the Kubernetes CSI driver for Korslab replicated volumes (RWO).
// --mode=controller talks to etcd; --mode=node runs in a privileged DaemonSet pod and
// connects, formats and mounts the Nexus NVMe/TCP namespace on the Kubernetes node.
package main

import (
	"context"
	"errors"
	"flag"
	"fmt"
	"log/slog"
	"net"
	"os"
	"os/signal"
	"path/filepath"
	"strings"
	"syscall"
	"time"

	"github.com/container-storage-interface/spec/lib/go/csi"
	"google.golang.org/grpc"

	"korslab/controlplane/internal/agent"
	"korslab/controlplane/internal/cluster"
	csidriver "korslab/controlplane/internal/csi"
	"korslab/controlplane/internal/keys"
	"korslab/controlplane/internal/kube"
)

var version = "dev"

func main() {
	host, _ := os.Hostname()
	var (
		mode     = flag.String("mode", "controller", "controller or node")
		endpoint = flag.String("endpoint", "unix:///run/korslab-csi/csi.sock", "CSI gRPC endpoint")
		etcds    = flag.String("etcd", "127.0.0.1:2379", "comma-separated etcd endpoints (controller mode; node mode enables fsfreeze snapshot hooks, empty disables them)")
		nodeID   = flag.String("node-id", host, "Kubernetes node name (node mode)")
		nqn      = flag.String("nqn", agent.DefaultNQN, "exported subsystem NQN prefix")
		stateDir = flag.String("state-dir", "/var/lib/korslab/csi", "staged volume state directory (node mode)")
		kekFile  = flag.String("kek-file", os.Getenv(keys.EnvFile), "KEK file for encrypted volume keys (controller mode; default $KORSLAB_KEK_FILE)")
		tlsKey   = flag.String("tls-key-file", "", "this host's NVMe/TCP TLS key, from korsctl tls host-key (node mode; needed when the storage nodes serve over TLS)")
		timeout  = flag.Duration("timeout", 2*time.Minute, "wait for agents to finish create/expand/snapshot")
		poll     = flag.Duration("poll", 200*time.Millisecond, "polling interval")
		sysfs    = flag.String("sysfs-root", "", "testing: sysfs root (default /sys)")
		devRoot  = flag.String("dev-root", "", "testing: /dev root")
		showVer  = flag.Bool("version", false, "print version and exit")
		nfsSvc   = flag.Bool("nfs-services", false, "controller mode in Kubernetes: give each shared (RWX) volume a Service that follows its NFS gateway")
		nfsNS    = flag.String("nfs-namespace", "", "namespace of the shared volumes' Services (default: this pod's)")
	)
	flag.Parse()
	if *showVer {
		fmt.Println(version)
		return
	}
	log := slog.New(slog.NewTextHandler(os.Stderr, nil)).With("component", "korslab-csi", "mode", *mode)

	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()

	lis, cleanup, err := listenCSI(*endpoint)
	if err != nil {
		log.Error("listen", "endpoint", *endpoint, "err", err)
		os.Exit(1)
	}
	defer cleanup()
	server := grpc.NewServer()
	identity := &csidriver.Identity{Version: version}
	csi.RegisterIdentityServer(server, identity)

	switch *mode {
	case "controller":
		c, err := cluster.Dial(splitList(*etcds), 5*time.Second)
		if err != nil {
			log.Error("etcd", "err", err)
			os.Exit(1)
		}
		defer c.Close()
		if *kekFile != "" {
			kp, err := keys.NewFileProvider(*kekFile)
			if err != nil {
				log.Error("KEK", "err", err)
				os.Exit(1)
			}
			c.SetKeyProvider(kp)
		}
		ctrl := &csidriver.Controller{C: c, NQN: *nqn, Log: log, Timeout: *timeout, Poll: *poll}
		if *nfsSvc {
			kc, err := kube.InCluster(*nfsNS)
			if err != nil {
				log.Error("--nfs-services needs the Kubernetes API", "err", err)
				os.Exit(1)
			}
			ctrl.Kube = kc
			go func() { _ = ctrl.RunNFSEndpoints(ctx, 10*time.Second) }()
		}
		csi.RegisterControllerServer(server, ctrl)
		log.Info("CSI controller serving", "endpoint", *endpoint, "nqn", *nqn, "nfs_services", *nfsSvc)
	case "node":
		if err := csidriver.ValidateID(*nodeID); err != nil {
			log.Error("invalid node id", "err", err)
			os.Exit(2)
		}
		nd := &csidriver.Node{NodeID: *nodeID, StateDir: *stateDir, Log: log,
			SysfsRoot: *sysfs, DevRoot: *devRoot, Timeout: *timeout, Poll: *poll}
		if *tlsKey != "" {
			b, err := os.ReadFile(*tlsKey)
			if err == nil {
				nd.TLSPSK = strings.TrimSpace(string(b))
				_, err = keys.ParsePSK(nd.TLSPSK)
			}
			if err != nil {
				log.Error("TLS key", "file", *tlsKey, "err", err)
				os.Exit(1)
			}
		}
		csi.RegisterNodeServer(server, nd)
		if *etcds != "" {
			go runSnapshotHooks(ctx, log, splitList(*etcds), nd)
		}
		log.Info("CSI node serving", "endpoint", *endpoint, "node_id", *nodeID,
			"host_nqn", csidriver.HostNQN(*nodeID), "state_dir", *stateDir, "snapshot_hooks", *etcds != "", "tls_key", *tlsKey != "")
	default:
		log.Error("--mode must be controller or node")
		os.Exit(2)
	}

	errCh := make(chan error, 1)
	go func() { errCh <- server.Serve(lis) }()
	select {
	case <-ctx.Done():
		server.GracefulStop()
	case err := <-errCh:
		if err != nil && !errors.Is(err, grpc.ErrServerStopped) {
			log.Error("serve", "err", err)
			os.Exit(1)
		}
	}
	log.Info("stopped")
}

func runSnapshotHooks(ctx context.Context, log *slog.Logger, endpoints []string, nd *csidriver.Node) {
	backoff := time.Second
	for ctx.Err() == nil {
		c, err := cluster.Dial(endpoints, 5*time.Second)
		if err != nil {
			log.Warn("snapshot hooks: etcd unavailable", "err", err, "retry_in", backoff)
		} else {
			log.Info("CSI snapshot fsfreeze hooks running", "etcd", endpoints)
			err = (&csidriver.SnapshotHooks{Node: nd, C: c, Log: log}).Run(ctx)
			c.Close()
			if ctx.Err() != nil {
				return
			}
			if err != nil {
				log.Warn("snapshot hooks stopped", "err", err)
			}
		}
		select {
		case <-ctx.Done():
			return
		case <-time.After(backoff):
		}
		backoff = min(2*backoff, 30*time.Second)
	}
}

func listenCSI(endpoint string) (net.Listener, func(), error) {
	if path, ok := strings.CutPrefix(endpoint, "unix://"); ok {
		endpoint = path
		if err := os.MkdirAll(filepath.Dir(endpoint), 0o755); err != nil {
			return nil, nil, err
		}
		if err := os.Remove(endpoint); err != nil && !os.IsNotExist(err) {
			return nil, nil, err
		}
		l, err := net.Listen("unix", endpoint)
		if err != nil {
			return nil, nil, err
		}
		if err := os.Chmod(endpoint, 0o660); err != nil {
			l.Close()
			os.Remove(endpoint)
			return nil, nil, err
		}
		return l, func() { l.Close(); os.Remove(endpoint) }, nil
	}
	l, err := net.Listen("tcp", endpoint)
	if err != nil {
		return nil, nil, err
	}
	return l, func() { l.Close() }, nil
}

func splitList(s string) []string {
	var out []string
	for _, f := range strings.Split(s, ",") {
		if f = strings.TrimSpace(f); f != "" {
			out = append(out, f)
		}
	}
	return out
}
