package kube

import (
	"context"
	"encoding/json"
	"errors"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
)

func TestClientRequests(t *testing.T) {
	type rec struct {
		method, uri, ctype, auth string
		body                     map[string]any
	}
	var got []rec
	code, reply := 200, `{"spec":{"clusterIP":"10.96.1.2"}}`
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		x := rec{method: r.Method, uri: r.URL.String(), ctype: r.Header.Get("Content-Type"), auth: r.Header.Get("Authorization")}
		_ = json.NewDecoder(r.Body).Decode(&x.body)
		got = append(got, x)
		w.WriteHeader(code)
		_, _ = w.Write([]byte(reply))
	}))
	defer srv.Close()
	ctx := context.Background()
	c := &Client{Base: srv.URL, Namespace: "ns", Token: func() string { return "t1" }}

	ip, err := c.ApplyService(ctx, "u1", "vol")
	if err != nil || ip != "10.96.1.2" {
		t.Fatalf("ApplyService: %q, %v", ip, err)
	}
	r := got[0]
	if r.method != "PATCH" || r.uri != "/api/v1/namespaces/ns/services/korslab-nfs-u1?fieldManager=korslab-csi&force=true" ||
		r.ctype != "application/apply-patch+yaml" || r.auth != "Bearer t1" {
		t.Fatalf("request: %+v", r)
	}
	if _, ok := r.body["spec"].(map[string]any)["selector"]; ok {
		t.Fatal("the Service must not have a selector")
	}

	if err := c.ApplyEndpoints(ctx, "u1", &Endpoint{IP: "fd00::5", Port: 20491, Ready: true}); err != nil {
		t.Fatal(err)
	}
	b := got[1].body
	lbl := b["metadata"].(map[string]any)["labels"].(map[string]any)
	if b["addressType"] != "IPv6" || lbl["kubernetes.io/service-name"] != "korslab-nfs-u1" {
		t.Fatalf("slice: %v", b)
	}
	if err := c.ApplyEndpoints(ctx, "u1", &Endpoint{IP: "host", Port: 1}); err == nil {
		t.Fatal("a host name was accepted as an endpoint address")
	}

	reply = `{"spec":{"clusterIP":"None"}}`
	if _, err := c.ApplyService(ctx, "u1", "vol"); err == nil {
		t.Fatal("a headless Service was accepted")
	}
	code, reply = 403, `{"message":"services is forbidden"}`
	if _, err := c.ApplyService(ctx, "u1", "vol"); err == nil || !strings.Contains(err.Error(), "forbidden") {
		t.Fatalf("403: %v", err)
	}
	if err := c.Delete(ctx, "u1"); err == nil {
		t.Fatal("Delete ignored a 403")
	}
	code = 404
	if _, err := c.ServiceIP(ctx, "u1"); !errors.Is(err, ErrNotFound) {
		t.Fatalf("404: %v", err)
	}
	if err := c.Delete(ctx, "u1"); err != nil {
		t.Fatalf("Delete of missing objects: %v", err)
	}
}
