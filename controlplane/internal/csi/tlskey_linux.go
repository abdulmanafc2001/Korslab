package csi

import (
	"bufio"
	"errors"
	"fmt"
	"os"
	"runtime"
	"strconv"
	"strings"

	"golang.org/x/sys/unix"
)

// kernelKeyring adds TLS keys to the kernel's .nvme keyring, where nvme-tcp finds them by
// TLS identity. Done here, not with nvme-cli, which would show the key in the process list.
type kernelKeyring struct{}

func (kernelKeyring) AddPSK(identity string, key []byte) error {
	ring, err := nvmeKeyring()
	if err != nil {
		return err
	}
	// Changing a key's permissions takes possession of it: reach the keyring through this
	// thread's own keyring, which ends with the thread (it is not unlocked, so Go drops it).
	done := make(chan error, 1)
	go func() {
		runtime.LockOSThread()
		done <- addPSK(ring, identity, key)
	}()
	return <-done
}

func addPSK(ring int, identity string, key []byte) error {
	own, err := unix.KeyctlGetKeyringID(unix.KEY_SPEC_THREAD_KEYRING, true)
	if err != nil {
		return fmt.Errorf("thread keyring: %w", err)
	}
	if _, err := unix.KeyctlInt(unix.KEYCTL_LINK, ring, own, 0, 0); err != nil {
		return fmt.Errorf("link the .nvme keyring: %w", err)
	}
	// An existing key of this identity is replaced: its old value may be out of date.
	id, err := unix.AddKey("psk", identity, key, ring)
	if err != nil {
		return fmt.Errorf("add the TLS key to the kernel keyring: %w", err)
	}
	// tlshd reads the key as root without possessing it: possessor all, user view+read+search.
	if err := unix.KeyctlSetperm(id, 0x3f0b0000); err != nil {
		return fmt.Errorf("TLS key permissions: %w", err)
	}
	return nil
}

func nvmeKeyring() (int, error) {
	f, err := os.Open("/proc/keys")
	if err != nil {
		return 0, err
	}
	defer f.Close()
	sc := bufio.NewScanner(f)
	for sc.Scan() {
		// <serial hex> <flags> <usage> <timeout> <perm> <uid> <gid> keyring .nvme: <n>
		w := strings.Fields(sc.Text())
		if len(w) >= 9 && w[7] == "keyring" && w[8] == ".nvme:" {
			id, err := strconv.ParseInt(w[0], 16, 32)
			return int(id), err
		}
	}
	if err := sc.Err(); err != nil {
		return 0, err
	}
	return 0, errors.New("the kernel has no .nvme keyring: NVMe/TCP with TLS needs Linux 6.7 or newer and the nvme-tcp module")
}
