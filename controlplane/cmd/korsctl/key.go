package main

import (
	"context"
	"errors"
	"fmt"

	"korslab/controlplane/internal/cluster"
	"korslab/controlplane/internal/keys"
	"korslab/controlplane/internal/schema"
)

type keyRecordStore interface {
	ListKeyRecords(ctx context.Context) ([]schema.KeyRecord, error)
	PutKeyRecord(ctx context.Context, rec schema.KeyRecord) error
}

// keyRewrap re-wraps every lineage key under the active KEK. Records that are already
// under it are left alone. A record under another kek_id is unwrapped with oldKekFile
// and fails closed if that old KEK is missing.
func keyRewrap(ctx context.Context, c *cluster.Client, asJSON bool, kekFile, oldKekFile string, args []string) error {
	if len(args) != 0 {
		return fmt.Errorf("key rewrap: unexpected arguments %v", args)
	}
	if kekFile == "" {
		return errors.New("key rewrap needs --kek-file (new active KEK) or KORSLAB_KEK_FILE")
	}
	kp, err := keys.NewFileProvider(kekFile, oldKekFile)
	if err != nil {
		return fmt.Errorf("KEK: %w", err)
	}
	defer kp.Close()
	rewrapped, unchanged, err := rewrapKeyRecords(ctx, c, kp, kp.ActiveID())
	if err != nil {
		return err
	}
	if asJSON {
		return printJSON(map[string]any{"kek_id": kp.ActiveID(), "rewrapped": rewrapped, "unchanged": unchanged})
	}
	fmt.Printf("key rewrap: %d record(s) re-wrapped under kek_id %s, %d already current\n",
		rewrapped, kp.ActiveID(), unchanged)
	return nil
}

func rewrapKeyRecords(ctx context.Context, store keyRecordStore, kp keys.Provider, activeID string) (rewrapped, unchanged int, err error) {
	recs, err := store.ListKeyRecords(ctx)
	if err != nil {
		return 0, 0, err
	}
	for _, rec := range recs {
		if rec.KEKID == activeID {
			unchanged++
			continue
		}
		plain, err := kp.Unwrap(rec.WrappedDEK, rec.KEKID, rec.LineageID)
		if err != nil {
			return rewrapped, unchanged, fmt.Errorf("lineage %s: %w", rec.LineageID, err)
		}
		wrapped, kekID, err := kp.Wrap(plain, rec.LineageID)
		keys.ZeroBytes(plain)
		if err != nil {
			return rewrapped, unchanged, fmt.Errorf("lineage %s: %w", rec.LineageID, err)
		}
		rec.KEKID, rec.WrappedDEK = kekID, wrapped
		if err := store.PutKeyRecord(ctx, rec); err != nil {
			return rewrapped, unchanged, fmt.Errorf("lineage %s: %w", rec.LineageID, err)
		}
		rewrapped++
	}
	return rewrapped, unchanged, nil
}
