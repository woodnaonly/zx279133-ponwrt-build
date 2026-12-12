// SPDX-License-Identifier: GPL-2.0-only
// QUIC test peer for an offline sk_honk_test=1 guest, never a production backend.
package main

import (
	"bytes"
	"context"
	"crypto/ed25519"
	"crypto/rand"
	"crypto/tls"
	"crypto/x509"
	"fmt"
	quic "github.com/quic-go/quic-go"
	"io"
	"log"
	"math/big"
	"net"
	"os"
	"time"
)

const (
	alpn     = "sk-honk-lab/1"
	dnsName  = "honk.test"
	certPath = "/tmp/sk-quic.der"
	size     = 8192
)

func check(err error) {
	if err != nil {
		log.Fatal(err)
	}
}
func expect(ok bool, msg string) {
	if !ok {
		log.Fatal(msg)
	}
}
func bind(ip string, port int) net.PacketConn {
	u, err := net.ListenUDP("udp4", &net.UDPAddr{IP: net.ParseIP(ip), Port: port})
	check(err)
	// Supply only net.PacketConn, disabling UDP segmentation offload and ECN APIs.
	return struct{ net.PacketConn }{u}
}
func config() *quic.Config {
	return &quic.Config{Versions: []quic.Version{quic.Version1}, HandshakeIdleTimeout: 20 * time.Second, MaxIdleTimeout: 30 * time.Second, DisablePathMTUDiscovery: true, InitialPacketSize: 1200}
}
func server(ctx context.Context) {
	pub, key, err := ed25519.GenerateKey(rand.Reader)
	check(err)
	now := time.Now()
	leaf := &x509.Certificate{DNSNames: []string{dnsName}, SerialNumber: big.NewInt(1), NotBefore: now.Add(-time.Minute), NotAfter: now.Add(10 * time.Minute), KeyUsage: x509.KeyUsageDigitalSignature, ExtKeyUsage: []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth}}
	der, err := x509.CreateCertificate(rand.Reader, leaf, leaf, pub, key)
	check(err)
	// The client in the other netns receives only the ephemeral public certificate.
	f, err := os.OpenFile(certPath, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0600)
	check(err)
	_, err = f.Write(der)
	check(err)
	check(f.Close())
	sock := bind("127.0.0.1", 5443)
	defer sock.Close()
	ln, err := quic.Listen(sock, &tls.Config{Certificates: []tls.Certificate{{Certificate: [][]byte{der}, PrivateKey: key}}, MinVersion: tls.VersionTLS13, NextProtos: []string{alpn}}, config())
	check(err)
	defer ln.Close()
	fmt.Println("QUIC_SERVER_READY")
	conn, err := ln.Accept(ctx)
	check(err)
	stream, err := conn.AcceptStream(ctx)
	check(err)
	check(stream.SetDeadline(time.Now().Add(30 * time.Second)))
	payload := make([]byte, size)
	_, err = io.ReadFull(stream, payload)
	check(err)
	_, err = stream.Write(payload)
	check(err)
	check(stream.Close())
	var receipt [2]byte
	_, err = io.ReadFull(stream, receipt[:])
	check(err)
	expect(string(receipt[:]) == "OK", "missing end-to-end acknowledgment")
	fmt.Println("QUIC_SERVER_PASS bytes=8192")
}
func client(ctx context.Context) {
	der, err := os.ReadFile(certPath)
	check(err)
	leaf, err := x509.ParseCertificate(der)
	check(err)
	roots := x509.NewCertPool()
	roots.AddCert(leaf)
	sock := bind("10.81.0.2", 45123)
	defer sock.Close()
	target := &net.UDPAddr{IP: net.ParseIP("1.1.1.1"), Port: 443}
	conn, err := quic.Dial(ctx, sock, target, &tls.Config{RootCAs: roots, ServerName: dnsName, NextProtos: []string{alpn}, MinVersion: tls.VersionTLS13}, config())
	check(err)
	defer conn.CloseWithError(0, "")
	st := conn.ConnectionState()
	expect(st.Version == quic.Version1 && st.TLS.Version == tls.VersionTLS13 && st.TLS.NegotiatedProtocol == alpn && len(st.TLS.VerifiedChains) > 0 && bytes.Equal(st.TLS.PeerCertificates[0].Raw, der), "unexpected QUIC, TLS or certificate")
	stream, err := conn.OpenStreamSync(ctx)
	check(err)
	check(stream.SetDeadline(time.Now().Add(30 * time.Second)))
	data := make([]byte, size)
	_, err = rand.Read(data)
	check(err)
	_, err = stream.Write(data)
	check(err)
	reply, err := io.ReadAll(io.LimitReader(stream, size+1))
	check(err)
	expect(bytes.Equal(data, reply), "stream did not round-trip")
	_, err = stream.Write([]byte("OK"))
	check(err)
	check(stream.Close())
	time.Sleep(750 * time.Millisecond)
	fmt.Println("QUIC_CLIENT_PASS v=1 tls=1.3 sni=honk.test pin=verified bytes=8192")
}
func main() {
	cmd, err := os.ReadFile("/proc/cmdline")
	check(err)
	ok := false
	for _, arg := range bytes.Fields(cmd) {
		if string(arg) == "sk_honk_test=1" {
			ok = true
		}
	}
	expect(ok && len(os.Args) == 2, "only for offline test VM")
	ctx, cancel := context.WithTimeout(context.Background(), 120*time.Second)
	defer cancel()
	switch os.Args[1] {
	case "server":
		server(ctx)
	case "client":
		client(ctx)
	default:
		log.Fatal("server or client required")
	}
}
