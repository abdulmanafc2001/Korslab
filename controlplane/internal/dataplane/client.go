// Package dataplane talks to korslab-dataplane's SPDK JSON-RPC socket.
//
// The protocol is one JSON object per line over a Unix stream socket. Requests carry a
// numeric id and the server echoes it in the response. Notifications (objects without
// an id) are ignored, so a client can skip asynchronous messages and wait for its reply.
package dataplane

import (
	"bufio"
	"encoding/json"
	"fmt"
	"net"
	"time"
)

// Client is a JSON-RPC connection to one data-plane process.
type Client struct {
	conn    net.Conn
	br      *bufio.Reader
	id      uint64
	timeout time.Duration
}

// RPCError is an error returned by the data plane.
type RPCError struct {
	Code    int
	Message string
}

func (e *RPCError) Error() string {
	if e.Message == "" {
		return fmt.Sprintf("data plane error %d", e.Code)
	}
	return fmt.Sprintf("data plane error %d: %s", e.Code, e.Message)
}

// Dial connects to the Unix socket at path.
func Dial(path string, timeout time.Duration) (*Client, error) {
	if timeout <= 0 {
		timeout = time.Minute
	}
	conn, err := net.DialTimeout("unix", path, timeout)
	if err != nil {
		return nil, err
	}
	return &Client{conn: conn, br: bufio.NewReader(conn), timeout: timeout}, nil
}

// Close closes the connection.
func (c *Client) Close() error { return c.conn.Close() }

// Call invokes method. params may be nil; it is then omitted, which the data plane's
// no-argument RPCs require. result may be nil when the caller ignores the result.
func (c *Client) Call(method string, params, result any) error {
	c.id++
	req := struct {
		JSONRPC string `json:"jsonrpc"`
		ID      uint64 `json:"id"`
		Method  string `json:"method"`
		Params  any    `json:"params,omitempty"`
	}{JSONRPC: "2.0", ID: c.id, Method: method, Params: params}
	b, err := json.Marshal(req)
	if err != nil {
		return err
	}
	b = append(b, '\n')
	if err := c.conn.SetDeadline(time.Now().Add(c.timeout)); err != nil {
		return err
	}
	if _, err := c.conn.Write(b); err != nil {
		return err
	}
	for {
		line, err := c.br.ReadBytes('\n')
		if err != nil {
			return err
		}
		var resp struct {
			ID     json.RawMessage `json:"id"`
			Result json.RawMessage `json:"result"`
			Error  *struct {
				Code    int    `json:"code"`
				Message string `json:"message"`
			} `json:"error"`
		}
		if err := json.Unmarshal(line, &resp); err != nil {
			return fmt.Errorf("bad JSON-RPC response: %w", err)
		}
		if len(resp.ID) == 0 || string(resp.ID) == "null" {
			continue // notification
		}
		var id uint64
		if err := json.Unmarshal(resp.ID, &id); err != nil || id != c.id {
			continue
		}
		if resp.Error != nil {
			return &RPCError{Code: resp.Error.Code, Message: resp.Error.Message}
		}
		if result == nil || len(resp.Result) == 0 || string(resp.Result) == "null" {
			return nil
		}
		return json.Unmarshal(resp.Result, result)
	}
}
