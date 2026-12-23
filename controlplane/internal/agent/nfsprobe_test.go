package agent

import (
	"encoding/binary"
	"errors"
	"io"
	"net"
	"testing"
	"time"
)

func TestProbeNFS(t *testing.T) {
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	defer ln.Close()
	status := make(chan uint32, 1)
	reqs := make(chan []byte, 1)
	go func() {
		for {
			c, err := ln.Accept()
			if err != nil {
				return
			}
			var mark uint32
			_ = binary.Read(c, binary.BigEndian, &mark)
			req := make([]byte, mark&^(1<<31))
			_, _ = io.ReadFull(c, req)
			reqs <- req
			rep := []byte{0x80, 0, 0, 28}
			for _, v := range []uint32{binary.BigEndian.Uint32(req), 1, 0, 0, 0, 0, <-status} {
				rep = binary.BigEndian.AppendUint32(rep, v)
			}
			_, _ = c.Write(rep)
			c.Close()
		}
	}()
	for st, want := range map[uint32]error{0: nil, 2: errNoShare} {
		status <- st
		if err := probeNFS(ln.Addr().String(), "/share", time.Second); !errors.Is(err, want) {
			t.Fatalf("status %d: %v, want %v", st, err, want)
		}
		req := <-reqs
		// 6 words of call, credential (2+5 words), verifier (2), tag, minor, count, two
		// operations, name length, "share" padded to 8.
		if len(req) != 21*4+8 || string(req[84:89]) != "share" || binary.BigEndian.Uint32(req[80:]) != 5 {
			t.Fatalf("request (%d bytes): %x", len(req), req)
		}
	}
	status <- 10008 // NFS4ERR_DELAY
	if err := probeNFS(ln.Addr().String(), "/share", time.Second); err == nil || errors.Is(err, errNoShare) {
		t.Fatalf("delay: %v", err)
	}
	<-reqs
	ln.Close()
	if err := probeNFS(ln.Addr().String(), "/share", time.Second); err == nil {
		t.Fatal("no server, but the probe succeeded")
	}
}
