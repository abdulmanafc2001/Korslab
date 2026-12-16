package dataplane

import (
	"encoding/json"
	"errors"
	"net"
	"path/filepath"
	"testing"
	"time"
)

// fakeServer starts a Unix-socket JSON-RPC server. handler returns the raw response
// text (possibly several newline-separated objects).
func fakeServer(t *testing.T, handler func(req map[string]any) string) string {
	t.Helper()
	sock := filepath.Join(t.TempDir(), "s.sock")
	ln, err := net.Listen("unix", sock)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = ln.Close() })
	go func() {
		for {
			conn, err := ln.Accept()
			if err != nil {
				return
			}
			go func(conn net.Conn) {
				defer conn.Close()
				var req map[string]any
				if err := json.NewDecoder(conn).Decode(&req); err != nil {
					return
				}
				_, _ = conn.Write([]byte(handler(req) + "\n"))
			}(conn)
		}
	}()
	return sock
}

func reply(req map[string]any, result any) string {
	b, _ := json.Marshal(map[string]any{"jsonrpc": "2.0", "id": req["id"], "result": result})
	return string(b)
}

func TestCallSendsParams(t *testing.T) {
	sock := fakeServer(t, func(req map[string]any) string {
		if req["method"] != "nvx_vol_create" {
			t.Errorf("method = %v", req["method"])
		}
		p, ok := req["params"].(map[string]any)
		if !ok {
			t.Errorf("params missing: %v", req)
		} else if p["name"] != "vol1" || p["size_mb"] != float64(1024) {
			t.Errorf("params = %v", p)
		}
		return reply(req, "vol1")
	})
	c, err := Dial(sock, time.Second)
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	var name string
	if err := c.Call("nvx_vol_create", map[string]any{"name": "vol1", "size_mb": 1024}, &name); err != nil {
		t.Fatal(err)
	}
	if name != "vol1" {
		t.Fatalf("name = %q", name)
	}
}

func TestCallOmitsNilParams(t *testing.T) {
	sock := fakeServer(t, func(req map[string]any) string {
		if _, ok := req["params"]; ok {
			t.Errorf("params should be omitted: %v", req)
		}
		return reply(req, true)
	})
	c, err := Dial(sock, time.Second)
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	var ok bool
	if err := c.Call("nvx_vol_list", nil, &ok); err != nil {
		t.Fatal(err)
	}
	if !ok {
		t.Fatal("result = false")
	}
}

func TestCallSkipsNotificationsAndReturnsRPCError(t *testing.T) {
	sock := fakeServer(t, func(req map[string]any) string {
		notice, _ := json.Marshal(map[string]any{"jsonrpc": "2.0", "method": "log", "params": map[string]any{}})
		errResp, _ := json.Marshal(map[string]any{
			"jsonrpc": "2.0", "id": req["id"],
			"error": map[string]any{"code": -17, "message": "File exists"},
		})
		return string(notice) + "\n" + string(errResp)
	})
	c, err := Dial(sock, time.Second)
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	err = c.Call("nvx_vol_create", map[string]any{"name": "vol1"}, nil)
	var rpcErr *RPCError
	if !errors.As(err, &rpcErr) {
		t.Fatalf("err = %v, want *RPCError", err)
	}
	if rpcErr.Code != -17 || rpcErr.Message != "File exists" {
		t.Fatalf("error = %+v", rpcErr)
	}
}

func TestCallDecodesVolumeList(t *testing.T) {
	sock := fakeServer(t, func(req map[string]any) string {
		return reply(req, []map[string]any{{
			"name": "vol1", "id": 1, "size_mb": 1024, "allocated_mb": 256,
			"shared_mb": 0, "tier": "any", "snapshot": false, "pg_count": 1,
		}})
	})
	c, err := Dial(sock, time.Second)
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	var vols []Volume
	if err := c.Call("nvx_vol_list", nil, &vols); err != nil {
		t.Fatal(err)
	}
	if len(vols) != 1 || vols[0].Name != "vol1" || vols[0].PGCount != 1 {
		t.Fatalf("vols = %+v", vols)
	}
}

func TestCallTimeout(t *testing.T) {
	sock := fakeServer(t, func(req map[string]any) string {
		time.Sleep(200 * time.Millisecond)
		return reply(req, true)
	})
	c, err := Dial(sock, 50*time.Millisecond)
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	err = c.Call("nvx_vol_list", nil, nil)
	var nerr net.Error
	if !errors.As(err, &nerr) || !nerr.Timeout() {
		t.Fatalf("err = %v, want a timeout", err)
	}
}
