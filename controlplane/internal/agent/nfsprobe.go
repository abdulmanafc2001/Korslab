package agent

import (
	"bytes"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"net"
	"strings"
	"time"
)

// errNoShare: the NFS server answers but does not export the share. NFS-Ganesha keeps
// running without an export it could not make, so an open port proves nothing.
var errNoShare = errors.New("the NFS server does not export the share")

// probeNFS asks the server at addr for the pseudo path (one name below the root) with a
// single NFSv4.0 COMPOUND {PUTROOTFH, LOOKUP}, which needs no client state (RFC 7530).
func probeNFS(addr, path string, timeout time.Duration) error {
	conn, err := net.DialTimeout("tcp", addr, timeout)
	if err != nil {
		return err
	}
	defer conn.Close()
	_ = conn.SetDeadline(time.Now().Add(timeout))
	const xid = 0x6b6f7273
	var b bytes.Buffer
	u32 := func(vs ...uint32) {
		for _, v := range vs {
			_ = binary.Write(&b, binary.BigEndian, v)
		}
	}
	str := func(s string) {
		u32(uint32(len(s)))
		b.WriteString(s)
		b.Write(make([]byte, (4-len(s)%4)%4))
	}
	u32(0)                       // record mark, set below
	u32(xid, 0, 2, 100003, 4, 1) // CALL, RPC 2, NFS 4, COMPOUND
	u32(1, 5*4, 0)               // AUTH_SYS: length, stamp
	str("")                      // machine name
	u32(0, 0, 0)                 // uid, gid, no other groups
	u32(0, 0)                    // verifier AUTH_NONE
	str("")                      // tag
	u32(0, 2, 24, 15)            // minor version 0, two operations: PUTROOTFH, LOOKUP
	str(strings.TrimPrefix(path, "/"))
	req := b.Bytes()
	binary.BigEndian.PutUint32(req, uint32(len(req)-4)|1<<31)
	if _, err := conn.Write(req); err != nil {
		return err
	}
	var mark uint32
	if err := binary.Read(conn, binary.BigEndian, &mark); err != nil {
		return err
	}
	n := mark &^ (1 << 31)
	if n > 1<<16 {
		return fmt.Errorf("NFS reply of %d bytes", n)
	}
	rep := make([]byte, n)
	if _, err := io.ReadFull(conn, rep); err != nil {
		return err
	}
	word := func(i uint32) uint32 {
		if int(i)+4 > len(rep) {
			return ^uint32(0)
		}
		return binary.BigEndian.Uint32(rep[i:])
	}
	// xid, REPLY, MSG_ACCEPTED, verifier flavor and length, then accept status and result.
	if word(0) != xid || word(4) != 1 || word(8) != 0 || word(16) > 400 {
		return errors.New("NFS server refused the call")
	}
	i := 20 + (word(16)+3)&^3
	if st := word(i); st != 0 {
		return fmt.Errorf("NFS server: RPC accept status %d", st)
	}
	switch st := word(i + 4); st {
	case 0:
		return nil
	case 2: // NFS4ERR_NOENT
		return errNoShare
	default:
		return fmt.Errorf("NFS server: status %d", st)
	}
}
