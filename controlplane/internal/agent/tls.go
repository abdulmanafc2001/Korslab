package agent

import (
	"context"
	"fmt"
	"slices"
	"strings"

	"korslab/controlplane/internal/keys"
)

// TLS on NVMe/TCP (Phase 3 step 3.7).
//
// A node serves all its subsystems over TLS or none: SPDK gives a listening address one
// socket type. Node.TLS in etcd says which, and every Nexus connects to a node the way
// that node says, so a cluster can be switched one node at a time.

// plainModel is the controller model of an export in clear.
const plainModel = "Korslab"

// TLSNodeNQN is the host NQN a storage node connects with (nexus/remote.c).
func TLSNodeNQN(node string) string { return "nqn.2014-08.org.nvmexpress:uuid:" + HostID(node) }

// serveTLS reports whether this node's exports use TLS.
func (a *Agent) serveTLS() bool { return a.TLS != nil && a.Node.TLS }

// exportModel is the controller model of this node's exports. The data plane reports
// neither the socket type nor the keys of an export, so the model carries both: an export
// made in another mode or with another secret is recognized and made again.
func (a *Agent) exportModel() string {
	if !a.serveTLS() {
		return plainModel
	}
	return plainModel + " TLS " + a.TLS.ID()
}

// setHostKey puts a host's key into the data plane's keyring and returns its name.
func (a *Agent) setHostKey(l *local, hostNQN string) (string, error) {
	psk, err := a.TLS.HostPSK(hostNQN)
	if err != nil {
		return "", err
	}
	name := keys.PSKName(psk)
	if err := l.dp.Call("nvx_tls_set_key", map[string]any{"name": name, "psk": psk}, nil); err != nil {
		return "", fmt.Errorf("nvx_tls_set_key: %w", err)
	}
	return name, nil
}

// syncTLS tells the data plane which nodes to reach over TLS and with which key, and drops
// exports made in another mode; the pass that follows makes them again.
func (a *Agent) syncTLS(ctx context.Context, l *local) error {
	nodes, err := a.C.ListNodes(ctx)
	if err != nil {
		return err
	}
	addrs := []string{}
	l.nodeHosts = nil
	for _, n := range nodes {
		if tls := n.TLS; n.ID != a.Node.ID && tls && n.Addr != "" {
			addrs = append(addrs, n.Addr)
		}
		l.nodeHosts = append(l.nodeHosts, TLSNodeNQN(n.ID))
	}
	if a.serveTLS() {
		addrs = append(addrs, a.Node.Addr)
	}
	slices.Sort(addrs)
	conf := map[string]any{"addrs": addrs}
	if a.TLS != nil {
		if conf["psk"], err = a.setHostKey(l, TLSNodeNQN(a.Node.ID)); err != nil {
			return err
		}
	} else if len(addrs) > 0 {
		a.Log.Warn("other nodes need TLS but this node has no --tls-secret-file: their shards are out of reach",
			"nodes", len(addrs))
	}
	if err := l.dp.Call("nvx_tls_config", conf, nil); err != nil {
		return fmt.Errorf("nvx_tls_config: %w", err)
	}
	want := a.exportModel()
	for nqn, info := range l.subs {
		if !strings.HasPrefix(nqn, a.nqn()+":shard-") && !strings.HasPrefix(nqn, a.nqn()+":vol-") {
			continue
		}
		if info.Model != want {
			a.Log.Info("export mode changed, exporting again", "nqn", nqn, "was", info.Model, "now", want)
			if err := a.unexport(l, nqn); err != nil {
				return err
			}
		}
	}
	return nil
}

// addHost allows a host on an export, with its key under TLS.
func (a *Agent) addHost(l *local, nqn, host string) error {
	params := map[string]any{"nqn": nqn, "host": host}
	if a.serveTLS() {
		name, err := a.setHostKey(l, host)
		if err != nil {
			return err
		}
		params["psk"] = name
	}
	if err := l.dp.Call("nvmf_subsystem_add_host", params, nil); err != nil {
		return fmt.Errorf("nvmf_subsystem_add_host %s: %w", host, err)
	}
	return nil
}

// exportShard exports a shard to the storage nodes. In clear any host may connect, as
// before; TLS needs a list, because every host has its own key.
func (a *Agent) exportShard(l *local, nqn, shard string) error {
	if a.serveTLS() {
		return a.export(l, nqn, shard, false, l.nodeHosts)
	}
	return a.export(l, nqn, shard, true, nil)
}
