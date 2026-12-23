package main

import (
	"context"
	"errors"
	"flag"
	"fmt"

	"korslab/controlplane/internal/cluster"
	"korslab/controlplane/internal/keys"
	"korslab/controlplane/internal/schema"
)

// tlsHostKey prints the NVMe/TCP TLS key of one application host (Phase 3.7). The key goes
// to that host only; the cluster secret never leaves the storage nodes.
func tlsHostKey(secretFile string, args []string) error {
	fs := flag.NewFlagSet("tls host-key", flag.ContinueOnError)
	nqn := fs.String("nqn", "", "host NQN, for a host that does not use Korslab's CSI driver")
	if err := fs.Parse(args); err != nil {
		return err
	}
	switch {
	case secretFile == "":
		return errors.New("tls host-key needs --tls-secret-file or " + keys.EnvTLSFile)
	case (*nqn == "") == (fs.NArg() != 1):
		return errors.New("tls host-key needs a host id or --nqn NQN")
	case *nqn == "":
		*nqn = schema.HostNQN(fs.Arg(0))
	}
	s, err := keys.LoadTLSSecret(secretFile)
	if err != nil {
		return err
	}
	psk, err := s.HostPSK(*nqn)
	if err != nil {
		return err
	}
	fmt.Println(psk)
	return nil
}

func rvolAttach(ctx context.Context, c *cluster.Client, asJSON bool, args []string) error {
	fs := flag.NewFlagSet("rvol attach", flag.ContinueOnError)
	nqn := fs.String("nqn", "", "the host's NQN (default: the one Korslab's CSI driver uses)")
	if len(args) < 2 {
		return errors.New("rvol attach needs a name or uuid and a host id")
	}
	if err := fs.Parse(args[2:]); err != nil {
		return err
	}
	if *nqn == "" {
		*nqn = schema.HostNQN(args[1])
	}
	v, err := c.AttachVolume(ctx, args[0], args[1], *nqn)
	if err != nil {
		return err
	}
	if asJSON {
		return printJSON(v)
	}
	fmt.Printf("volume %s: only host %s (%s) may connect\n", v.Name, args[1], *nqn)
	return nil
}

func rvolDetach(ctx context.Context, c *cluster.Client, args []string) error {
	if len(args) != 2 {
		return errors.New("rvol detach needs a name or uuid and the host id")
	}
	v, err := c.DetachVolume(ctx, args[0], args[1])
	if err != nil {
		return err
	}
	if v.AttachedNode != "" {
		return fmt.Errorf("volume %s is attached to %s, not %s", v.Name, v.AttachedNode, args[1])
	}
	fmt.Printf("volume %s: detached\n", v.Name)
	return nil
}
